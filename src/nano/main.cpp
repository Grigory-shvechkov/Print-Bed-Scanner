// Arduino Nano 33 BLE: controls the whole machine.
//   * Carriage stepper (A4988) and arm servo: see carriage.cpp for pins and
//     commands. The VCarriage Control web page drives these over USB.
//   * Camera lights, wirelessly (below).
//
// The Nano broadcasts the wanted brightness of every camera about 10 times a
// second. The cameras listen and set their flash LED. There are no Bluetooth
// connections, so nothing can drop; see include/light_protocol.h.
//
// Every few seconds the Nano also listens for the cameras' own status
// broadcasts, so it can show which cameras are on and whether they've
// applied the latest command.
//
// Light control (Serial Monitor at 115200 baud, or the button on D9 to GND):
//   on | off | toggle          all cameras
//   <0-100>                    brightness in percent for all cameras, e.g. "40"
//   <cam> on|off|<0-100>       one camera, e.g. "2 on" or "1 25"
//   <cam> release              stop controlling that camera (it keeps its level)
//   status                     detailed camera report
//   scan                       print every Bluetooth device heard for 10 s
//   debug <0-2>                0 = errors only, 1 = normal, 2 = verbose
//   help                       command list
//
// Orange LED: solid = at least one camera heard recently; blinking = none heard.

#include <Arduino.h>
#include <ArduinoBLE.h>
#include "utility/HCI.h" // low-level access, only for error diagnostics
#include <stdarg.h>
#include "light_protocol.h"
#include "carriage.h"

// ============================================================================
// Settings
// ============================================================================

#ifndef DEBUG_LEVEL
#define DEBUG_LEVEL 2
#endif

const int BUTTON_PIN = 9;                     // button to GND, internal pull-up (D2 is the A4988 EN)
const uint16_t CMD_ADV_INTERVAL = 160;        // command broadcast, 0.625 ms units (= 100 ms)
const uint32_t STATUS_SCAN_EVERY_MS = 10000;  // how often to listen for camera status
const uint32_t STATUS_SCAN_MS = 2500;         // how long each listen lasts
const uint32_t VERBOSE_SCAN_MS = 10000;       // "scan" command duration
const uint32_t CAM_STALE_MS = 30000;          // camera counts as gone after this long unheard
const uint32_t READVERTISE_EVERY_MS = 30000;  // re-send the command advert as a safety net
const char *NANO_NAME = "CamLights";          // shows up in phone Bluetooth scanner apps

// ============================================================================
// Logging: "[  12.345] INFO  message"
// ============================================================================

int debugLevel = DEBUG_LEVEL;

void logLine(const char *level, const char *fmt, ...) {
  char buf[256];
  uint32_t ms = millis();
  int n = snprintf(buf, sizeof(buf), "[%5lu.%03lu] %-5s ", (unsigned long)(ms / 1000),
                   (unsigned long)(ms % 1000), level);
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
  va_end(ap);
  Serial.println(buf);
}
#define LOGE(...) logLine("ERROR", __VA_ARGS__)
#define LOGW(...) do { if (debugLevel >= 1) logLine("WARN", __VA_ARGS__); } while (0)
#define LOGI(...) do { if (debugLevel >= 1) logLine("INFO", __VA_ARGS__); } while (0)
#define LOGD(...) do { if (debugLevel >= 2) logLine("DEBUG", __VA_ARGS__); } while (0)

// ============================================================================
// Command state (what we broadcast)
// ============================================================================

uint8_t levels[LP_MAX_CAMS];  // wanted percent per camera, LP_LEVEL_UNSET = not controlled
uint8_t onLevel = 100;        // brightness for "on" and the button
uint8_t session = 0;          // random per boot, so cameras notice when the Nano restarts
uint8_t seq = 0;              // +1 on every change
uint8_t cmdPacket[LP_CMD_LEN]; // must stay in memory: ArduinoBLE keeps a pointer to it
uint32_t lastAdvertiseMs = 0;

