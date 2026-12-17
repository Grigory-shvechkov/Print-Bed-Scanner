// ESP32-CAM A: camera + bridge to the Nano (carriage and arm).
//
// Cam A does everything Cam B does (see ../common/cam_core.h) plus one extra
// job: it passes the web app's carriage commands to the Nano over a serial
// wire, and passes the Nano's answers back.
//
//   Web app backend --Wi-Fi/HTTP--> Cam A --serial wire--> Nano --> stepper, servo
//
// ---------------------------------------------------------------------------
// Wiring (orange pair of the head cable)
// ---------------------------------------------------------------------------
//   Nano D11 (TX) ->  Cam A IO15 (RX)     BLUE   (Nano side moved from D1, cam side from IO13, 2026-12-17)
//   Cam A IO14 (TX) -> Nano D12 (RX)      GREEN
//   GND: shared already (Cam A's GND and the Nano's GND both go to the buck's GND)
//
// TX always goes to RX ("crossed"). Both boards use 3.3 V logic, so the
// wires connect directly: no level shifter. IO14 is also the SD card's clock
// pin, so Cam A can't use an SD card.
//
// ---------------------------------------------------------------------------
// Web pages Cam A adds (port 80)
// ---------------------------------------------------------------------------
//   /control              small control page for testing without the PC
//   /carriage/status      latest Nano status as JSON
//   /carriage/cmd?c=...   send one command line (e.g. c=g%208000), waits up
//                         to 0.4 s for the Nano's STAT reply
//   /carriage/stop        STOP right now ("!")
//   /carriage/log?since=N lines the Nano sent (last 50 kept)
//
// If CONTROL_PASS is set in firmware/wifi_config.h, /control and /carriage/...
// need a login: user "admin", password CONTROL_PASS.
//
// Safety: if a move was started from the web and Cam A then hears nothing
// from the web app for 3 s while the carriage is still moving (laptop asleep,
// Wi-Fi gone), Cam A sends "!" so the carriage stops. The Nano's limit
// switches stop it at the rail ends no matter what.
//
// Upload: see firmware/README.md.

#define CAM_ID 1
#define CAM_ROLE "A"
// Cam A is the master: the only camera on Wi-Fi. Cam B sends its pictures
// over the wire on IO14/IO15 (camlink.h) and Cam A serves them at /b/...
// The Nano link that used these pins is off (the Nano is driven over
// Bluetooth since 2026-12-17). Set USE_CAMB_LINK 0 for the old Nano bridge.
#define USE_CAMB_LINK 1
// Full Wi-Fi power (19.5 dBm): Cam A is the only radio on the head now (Cam B's
// Wi-Fi is off), so there is no other camera to crowd.
#define WIFI_TX_QDBM 78
#if USE_CAMB_LINK
#define CAMLINK_LEADER
#endif
// White flash LED level at power-up, so you can see Cam A is on (Gregory's
// request, 2026-12-17). 20% is clearly visible; 100% gets hot and pulls a lot
// of current from the 5 V buck if left on. The web app's light buttons
// override it; 0 = off at power-up.
#define BOOT_LIGHT_PERCENT 0   // parked for now (Gregory, 2026-12-17); set to 20 to turn it on
#include "cam_core.h"
#if USE_CAMB_LINK
#include "camlink.h"
#endif
#include "mbedtls/base64.h"

// ============================================================================
// Settings
// ============================================================================

static const int NANO_RX_PIN = 15;            // Cam A IO15 <- Nano D11 (TX), blue wire
static const int NANO_TX_PIN = 14;            // Cam A IO14 -> Nano D12 (RX), green wire
static const uint32_t NANO_BAUD = 115200;

static const uint32_t POLL_MOVING_MS = 500;   // ask the Nano for status ("p") this often while moving
static const uint32_t POLL_IDLE_MS = 2000;    // ... and this often otherwise
static const uint32_t MOVE_RECENT_MS = 2000;  // after a move command, poll fast for at least this long
static const uint32_t LINK_TIMEOUT_MS = 3000; // no STAT for this long = link down
static const uint32_t WATCHDOG_MS = 3000;     // web silent this long during a web move = STOP
static const uint32_t CMD_WAIT_MS = 400;      // /carriage/cmd waits this long for the STAT reply
static const int MAX_LINE = 256;              // longest line we keep from the Nano
static const int MAX_CMD = 60;                // longest command we accept from the web
static const int RING_SIZE = 50;              // Nano lines kept for /carriage/log