// "CAM-1 40%, CAM-2 off" (only the cameras we control)
void describeLevels(char *out, size_t size) {
  size_t o = 0;
  out[0] = '\0';
  for (int i = 0; i < LP_MAX_CAMS && o < size; i++) {
    if (levels[i] == LP_LEVEL_UNSET) continue;
    if (levels[i] == 0) o += snprintf(out + o, size - o, "%sCAM-%d off", o ? ", " : "", i + 1);
    else o += snprintf(out + o, size - o, "%sCAM-%d %u%%", o ? ", " : "", i + 1, levels[i]);
  }
  if (o == 0) snprintf(out, size, "no cameras controlled yet");
}

extern bool scanning; // defined below with the scanning code
extern uint32_t lastScanEndMs;

// The Nano never scans and advertises at the same time: doing both at once
// eventually puts its Bluetooth chip into a state where it refuses every scan
// command (HCI error 0x0C, "Command Disallowed") until reboot. So:
//   * a status scan pauses the broadcast (2.5 s out of every 10 s; the
//     cameras keep their last command, so nothing visible happens)
//   * a new command ends any running scan before broadcasting
// Right after a scan stops, the chip needs a moment before it accepts the
// advertising commands (otherwise BLE.advertise() can hang ~3 s and fail), so
// we let it settle, retry, and loop() keeps retrying if it still failed.
bool broadcastOk = false;

void settleBle(uint32_t ms) {
  uint32_t t0 = millis();
  while (millis() - t0 < ms) BLE.poll();
}

bool advertiseCommand() {
  if (scanning) {
    BLE.stopScan();
    scanning = false;
    lastScanEndMs = millis();
    LOGD("Status scan cut short to send a command");
  }
  settleBle(30);

  lpWriteHeader(cmdPacket, 'L');
  cmdPacket[LP_OFF_SESSION] = session;
  cmdPacket[LP_OFF_SEQ] = seq;
  memcpy(cmdPacket + LP_OFF_LEVELS, levels, LP_MAX_CAMS);

  bool ok = BLE.setManufacturerData(cmdPacket, LP_CMD_LEN);
  if (!ok) {
    LOGE("Command packet doesn't fit in the advert (%d bytes)", LP_CMD_LEN);
    return false;
  }
  char hex[3 * LP_CMD_LEN + 1];
  lpHex(cmdPacket, LP_CMD_LEN, hex, sizeof(hex));
  for (int attempt = 1; attempt <= 3; attempt++) {
    uint32_t t0 = millis();
    ok = BLE.advertise();
    if (ok) {
      if (attempt > 1) LOGW("BLE.advertise() worked on attempt %d", attempt);
      break;
    }
    LOGW("BLE.advertise() attempt %d failed after %lu ms", attempt, (unsigned long)(millis() - t0));
    BLE.stopAdvertise();
    settleBle(100);
  }
  lastAdvertiseMs = millis();
  broadcastOk = ok;
  if (ok) LOGD("Broadcasting seq %u: %s", seq, hex);
  else LOGE("Broadcast is OFF: BLE.advertise() failed 3 times (packet %s). Retrying every second.", hex);
  return ok;
}

// Call after changing levels[].
void publish(const char *why) {
  seq++;
  char desc[120];
  describeLevels(desc, sizeof(desc));
  LOGI("%s -> broadcasting seq %u: %s", why, seq, desc);
  advertiseCommand();
}

void setLevel(int camId, uint8_t percent) {
  if (camId < 1 || camId > LP_MAX_CAMS) return;
  levels[camId - 1] = percent > 100 ? 100 : percent;
}

void setAll(uint8_t percent) {
  for (int i = 0; i < LP_MAX_CAMS; i++) levels[i] = percent > 100 ? 100 : percent;
}

bool anyOn() {
  for (int i = 0; i < LP_MAX_CAMS; i++)
    if (levels[i] != LP_LEVEL_UNSET && levels[i] > 0) return true;
  return false;
}

// ============================================================================
// Camera status (what we hear back)
// ============================================================================

struct CamSeen {
  bool everHeard = false;
  uint32_t lastHeardMs = 0;
  int rssi = 0;
  uint8_t level = 0, source = 0, seenSession = 0, seenSeq = 0, flags = 0;
  char addr[18] = "";
};
CamSeen camsSeen[LP_MAX_CAMS];

bool scanning = false;
bool verboseScan = false;
uint32_t scanStartMs = 0, scanLengthMs = 0, lastScanEndMs = 0;
uint32_t advertsThisScan = 0, statusThisScan = 0, otherGroupThisScan = 0;
int silentScans = 0;
int scanFailures = 0; // BLE.scan() failures in a row

bool camRecent(const CamSeen &c) { return c.everHeard && millis() - c.lastHeardMs < CAM_STALE_MS; }

// Describes whether a camera has caught up with our latest command.
const char *syncText(int camId) {
  const CamSeen &c = camsSeen[camId - 1];
  uint8_t want = levels[camId - 1];
  if (want == LP_LEVEL_UNSET) return "not controlled by the Nano";
  if (c.seenSession != session || c.seenSeq != seq) return "WAITING for latest command";
  if (c.source != LP_SRC_NANO) return "overridden on the camera";
  if (c.level != want) return "MISMATCH";
  return "in sync";
}

void startScan(uint32_t lengthMs, bool verbose) {
  if (scanning) BLE.stopScan();
  BLE.stopAdvertise(); // never scan and advertise at once (see advertiseCommand)
  // false = the radio drops repeat adverts itself (one report per device per
  // scan). Keeps the load low in a crowded room.
  if (!BLE.scan(false)) {
    // Repeat the two steps BLE.scan() does, to log the controller's error codes.
    int e1 = HCI.leSetScanEnable(false, true);
    int e2 = HCI.leSetScanParameters(0x01, 0x0020, 0x0020, 0x00, 0x00);
    int e3 = HCI.leSetScanEnable(true, true);

    scanFailures++;
    LOGE("BLE.scan() failed %d time(s) in a row (HCI codes: disable=0x%02X params=0x%02X enable=0x%02X)",
         scanFailures, e1, e2, e3);
    if (scanFailures >= 5) {
      // The chip is stuck and BLE.end()/begin() can't fix it on this board.
      // Rebooting is safe: the cameras keep their lights until a new command.
      LOGE("Bluetooth scanner is stuck. Rebooting the Nano...");
      Serial.flush();
      delay(100);
      NVIC_SystemReset();
    }
    HCI.leSetScanEnable(false, true);
    scanning = false;
    lastScanEndMs = millis() - STATUS_SCAN_EVERY_MS + 1000;
    advertiseCommand(); // put the broadcast back
    return;
  }
  scanning = true;
  scanFailures = 0;
  verboseScan = verbose;
  scanStartMs = millis();
  scanLengthMs = lengthMs;
  advertsThisScan = statusThisScan = otherGroupThisScan = 0;
  LOGD("Listening for camera status for %lu ms%s", (unsigned long)lengthMs, verbose ? " (verbose)" : "");
}