// ============================================================================
// Shared state (the bridge task writes it, web handlers read it)
// ============================================================================

struct NanoLine {
  uint32_t n;              // 1, 2, 3, ... (0 = empty slot)
  uint32_t t;              // millis() when it arrived
  char text[MAX_LINE + 1];
};

static SemaphoreHandle_t stateMutex; // guards everything below
static SemaphoreHandle_t txMutex;    // guards writing to the Nano

static NanoLine ring[RING_SIZE];
static uint32_t nextLineN = 1;
static char lastStat[MAX_LINE + 1] = "";  // latest "STAT ..." line, without "STAT "
static uint32_t lastStatMs = 0;           // millis() it arrived (0 = never)
static uint32_t statSeq = 0;              // +1 for every STAT line
static int statMv = 0;                    // mv= from the latest STAT (1 = moving)
static char lastLine[MAX_LINE + 1] = "";  // latest line of any kind
static bool moveFromWeb = false;          // a move was started through /carriage/cmd
static uint32_t moveCmdMs = 0;            // when that move command was sent
static uint32_t lastCarriageReqMs = 0;    // last request to any /carriage/... page
static uint32_t watchdogStops = 0;

static void lock() { xSemaphoreTake(stateMutex, portMAX_DELAY); }
static void unlock() { xSemaphoreGive(stateMutex); }

// ============================================================================
// Talking to the Nano
// ============================================================================

static void sendToNano(const char *line) {
  xSemaphoreTake(txMutex, portMAX_DELAY);
  Serial2.print(line);
  Serial2.print('\n');
  xSemaphoreGive(txMutex);
  LOGD("-> Nano: %s", line);
}

// Reads the value of key=... in a STAT body; returns def if missing.
static int statInt(const char *body, const char *key, int def) {
  size_t klen = strlen(key);
  const char *p = body;
  while ((p = strstr(p, key)) != NULL) {
    bool startOk = (p == body) || p[-1] == ' ';
    if (startOk && p[klen] == '=') return atoi(p + klen + 1);
    p += klen;
  }
  return def;
}

// Called by the bridge task for every complete line from the Nano.
static void gotNanoLine(const char *text) {
  uint32_t now = millis();
  lock();
  NanoLine &slot = ring[(nextLineN - 1) % RING_SIZE];
  slot.n = nextLineN++;
  slot.t = now;
  strlcpy(slot.text, text, sizeof(slot.text));
  strlcpy(lastLine, text, sizeof(lastLine));
  if (strncmp(text, "STAT ", 5) == 0) {
    strlcpy(lastStat, text + 5, sizeof(lastStat));
    lastStatMs = now;
    statSeq++;
    statMv = statInt(lastStat, "mv", 0);
    // The web move is over once the Nano says it isn't moving (ignore STATs
    // from the first second: they can be answers from before the move began).
    if (moveFromWeb && statMv == 0 && now - moveCmdMs > 1000) moveFromWeb = false;
  }
  unlock();
  if (strncmp(text, "STAT ", 5) == 0) LOGD("<- Nano: %s", text);
  else LOGI("<- Nano: %s", text);
}

static bool linkAlive() {
  lock();
  bool alive = lastStatMs != 0 && millis() - lastStatMs < LINK_TIMEOUT_MS;
  unlock();
  return alive;
}