void handleStatusPacket(BLEDevice &dev, const uint8_t *p) {
  if (p[LP_OFF_VERSION] != LP_VERSION) {
    LOGW("%s sent protocol v%u (ours is v%d): upload the same code to both boards",
         dev.address().c_str(), p[LP_OFF_VERSION], LP_VERSION);
    return;
  }
  if (p[LP_OFF_GROUP] != LIGHT_GROUP) {
    otherGroupThisScan++;
    LOGD("Ignoring camera in another LIGHT_GROUP (%u, ours %d) at %s", p[LP_OFF_GROUP], LIGHT_GROUP,
         dev.address().c_str());
    return;
  }
  int id = p[LP_OFF_CAM_ID];
  if (id < 1 || id > LP_MAX_CAMS) {
    LOGW("Camera reports invalid CAM_ID %d", id);
    return;
  }
  statusThisScan++;
  CamSeen &c = camsSeen[id - 1];
  String addr = dev.address();
  bool wasRecent = camRecent(c);
  uint8_t oldLevel = c.level, oldSource = c.source;

  if (c.everHeard && strcmp(c.addr, addr.c_str()) != 0)
    LOGW("CAM-%d is now at %s (was %s): two cameras with the same CAM_ID?", id, addr.c_str(), c.addr);

  c.lastHeardMs = millis();
  c.rssi = dev.rssi();
  c.level = p[LP_OFF_LEVEL];
  c.source = p[LP_OFF_SOURCE];
  c.seenSession = p[LP_OFF_SEEN_SESSION];
  c.seenSeq = p[LP_OFF_SEEN_SEQ];
  c.flags = p[LP_OFF_FLAGS];
  strncpy(c.addr, addr.c_str(), sizeof(c.addr) - 1);

  if (!c.everHeard) LOGI("Found CAM-%d at %s (RSSI %d dBm)", id, c.addr, c.rssi);
  else if (!wasRecent) LOGI("CAM-%d is back (RSSI %d dBm)", id, c.rssi);
  c.everHeard = true;

  if (wasRecent && (oldLevel != c.level || oldSource != c.source))
    LOGI("CAM-%d light is now %u%% (set by %s)", id, c.level, lpSourceName(c.source));

  char hex[3 * LP_STATUS_LEN + 1];
  lpHex(p, LP_STATUS_LEN, hex, sizeof(hex));
  LOGD("Status CAM-%d: %u%% by %s, has seq %02X/%u, hears Nano: %s, RSSI %d | %s", id, c.level,
       lpSourceName(c.source), c.seenSession, c.seenSeq, (c.flags & LP_FLAG_HEARING_NANO) ? "yes" : "NO",
       c.rssi, hex);
}

void handleScanResult(BLEDevice dev) {
  advertsThisScan++;
  uint8_t data[32];
  int len = 0;
  if (dev.hasManufacturerData()) {
    len = dev.manufacturerDataLength();
    if (len > (int)sizeof(data)) len = sizeof(data);
    dev.manufacturerData(data, len);
  }

  if (verboseScan) {
    char hex[3 * 32 + 1] = "";
    if (len) lpHex(data, len, hex, sizeof(hex));
    String name = dev.localName();
    Serial.print("  ");
    Serial.print(dev.address());
    Serial.print("  RSSI ");
    Serial.print(dev.rssi());
    if (name.length()) {
      Serial.print("  name \"");
      Serial.print(name);
      Serial.print("\"");
    }
    if (len) {
      Serial.print("  data ");
      Serial.print(hex);
    }
    if (lpIsStatus(data, len)) Serial.print("   <-- camera status");
    if (lpIsCommand(data, len)) Serial.print("   <-- another Nano's command!");
    Serial.println();
  }

  if (lpIsStatus(data, len)) handleStatusPacket(dev, data);
  else if (lpIsCommand(data, len) && data[LP_OFF_GROUP] == LIGHT_GROUP)
    LOGW("Another Nano at %s is broadcasting in LIGHT_GROUP %d: the cameras will obey both!",
         dev.address().c_str(), LIGHT_GROUP);
}

void printSummary() {
  char line[200];
  size_t o = snprintf(line, sizeof(line), "Cameras:");
  int shown = 0;
  for (int id = 1; id <= LP_MAX_CAMS; id++) {
    const CamSeen &c = camsSeen[id - 1];
    if (!c.everHeard) continue; // only list cameras that actually exist
    shown++;
    if (!camRecent(c))
      o += snprintf(line + o, sizeof(line) - o, " | CAM-%d NOT HEARD", id);
    else
      o += snprintf(line + o, sizeof(line) - o, " | CAM-%d %u%% %s", id, c.level, syncText(id));
    if (o >= sizeof(line)) break;
  }
  if (!shown) snprintf(line, sizeof(line), "Cameras: none heard yet");
  LOGI("%s  (scan heard %lu devices)", line, (unsigned long)advertsThisScan);

  if (!shown)
    LOGW("No camera status heard. Check: cameras powered and running the new firmware, LIGHT_GROUP %d "
         "on both, within range. Type \"scan\" to list every device the Nano can hear.", LIGHT_GROUP);
  if (otherGroupThisScan)
    LOGW("Heard %lu camera(s) from another LIGHT_GROUP; is your group number the same on all boards?",
         (unsigned long)otherGroupThisScan);
  for (int id = 1; id <= LP_MAX_CAMS; id++) {
    const CamSeen &c = camsSeen[id - 1];
    if (camRecent(c) && !(c.flags & LP_FLAG_HEARING_NANO))
      LOGW("CAM-%d says it can't hear the Nano's commands (Nano RSSI there unknown; try moving closer)", id);
  }
}

void printStatusReport() {
  char desc[120];
  describeLevels(desc, sizeof(desc));
  Serial.println("---------------- status ----------------");
  Serial.print("Nano: LIGHT_GROUP ");
  Serial.print(LIGHT_GROUP);
  Serial.print(", session ");
  Serial.print(session, HEX);
  Serial.print(", seq ");
  Serial.print(seq);
  Serial.print(", address ");
  Serial.println(BLE.address());
  Serial.print("Broadcasting: ");
  Serial.println(desc);
  int heard = 0;
  for (int id = 1; id <= LP_MAX_CAMS; id++) {
    const CamSeen &c = camsSeen[id - 1];
    if (!c.everHeard) continue;
    heard++;
    char row[200];
    {
      snprintf(row, sizeof(row),
               "  CAM-%d  %3u%% by %-13s | %-26s | hears Nano: %-3s | RSSI %4d | last heard %lu s ago | %s",
               id, c.level, lpSourceName(c.source), syncText(id), (c.flags & LP_FLAG_HEARING_NANO) ? "yes" : "NO",
               c.rssi, (unsigned long)((millis() - c.lastHeardMs) / 1000), c.addr);
    }
    Serial.println(row);
  }
  if (!heard) Serial.println("  No camera has been heard since the Nano booted.");
  Serial.println("----------------------------------------");
}

void updateScanning() {
  uint32_t now = millis();
  if (!scanning) {
    if (now - lastScanEndMs >= STATUS_SCAN_EVERY_MS) startScan(STATUS_SCAN_MS, false);
    return;
  }

  // Drain everything the scanner has queued.
  for (int i = 0; i < 20; i++) {
    BLEDevice dev = BLE.available();
    if (!dev) break;
    handleScanResult(dev);
  }

  if (now - scanStartMs >= scanLengthMs) {
    BLE.stopScan();
    scanning = false;
    lastScanEndMs = now;
    advertiseCommand(); // resume the broadcast
    if (verboseScan) Serial.println("---- end of device list ----");
    LOGD("Status listen done: %lu devices, %lu camera status packets", (unsigned long)advertsThisScan,
         (unsigned long)statusThisScan);
    silentScans = advertsThisScan ? 0 : silentScans + 1;
    if (silentScans >= 3)
      LOGW("The Nano's scanner heard no Bluetooth devices %d times in a row. If cameras stay 'NOT HEARD', "
           "press the Nano's reset button.", silentScans);
    printSummary();
  }
}

// ============================================================================
// Serial commands and button
// ============================================================================

void printHelp() {
  carriagePrintHelp();
  Serial.println("Light commands:");
  Serial.println("  on | off | toggle        all cameras");
  Serial.println("  <0-100>                  brightness % for all cameras, e.g. 40");
  Serial.println("  <cam> on|off|<0-100>     one camera, e.g. \"2 on\" or \"1 25\"");
  Serial.println("  <cam> release            stop controlling that camera");
  Serial.println("  status                   detailed camera report");
  Serial.println("  scan                     list every Bluetooth device heard for 10 s");
  Serial.println("  debug <0-2>              0 = errors only, 1 = normal, 2 = verbose");
}