// Background task: reads the Nano's lines, asks it for status, and runs the
// watchdog. Runs every 5 ms.
static void bridgeTask(void *) {
  static char buf[MAX_LINE + 1];
  int len = 0;
  uint32_t lastPoll = 0;
  for (;;) {
    while (Serial2.available()) {
      char c = (char)Serial2.read();
      if (c == '\r') continue;
      if (c == '\n') {
        buf[len] = '\0';
        if (len > 0) gotNanoLine(buf);
        len = 0;
      } else if (len < MAX_LINE) {
        buf[len++] = c;
      }
    }

    uint32_t now = millis();
    lock();
    bool fast = statMv == 1 || (moveCmdMs != 0 && now - moveCmdMs < MOVE_RECENT_MS);
    bool watchdogTrip = moveFromWeb && statMv == 1 && now - lastCarriageReqMs > WATCHDOG_MS;
    if (watchdogTrip) {
      moveFromWeb = false;
      watchdogStops++;
    }
    unlock();

    if (watchdogTrip) {
      LOGW("WATCHDOG: no word from the web app for %lu s during a move: sending STOP",
           (unsigned long)(WATCHDOG_MS / 1000));
      sendToNano("!");
    }
    if (now - lastPoll >= (fast ? POLL_MOVING_MS : POLL_IDLE_MS)) {
      lastPoll = now;
      sendToNano("p");
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

// ============================================================================
// Small helpers for the web handlers
// ============================================================================

// Appends text to a JSON string buffer, escaping what JSON needs escaped.
static void jsonEscape(String &out, const char *text) {
  for (const char *p = text; *p; p++) {
    char c = *p;
    if (c == '"' || c == '\\') { out += '\\'; out += c; }
    else if ((uint8_t)c < 0x20) { char tmp[8]; snprintf(tmp, sizeof(tmp), "\\u%04x", c); out += tmp; }
    else out += c;
  }
}

// True if s looks like a number (so it can go into JSON without quotes).
static bool isNumber(const char *s) {
  if (*s == '-' || *s == '+') s++;
  bool digits = false, dot = false;
  for (; *s; s++) {
    if (*s >= '0' && *s <= '9') digits = true;
    else if (*s == '.' && !dot) dot = true;
    else return false;
  }
  return digits;
}

// Turns "pos=12 vmax=2000 ..." into {"pos":12,"vmax":2000,...}.
static void statToJson(String &out, const char *body) {
  out += '{';
  bool first = true;
  char tok[64];
  const char *p = body;
  while (*p) {
    while (*p == ' ') p++;
    if (!*p) break;
    int n = 0;
    while (p[n] && p[n] != ' ' && n < (int)sizeof(tok) - 1) { tok[n] = p[n]; n++; }
    tok[n] = '\0';
    p += n;
    while (*p && *p != ' ') p++; // skip the rest of an over-long token
    char *eq = strchr(tok, '=');
    if (!eq || eq == tok) continue;
    *eq = '\0';
    if (!first) out += ',';
    first = false;
    out += '"';
    jsonEscape(out, tok);
    out += "\":";
    if (isNumber(eq + 1)) out += (eq + 1);
    else { out += '"'; jsonEscape(out, eq + 1); out += '"'; }
  }
  out += '}';
}

// "%20" -> " ", "+" -> " ". In place.
static void urlDecode(char *s) {
  char *out = s;
  for (char *p = s; *p; p++) {
    if (*p == '+') *out++ = ' ';
    else if (*p == '%' && isxdigit((uint8_t)p[1]) && isxdigit((uint8_t)p[2])) {
      char hex[3] = {p[1], p[2], 0};
      *out++ = (char)strtol(hex, NULL, 16);
      p += 2;
    } else *out++ = *p;
  }
  *out = '\0';
}

static esp_err_t sendJson(httpd_req_t *req, const String &json, const char *status = "200 OK") {
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, json.c_str(), json.length());
}

// ---- Login (only if CONTROL_PASS is set) ----
#ifdef CONTROL_PASS
static char expectedAuth[160] = "";
static void prepareAuth() {
  char plain[100];
  snprintf(plain, sizeof(plain), "admin:%s", CONTROL_PASS);
  size_t outLen = 0;
  strcpy(expectedAuth, "Basic ");
  mbedtls_base64_encode((unsigned char *)expectedAuth + 6, sizeof(expectedAuth) - 7, &outLen,
                        (const unsigned char *)plain, strlen(plain));
  expectedAuth[6 + outLen] = '\0';
}
#endif

// Returns true if the request may go on. Otherwise it has already answered 401.
static bool checkAuth(httpd_req_t *req) {
#ifdef CONTROL_PASS
  char got[160] = "";
  size_t len = httpd_req_get_hdr_value_len(req, "Authorization");
  if (len > 0 && len < sizeof(got) && httpd_req_get_hdr_value_str(req, "Authorization", got, sizeof(got)) == ESP_OK &&
      strcmp(got, expectedAuth) == 0)
    return true;
  httpd_resp_set_status(req, "401 Unauthorized");
  httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"VCarriage\"");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, "{\"error\":\"login needed (user admin, password CONTROL_PASS)\"}");
  return false;
#else
  (void)req;
  return true;
#endif
}

// Every authorised /carriage/... request feeds the watchdog.
static bool carriageRequest(httpd_req_t *req) {
  if (!checkAuth(req)) return false;
  lock();
  lastCarriageReqMs = millis();
  unlock();
  return true;
}

// ============================================================================
// /carriage/... handlers
// ============================================================================

static esp_err_t carriageStatusHandler(httpd_req_t *req) {
  if (!carriageRequest(req)) return ESP_OK;
  String json;
  json.reserve(700);
  lock();
  uint32_t now = millis();
  bool link = lastStatMs != 0 && now - lastStatMs < LINK_TIMEOUT_MS;
  json += "{\"link\":";
  json += link ? "true" : "false";
  json += ",\"ageMs\":";
  if (lastStatMs) json += String(now - lastStatMs); else json += "null";
  json += ",\"seq\":" + String(statSeq);
  json += ",\"stat\":";
  if (lastStatMs) statToJson(json, lastStat); else json += "null";
  json += ",\"lastLine\":\"";
  jsonEscape(json, lastLine);
  json += "\",\"watchdogStops\":" + String(watchdogStops);
  json += ",\"moveFromWeb\":";
  json += moveFromWeb ? "true" : "false";
  json += '}';
  unlock();
  return sendJson(req, json);
}

static esp_err_t carriageCmdHandler(httpd_req_t *req) {
  if (!carriageRequest(req)) return ESP_OK;
  char query[200] = "", cmd[200] = "";
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "c", cmd, sizeof(cmd)) != ESP_OK)
    return sendJson(req, "{\"error\":\"missing ?c=<command>\"}", "400 Bad Request");
  urlDecode(cmd);
  // trim spaces at both ends
  char *start = cmd;
  while (*start == ' ') start++;
  int len = strlen(start);
  while (len > 0 && start[len - 1] == ' ') start[--len] = '\0';
  if (len < 1 || len > MAX_CMD)
    return sendJson(req, "{\"error\":\"command must be 1 to 60 characters\"}", "400 Bad Request");
  for (int i = 0; i < len; i++)
    if ((uint8_t)start[i] < 0x20 || (uint8_t)start[i] > 0x7E)
      return sendJson(req, "{\"error\":\"command has a character that is not allowed\"}", "400 Bad Request");

  // A move (anything that isn't arm "s...", status "p" or stop "!") arms the watchdog.
  bool isMove = !(start[0] == 's' || start[0] == 'S' || strcmp(start, "p") == 0 || start[0] == '!');
  lock();
  uint32_t seqBefore = statSeq;
  uint32_t lineBefore = nextLineN;
  if (isMove) {
    moveFromWeb = true;
    moveCmdMs = millis();
  }
  unlock();

  sendToNano(start);

  // Wait (up to 0.4 s) for the Nano's STAT reply. A long move only replies
  // when it ends; the web app then follows it through /carriage/status.
  uint32_t t0 = millis();
  bool gotStat = false;
  while (millis() - t0 < CMD_WAIT_MS) {
    lock();
    gotStat = statSeq != seqBefore;
    unlock();
    if (gotStat) break;
    vTaskDelay(pdMS_TO_TICKS(10));
  }

  String json;
  json.reserve(1200);
  json += "{\"sent\":\"";
  jsonEscape(json, start);
  json += "\",\"stat\":";
  lock();
  if (gotStat) statToJson(json, lastStat); else json += "null";
  json += ",\"lines\":[";
  int added = 0;
  for (uint32_t n = lineBefore; n < nextLineN && added < 10; n++) {
    const NanoLine &l = ring[(n - 1) % RING_SIZE];
    if (l.n != n) continue; // already overwritten
    if (added++) json += ',';
    json += '"';
    jsonEscape(json, l.text);
    json += '"';
  }
  unlock();
  json += "]}";
  return sendJson(req, json);
}

static esp_err_t carriageStopHandler(httpd_req_t *req) {
  if (!checkAuth(req)) return ESP_OK;
  sendToNano("!"); // first, before anything else
  lock();
  lastCarriageReqMs = millis();
  moveFromWeb = false;
  unlock();
  LOGW("STOP from the web");
  return sendJson(req, "{\"sent\":\"!\"}");
}

static esp_err_t carriageLogHandler(httpd_req_t *req) {
  if (!carriageRequest(req)) return ESP_OK;
  char query[40] = "", val[16] = "";
  uint32_t since = 0;
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
      httpd_query_key_value(query, "since", val, sizeof(val)) == ESP_OK)
    since = strtoul(val, NULL, 10);
  String json;
  json.reserve(4000);
  lock();
  json += "{\"next\":" + String(nextLineN) + ",\"lines\":[";
  uint32_t first = nextLineN > RING_SIZE ? nextLineN - RING_SIZE : 1;
  if (since > first) first = since;
  bool any = false;
  for (uint32_t n = first; n < nextLineN; n++) {
    const NanoLine &l = ring[(n - 1) % RING_SIZE];
    if (l.n != n) continue;
    if (any) json += ',';
    any = true;
    json += "{\"n\":" + String(l.n) + ",\"t\":" + String(l.t) + ",\"text\":\"";
    jsonEscape(json, l.text);
    json += "\"}";
  }
  unlock();
  json += "]}";
  return sendJson(req, json);
}