bool isNumber(const String &s) {
  if (!s.length()) return false;
  for (unsigned i = 0; i < s.length(); i++)
    if (!isDigit(s[i])) return false;
  return true;
}

void handleCommand(String line) {
  line.trim();
  if (!line.length()) return;
  if (carriageHandleLine(line)) return; // carriage / arm commands (see carriage.cpp)
  line.toLowerCase();
  LOGD("Command: \"%s\"", line.c_str());

  if (line == "help" || line == "?") { printHelp(); return; }
  if (line == "status") { printStatusReport(); return; }
  if (line == "scan") {
    Serial.println("---- every Bluetooth device heard in the next 10 s (commands paused meanwhile) ----");
    startScan(VERBOSE_SCAN_MS, true);
    return;
  }
  if (line.startsWith("debug ")) {
    debugLevel = constrain(line.substring(6).toInt(), 0, 2);
    Serial.print("Debug level is now ");
    Serial.println(debugLevel);
    return;
  }
  if (line == "on") { setAll(onLevel); publish("All on"); return; }
  if (line == "off") { setAll(0); publish("All off"); return; }
  if (line == "toggle") {
    bool turnOn = !anyOn();
    setAll(turnOn ? onLevel : 0);
    publish(turnOn ? "Toggle: all on" : "Toggle: all off");
    return;
  }
  if (isNumber(line)) {
    int v = constrain(line.toInt(), 0, 100);
    if (v > 0) onLevel = v;
    setAll(v);
    publish("All set");
    return;
  }

  int space = line.indexOf(' ');
  if (space > 0 && isNumber(line.substring(0, space))) {
    int id = line.substring(0, space).toInt();
    String arg = line.substring(space + 1);
    arg.trim();
    if (id < 1 || id > LP_MAX_CAMS) {
      Serial.print("Camera number must be 1-");
      Serial.println(LP_MAX_CAMS);
      return;
    }
    char why[40];
    snprintf(why, sizeof(why), "CAM-%d %s", id, arg.c_str());
    if (arg == "on") { setLevel(id, onLevel); publish(why); return; }
    if (arg == "off") { setLevel(id, 0); publish(why); return; }
    if (arg == "release") { levels[id - 1] = LP_LEVEL_UNSET; publish(why); return; }
    if (isNumber(arg)) { setLevel(id, constrain(arg.toInt(), 0, 100)); publish(why); return; }
  }
  Serial.print("ERR unknown command: ");
  Serial.println(line);
  printHelp();
}

// Reads serial without blocking. While a carriage move runs, a '!' anywhere
// in the incoming bytes stops it at once; everything else waits in the buffer
// and runs after the move ends.
void readSerial(bool moving) {
  static String buf;
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == '\r') ch = '\n';
    if (moving && ch == '!') {
      carriageStop();
      continue;
    }
    if (buf.length() < 256) buf += ch;
  }
  if (moving) return;
  int nl;
  while ((nl = buf.indexOf('\n')) >= 0) {
    String line = buf.substring(0, nl);
    buf.remove(0, nl + 1);
    handleCommand(line);
  }
}

// ============================================================================
// Hooks for the carriage code (moves are blocking, see carriage.cpp)
// ============================================================================

// A move can last a long time (or forever, for "c"). Don't leave the light
// broadcast paused by a status scan for that whole time.
void carriageBeforeMove() {
  if (scanning) advertiseCommand(); // ends the scan and resumes the broadcast
}

// Runs every 64 steps during a move: must be quick. Only STOP is acted on;
// other commands, the button and status scans wait until the move ends.
void carriageBackground() {
  readSerial(true);
  static uint32_t lastPoll = 0;
  if (millis() - lastPoll >= 20) { // BLE.poll() is slow; not on every call
    lastPoll = millis();
    BLE.poll();
  }
}