// ============================================================================
// /control: small page for testing without the PC
// ============================================================================

static const char CONTROL_HTML[] = R"rawliteral(
<!DOCTYPE html><html><head><meta name="viewport" content="width=device-width,initial-scale=1">
<title>VCarriage control (Cam A)</title>
<style>
body{font-family:system-ui,'Segoe UI',Roboto,sans-serif;background:#16171d;color:#9ca3af;margin:0;padding:16px;text-align:center}
h2{color:#f3f4f6;font-weight:500}
button,input{font:inherit;font-size:1rem;padding:8px 14px;margin:4px;border-radius:8px;border:1px solid #2e303a;background:#1f2028;color:#f3f4f6}
button:hover{border-color:#c084fc}
input{width:90px}
.stop{background:#d93838;border-color:#d93838;color:#fff;font-size:1.4rem;padding:14px 40px;font-weight:600}
.row{margin:8px 0}
#st{font-family:ui-monospace,Consolas,monospace;font-size:.9rem;color:#f3f4f6;background:#1f2028;border-radius:8px;padding:8px;display:inline-block;min-width:300px}
#msg{font-size:.85rem;min-height:1.2em}
img{max-width:100%;border-radius:8px;margin-top:10px;background:#1f2028}
a{color:#c084fc}
</style></head><body>
<h2>VCarriage control (Cam A)</h2>
<div class="row"><button class="stop" onclick="stopNow()">STOP</button></div>
<div class="row"><span id="st">connecting...</span></div>
<div class="row">
<button onclick="cmd('hl')">Home (left)</button>
</div>
<div class="row">
<button onclick="jog(-100)">&larr; 100 mm</button><button onclick="jog(-10)">&larr; 10 mm</button>
<button onclick="jog(10)">10 mm &rarr;</button><button onclick="jog(100)">100 mm &rarr;</button>
</div>
<div class="row">Go to <input id="mm" type="number" value="0"> mm <button onclick="goMm()">Go</button></div>
<div class="row">Arm <input id="deg" type="number" min="0" max="180" value="0"> &deg; <button onclick="arm()">Set</button></div>
<div id="msg"></div>
<img id="cam" alt="live view">
<p><a href="/">camera page</a></p>
<script>
const STEPS_PER_MM = 80;
document.getElementById('cam').src = location.protocol + '//' + location.hostname + ':81/stream';
function say(t){ document.getElementById('msg').textContent = t; }
async function cmd(c){
  try {
    const r = await fetch('/carriage/cmd?c=' + encodeURIComponent(c));
    const j = await r.json();
    say(j.error ? 'Error: ' + j.error : 'Sent "' + j.sent + '"' + (j.lines && j.lines.length ? ': ' + j.lines.filter(l => !l.startsWith('STAT')).join(' | ') : ''));
  } catch (e) { say('Cam A did not answer'); }
}
function jog(mm){ cmd('m ' + Math.round(mm * STEPS_PER_MM)); }
function goMm(){ cmd('g ' + Math.round(Number(document.getElementById('mm').value) * STEPS_PER_MM)); }
function arm(){ cmd('s ' + Number(document.getElementById('deg').value)); }
async function stopNow(){ try { await fetch('/carriage/stop'); say('STOP sent'); } catch (e) { say('Cam A did not answer: STOP not sent'); } }
async function poll(){
  try {
    const j = await (await fetch('/carriage/status')).json();
    const s = j.stat;
    if (!j.link || !s) { st.textContent = 'Nano not answering (check the D0/D1 wires and that the Nano is on)'; }
    else st.textContent = 'pos ' + (s.pos / STEPS_PER_MM).toFixed(1) + ' mm | ' + (s.homed ? 'homed' : 'NOT homed') +
      ' | limits L' + s.limL + ' R' + s.limR + ' | arm ' + Number(s.sa).toFixed(0) + '° | ' + (s.mv ? 'MOVING' : 'stopped');
  } catch (e) { st.textContent = 'Cam A not answering'; }
}
setInterval(poll, 500); poll();
</script></body></html>
)rawliteral";

static esp_err_t controlHandler(httpd_req_t *req) {
  if (!checkAuth(req)) return ESP_OK;
  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, CONTROL_HTML, strlen(CONTROL_HTML));
}

// ============================================================================
// Hooks into cam_core.h
// ============================================================================

static void registerBridgeHandlers(httpd_handle_t srv) {
  static httpd_uri_t uris[] = {
    {"/control", HTTP_GET, controlHandler, NULL},
    {"/carriage/status", HTTP_GET, carriageStatusHandler, NULL},
    {"/carriage/cmd", HTTP_GET, carriageCmdHandler, NULL},
    {"/carriage/stop", HTTP_GET, carriageStopHandler, NULL},
    {"/carriage/log", HTTP_GET, carriageLogHandler, NULL},
  };
  for (auto &u : uris) {
    if (httpd_register_uri_handler(srv, &u) != ESP_OK) LOGE("Could not add web page %s", u.uri);
  }
}

static void bridgeInfoJson(char *out, size_t size) {
  snprintf(out, size, ",\"carriageLink\":%s", linkAlive() ? "true" : "false");
}

static void bridgeStatusText(char *out, size_t size) {
  lock();
  uint32_t now = millis();
  bool link = lastStatMs != 0 && now - lastStatMs < LINK_TIMEOUT_MS;
  char age[24];
  if (lastStatMs) snprintf(age, sizeof(age), "%lu ms ago", (unsigned long)(now - lastStatMs));
  else strcpy(age, "never");
  snprintf(out, size,
           "Nano link  : %s (last STAT %s, %lu STATs, %lu lines), watchdog stops %lu%s\n"
           "last line  : %.120s\n",
           link ? "OK" : "DOWN", age, (unsigned long)statSeq, (unsigned long)(nextLineN - 1),
           (unsigned long)watchdogStops, moveFromWeb ? ", web move running" : "", lastLine);
  unlock();
}

static bool bridgeSerialCommand(const String &line) {
  if (line.startsWith("nano ")) {
    String fwd = line.substring(5);
    fwd.trim();
    if (fwd.length()) sendToNano(fwd.c_str());
    return true;
  }
  if (line == "link") {
    char text[400];
    bridgeStatusText(text, sizeof(text));
    Serial.print(text);
    return true;
  }
  return false;
}

// ============================================================================

void setup() {
#if USE_CAMB_LINK
  CamHooks hooks;
  hooks.registerHandlers = camLinkRegisterHandlers;
  hooks.registerStreamHandlers = camLinkRegisterStreamHandlers;
  hooks.infoJson = camLinkInfoJson;
  hooks.statusText = camLinkStatusText;
  hooks.indexExtraHtml = "<a href=\"/b/capture\">Cam B snapshot</a>";
  camLinkLeaderBegin();
  camCoreBegin(hooks);
  camLinkStartStreamServer();
  camLinkLeaderCheck();
#else
  stateMutex = xSemaphoreCreateMutex();
  txMutex = xSemaphoreCreateMutex();
#ifdef CONTROL_PASS
  prepareAuth();
#endif

  // Start the Nano link first, so it is already listening when the web
  // server comes up.
  Serial2.setRxBufferSize(1024);
  Serial2.begin(NANO_BAUD, SERIAL_8N1, NANO_RX_PIN, NANO_TX_PIN);

  CamHooks hooks;
  hooks.registerHandlers = registerBridgeHandlers;
  hooks.infoJson = bridgeInfoJson;
  hooks.statusText = bridgeStatusText;
  hooks.serialCommand = bridgeSerialCommand;
  hooks.serialHelp =
      "Nano bridge:\n"
      "  nano <line>   send a command line to the Nano (e.g. nano p)\n"
      "  link          Nano link status";
  hooks.nanoLinkAlive = linkAlive;
  hooks.indexExtraHtml = "<a href=\"/control\">Carriage control</a>";
  camCoreBegin(hooks);

  // Clear any half line the Nano may have from boot noise, then ask for status.
  xSemaphoreTake(txMutex, portMAX_DELAY);
  Serial2.print('\n');
  xSemaphoreGive(txMutex);
  sendToNano("p");
  xTaskCreatePinnedToCore(bridgeTask, "nano-bridge", 4096, NULL, 2, NULL, 1);
  LOGI("Nano bridge on IO%d (RX) / IO%d (TX), %lu baud. Control page: http://%s/control", NANO_RX_PIN,
       NANO_TX_PIN, (unsigned long)NANO_BAUD, ipText().c_str());
#endif
}

void loop() {
  camCoreLoop();
  delay(20);
}