void readButton() {
  static bool lastStable = HIGH, lastRead = HIGH;
  static uint32_t changedAt = 0;
  bool now = digitalRead(BUTTON_PIN);
  if (now != lastRead) {
    lastRead = now;
    changedAt = millis();
  }
  if (millis() - changedAt > 30 && now != lastStable) {
    lastStable = now;
    if (now == LOW) {
      bool turnOn = !anyOn();
      setAll(turnOn ? onLevel : 0);
      publish(turnOn ? "Button: all on" : "Button: all off");
    }
  }
}

void updateLed() {
  bool anyRecent = false;
  for (const CamSeen &c : camsSeen)
    if (camRecent(c)) anyRecent = true;
  digitalWrite(LED_BUILTIN, anyRecent ? HIGH : ((millis() / 500) % 2 ? HIGH : LOW));
}

// ============================================================================
// Startup
// ============================================================================

uint8_t randomByte() {
  // nRF52840 hardware random number generator
  NRF_RNG->EVENTS_VALRDY = 0;
  NRF_RNG->TASKS_START = 1;
  uint32_t t0 = millis();
  while (!NRF_RNG->EVENTS_VALRDY && millis() - t0 < 10) {}
  uint8_t v = NRF_RNG->EVENTS_VALRDY ? (uint8_t)NRF_RNG->VALUE : (uint8_t)(micros() ^ (micros() >> 8));
  NRF_RNG->TASKS_STOP = 1;
  return v;
}

void printResetReason() {
  uint32_t r = NRF_POWER->RESETREAS;
  NRF_POWER->RESETREAS = 0xFFFFFFFF; // clear for next time
  const char *why = "power on / USB plug-in";
  if (r & 0x1) why = "reset button";
  else if (r & 0x2) why = "WATCHDOG";
  else if (r & 0x4) why = "software reset (e.g. after upload)";
  else if (r & 0x8) why = "CPU LOCKUP (crash)";
  else if (r & 0x10000) why = "wake from sleep";
  LOGI("Reset reason: %s (RESETREAS 0x%08lX)", why, (unsigned long)r);
}

void setup() {
  carriageSetup(); // first, so the stepper driver and servo pins are set right away
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 2000) {} // give the Serial Monitor a moment to attach

  pinMode(BUTTON_PIN, INPUT_PULLUP);
  pinMode(LED_BUILTIN, OUTPUT);

  LOGI("===== Nano 33 BLE light controller (built %s %s) =====", __DATE__, __TIME__);
  printResetReason();
  session = randomByte();
  for (int i = 0; i < LP_MAX_CAMS; i++) levels[i] = LP_LEVEL_UNSET; // don't touch lights until told to

  if (!BLE.begin()) {
    LOGE("Starting Bluetooth failed! Press reset. (LED blinks fast)");
    while (true) {
      digitalWrite(LED_BUILTIN, !digitalRead(LED_BUILTIN));
      delay(100);
    }
  }
  BLE.setLocalName(NANO_NAME);
  BLE.setConnectable(false);              // broadcast only
  BLE.setAdvertisingInterval(CMD_ADV_INTERVAL);
  LOGI("Bluetooth up, address %s, LIGHT_GROUP %d, session %02X, debug level %d", BLE.address().c_str(),
       LIGHT_GROUP, session, debugLevel);

  if (advertiseCommand()) LOGI("Broadcasting commands every %u ms", CMD_ADV_INTERVAL * 625 / 1000);
  LOGI("Cameras keep their current light until you send a command. Type \"help\" for commands.");
  lastScanEndMs = millis() - STATUS_SCAN_EVERY_MS + 1000; // first status listen after 1 s
}

void loop() {
  BLE.poll();
  readSerial(false);
  carriageLoop();
  readButton();
  updateScanning();
  if (!scanning && !broadcastOk && millis() - lastAdvertiseMs > 1000) {
    LOGW("Retrying the broadcast...");
    advertiseCommand();
  } else if (!scanning && millis() - lastAdvertiseMs > READVERTISE_EVERY_MS) {
    LOGD("Re-sending command advert (safety net)");
    advertiseCommand();
  }
  updateLed();
}
