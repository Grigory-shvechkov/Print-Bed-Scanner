// ESP32-CAM (AI-Thinker): camera web server + flash LED controlled over Bluetooth.
//
// Wi-Fi: the board creates its own network "ESP32-CAM-<CAM_ID>" and serves
//   /           page with live stream, light buttons and a status box
//   /capture    single JPEG snapshot
//   :81/stream  MJPEG live stream
//   /flash?level=0..100  (or ?on=1 / ?on=0)  set the flash LED
//   /status     plain-text debug status
//
// Bluetooth: listens for the Nano 33 BLE's broadcast commands and sends out
// its own status broadcast. No connections; see include/light_protocol.h.
//
// Serial Monitor (115200 baud): type "help" for debug commands.

#include <Arduino.h>
#include <WiFi.h>
#include <atomic>
#include <stdarg.h>
#include "esp_camera.h"
#include "esp_http_server.h"
#include <NimBLEDevice.h>
#include "light_protocol.h"

// ============================================================================
// Settings
// ============================================================================

// Each camera needs its own number, 1..LP_MAX_CAMS. Set it in platformio.ini.
#ifndef CAM_ID
#define CAM_ID 1
#endif
#if CAM_ID < 1 || CAM_ID > LP_MAX_CAMS
#error "CAM_ID must be between 1 and LP_MAX_CAMS (8)"
#endif
#define STR_(x) #x
#define STR(x) STR_(x)
#define CAM_NAME "CAM-" STR(CAM_ID)

// Wi-Fi network this camera creates (each camera gets its own name).
// The password must be at least 8 characters.
static const char *AP_SSID = "ESP32-CAM-" STR(CAM_ID);
static const char *AP_PASS = "camera123";

// 0 = errors only, 1 = normal, 2 = verbose. Change at runtime with "debug N".
#ifndef DEBUG_LEVEL
#define DEBUG_LEVEL 2
#endif

// Bluetooth timing. Scanning shares the radio with Wi-Fi, so listen for
// SCAN_WINDOW_MS out of every SCAN_INTERVAL_MS. The Nano repeats its command
// every 100 ms, so this still catches it several times a second.
static const uint16_t SCAN_INTERVAL_MS = 100;
static const uint16_t SCAN_WINDOW_MS = 50;
static const uint16_t STATUS_ADV_INTERVAL = 800;     // our status advert, in 0.625 ms units (= 500 ms)
static const uint32_t LINK_TIMEOUT_MS = 6000;        // no command for this long = "not hearing the Nano"
                                                     // (the Nano pauses 2.5 s every 10 s to listen)
static const uint32_t STATS_EVERY_MS = 10000;        // periodic one-line summary
static const uint32_t STATUS_ADV_MIN_GAP_MS = 250;   // don't rebuild our advert more often than this

// AI-Thinker ESP32-CAM pin map
#define PWDN_GPIO_NUM 32
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM 0
#define SIOD_GPIO_NUM 26
#define SIOC_GPIO_NUM 27
#define Y9_GPIO_NUM 35
#define Y8_GPIO_NUM 34
#define Y7_GPIO_NUM 39
#define Y6_GPIO_NUM 36
#define Y5_GPIO_NUM 21
#define Y4_GPIO_NUM 19
#define Y3_GPIO_NUM 18
#define Y2_GPIO_NUM 5
#define VSYNC_GPIO_NUM 25
#define HREF_GPIO_NUM 23
#define PCLK_GPIO_NUM 22
#define FLASH_LED_PIN 4

// PWM for the flash LED. The camera clock (XCLK) uses LEDC channel 0 in the
// low-speed group; channel 2 is in the high-speed group, so they can't clash.
#define FLASH_LEDC_CHANNEL 2
#define FLASH_PWM_FREQ 5000
#define FLASH_PWM_BITS 8

// Newer ESP32 Arduino cores free the Bluetooth memory at boot unless the
// program says it uses BLE. Without this, NimBLE crashes on startup with
// "esp_bt_controller_init ... ESP_ERR_INVALID_STATE".
bool bleInUse(void) { return true; }

// ============================================================================
// Logging: "[  12.345] INFO  message"
// ============================================================================

static volatile int debugLevel = DEBUG_LEVEL;

static void logLine(const char *level, const char *fmt, ...) {
  char buf[320];
  uint32_t ms = millis();
  int n = snprintf(buf, sizeof(buf), "[%5lu.%03lu] %-5s ", (unsigned long)(ms / 1000),
                   (unsigned long)(ms % 1000), level);
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
  va_end(ap);
  Serial.println(buf); // one call per line, so lines from different tasks don't mix
}
#define LOGE(...) logLine("ERROR", __VA_ARGS__)
#define LOGW(...) do { if (debugLevel >= 1) logLine("WARN", __VA_ARGS__); } while (0)
#define LOGI(...) do { if (debugLevel >= 1) logLine("INFO", __VA_ARGS__); } while (0)
#define LOGD(...) do { if (debugLevel >= 2) logLine("DEBUG", __VA_ARGS__); } while (0)

// ============================================================================
// State shared between tasks (Bluetooth task, web server tasks, loop)
// ============================================================================

static portMUX_TYPE lightMux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t lightPercent = 0;          // guarded by lightMux
static uint8_t lightSource = LP_SRC_BOOT; // guarded by lightMux
static std::atomic<bool> statusDirty{true}; // our status advert needs rebuilding

// What we know about the Nano's broadcasts
static std::atomic<uint32_t> lastCmdMs{0};      // millis() of the last command packet (0 = never)
static std::atomic<int> lastCmdRssi{0};
static std::atomic<uint8_t> seenSession{0}, seenSeq{0};
static bool haveSeenCmd = false;                // only touched by the Bluetooth task
static std::atomic<uint32_t> cmdPacketsWindow{0}; // command packets since the last stats line
static std::atomic<uint32_t> cmdUpdatesTotal{0};  // packets that carried something new
static std::atomic<uint32_t> otherGroupWindow{0}; // commands from a Nano in another LIGHT_GROUP
static std::atomic<uint32_t> badVersionWindow{0}; // commands with a different LP_VERSION
static std::atomic<uint32_t> advertsWindow{0};    // all BLE adverts heard (any device)
static std::atomic<uint8_t> otherGroupSeen{0};

// Camera / web stats
static std::atomic<uint32_t> framesWindow{0};
static std::atomic<int> streamViewers{0};
static std::atomic<uint32_t> captureFailures{0};

static uint8_t percentToDuty(uint8_t percent) {
  // Square curve, so low percentages give finer control (LEDs look very
  // bright even at small duty cycles).
  if (percent == 0) return 0;
  uint32_t duty = (uint32_t)percent * percent * 255 / 10000;
  return duty < 1 ? 1 : (uint8_t)duty;
}

static void getLight(uint8_t &percent, uint8_t &source) {
  portENTER_CRITICAL(&lightMux);
  percent = lightPercent;
  source = lightSource;
  portEXIT_CRITICAL(&lightMux);
}

static void setLight(uint8_t percent, uint8_t source) {
  if (percent > 100) percent = 100;
  portENTER_CRITICAL(&lightMux);
  uint8_t oldPercent = lightPercent;
  uint8_t oldSource = lightSource;
  lightPercent = percent;
  lightSource = source;
  portEXIT_CRITICAL(&lightMux);

  uint8_t duty = percentToDuty(percent);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(FLASH_LED_PIN, duty);      // core 3.x: write by pin
#else
  ledcWrite(FLASH_LEDC_CHANNEL, duty); // core 2.x: write by channel
#endif
  statusDirty = true;

  if (oldPercent != percent || oldSource != source) {
    LOGI("Light %u%% -> %u%% (PWM %u/255), set by %s", oldPercent, percent, duty, lpSourceName(source));
  } else {
    LOGD("Light stays at %u%% (repeat from %s)", percent, lpSourceName(source));
  }
}

static bool initFlash() {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  bool ok = ledcAttachChannel(FLASH_LED_PIN, FLASH_PWM_FREQ, FLASH_PWM_BITS, FLASH_LEDC_CHANNEL);
#else
  bool ok = ledcSetup(FLASH_LEDC_CHANNEL, FLASH_PWM_FREQ, FLASH_PWM_BITS) != 0;
  ledcAttachPin(FLASH_LED_PIN, FLASH_LEDC_CHANNEL);
#endif
  if (!ok) LOGE("Flash LED PWM setup failed (GPIO %d, LEDC channel %d)", FLASH_LED_PIN, FLASH_LEDC_CHANNEL);
  else LOGD("Flash LED PWM ready: GPIO %d, LEDC channel %d, %d Hz, %d bits", FLASH_LED_PIN,
            FLASH_LEDC_CHANNEL, FLASH_PWM_FREQ, FLASH_PWM_BITS);
  setLight(0, LP_SRC_BOOT);
  return ok;
}

static bool hearingNano() {
  uint32_t last = lastCmdMs;
  return last != 0 && millis() - last < LINK_TIMEOUT_MS;
}

// ============================================================================
// Status text (Serial "status" command and /status web page)
// ============================================================================

static void buildStatusText(char *out, size_t size) {
  uint8_t percent, source;
  getLight(percent, source);
  uint32_t now = millis();
  uint32_t last = lastCmdMs;
  char nanoLine[160];
  if (last == 0) {
    snprintf(nanoLine, sizeof(nanoLine), "never heard (is the Nano on? same LIGHT_GROUP %d?)", LIGHT_GROUP);
  } else {
    snprintf(nanoLine, sizeof(nanoLine), "%s, last command %lu ms ago, RSSI %d dBm, session %02X seq %u",
             hearingNano() ? "hearing it" : "LOST", (unsigned long)(now - last), (int)lastCmdRssi,
             (unsigned)seenSession, (unsigned)seenSeq);
  }
  snprintf(out, size,
           "%s  (uptime %lu s, LIGHT_GROUP %d, protocol v%d)\n"
           "light      : %u%% (PWM %u/255), set by %s\n"
           "Nano       : %s\n"
           "             %lu updates applied since boot\n"
           "Wi-Fi      : \"%s\", %d client(s) connected, IP %s\n"
           "stream     : %d viewer(s), %lu capture failure(s)\n"
           "memory     : heap %lu KB free (lowest %lu KB), PSRAM %lu KB free\n",
           CAM_NAME, (unsigned long)(now / 1000), LIGHT_GROUP, LP_VERSION,
           percent, percentToDuty(percent), lpSourceName(source),
           nanoLine, (unsigned long)cmdUpdatesTotal,
           AP_SSID, WiFi.softAPgetStationNum(), WiFi.softAPIP().toString().c_str(),
           (int)streamViewers, (unsigned long)captureFailures,
           (unsigned long)(ESP.getFreeHeap() / 1024), (unsigned long)(ESP.getMinFreeHeap() / 1024),
           (unsigned long)(ESP.getFreePsram() / 1024));
}

// ============================================================================
// Web server
// ============================================================================

static httpd_handle_t server = NULL;       // port 80: page, capture, flash, status
static httpd_handle_t streamServer = NULL; // port 81: stream (so it doesn't block the others)

static const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html><head><meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32-CAM</title>
<style>body{font-family:sans-serif;text-align:center;background:#111;color:#eee}
img{max-width:100%;border:2px solid #444;margin-top:10px}
button{font-size:1rem;padding:8px 16px;margin:4px}
pre{display:inline-block;text-align:left;background:#222;padding:8px;font-size:.8rem}</style></head>
<body><h2 id="t">ESP32-CAM</h2>
<button onclick="snap()">Snapshot</button>
<button onclick="lvl(0)">Light off</button>
<button onclick="lvl(25)">25%</button>
<button onclick="lvl(50)">50%</button>
<button onclick="lvl(100)">100%</button>
<div><img id="cam"></div>
<pre id="st">loading status...</pre>
<script>
document.getElementById('cam').src = location.protocol + '//' + location.hostname + ':81/stream';
function snap(){ window.open('/capture?t=' + Date.now(), '_blank'); }
function lvl(n){ fetch('/flash?level=' + n).then(r => r.text()).then(t => st.textContent = t); }
function poll(){ fetch('/status').then(r => r.text()).then(t => st.textContent = t).catch(() => {}); }
setInterval(poll, 2000); poll();
</script></body></html>
)rawliteral";

static esp_err_t indexHandler(httpd_req_t *req) {
  LOGD("HTTP GET /");
  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, INDEX_HTML, strlen(INDEX_HTML));
}

static esp_err_t statusHandler(httpd_req_t *req) {
  char text[900];
  buildStatusText(text, sizeof(text));
  httpd_resp_set_type(req, "text/plain");
  return httpd_resp_sendstr(req, text);
}

static esp_err_t captureHandler(httpd_req_t *req) {
  uint32_t t0 = millis();
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) {
    captureFailures++;
    LOGE("Snapshot: camera returned no frame");
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=capture.jpg");
  esp_err_t res = httpd_resp_send(req, (const char *)fb->buf, fb->len);
  LOGI("Snapshot: %u bytes, %ux%u, %lu ms", (unsigned)fb->len, fb->width, fb->height,
       (unsigned long)(millis() - t0));
  esp_camera_fb_return(fb);
  return res;
}

#define PART_BOUNDARY "123456789000000000000987654321"
static const char *STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char *STREAM_BOUNDARY = "\r\n--" PART_BOUNDARY "\r\n";
static const char *STREAM_PART = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

static esp_err_t streamHandler(httpd_req_t *req) {
  char partBuf[64];
  esp_err_t res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
  if (res != ESP_OK) return res;

  int viewers = ++streamViewers;
  LOGI("Stream: viewer connected (%d watching)", viewers);
  uint32_t frames = 0, t0 = millis();

  while (true) {
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
      captureFailures++;
      LOGE("Stream: camera returned no frame");
      res = ESP_FAIL;
      break;
    }
    size_t hlen = snprintf(partBuf, sizeof(partBuf), STREAM_PART, fb->len);
    res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, partBuf, hlen);
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, (const char *)fb->buf, fb->len);
    esp_camera_fb_return(fb);
    if (res != ESP_OK) break; // viewer went away
    frames++;
    framesWindow++;
  }

  uint32_t secs = (millis() - t0) / 1000;
  viewers = --streamViewers;
  LOGI("Stream: viewer left after %lu s, %lu frames (%d still watching)", (unsigned long)secs,
       (unsigned long)frames, viewers);
  return res;
}

static esp_err_t flashHandler(httpd_req_t *req) {
  char query[32] = {0}, val[8] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    if (httpd_query_key_value(query, "level", val, sizeof(val)) == ESP_OK) {
      LOGD("HTTP /flash?level=%s", val);
      setLight((uint8_t)constrain(atoi(val), 0, 100), LP_SRC_WEB);
    } else if (httpd_query_key_value(query, "on", val, sizeof(val)) == ESP_OK) {
      LOGD("HTTP /flash?on=%s", val);
      setLight(atoi(val) ? 100 : 0, LP_SRC_WEB);
    }
  }
  return statusHandler(req);
}

static void startServers() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();

  httpd_uri_t indexUri = {"/", HTTP_GET, indexHandler, NULL};
  httpd_uri_t captureUri = {"/capture", HTTP_GET, captureHandler, NULL};
  httpd_uri_t flashUri = {"/flash", HTTP_GET, flashHandler, NULL};
  httpd_uri_t statusUri = {"/status", HTTP_GET, statusHandler, NULL};
  esp_err_t err = httpd_start(&server, &config);
  if (err == ESP_OK) {
    httpd_register_uri_handler(server, &indexUri);
    httpd_register_uri_handler(server, &captureUri);
    httpd_register_uri_handler(server, &flashUri);
    httpd_register_uri_handler(server, &statusUri);
    LOGI("Web server running on port %d", config.server_port);
  } else {
    LOGE("Web server failed to start (port %d): %s", config.server_port, esp_err_to_name(err));
  }

  config.server_port = 81;
  config.ctrl_port += 1;
  httpd_uri_t streamUri = {"/stream", HTTP_GET, streamHandler, NULL};
  err = httpd_start(&streamServer, &config);
  if (err == ESP_OK) {
    httpd_register_uri_handler(streamServer, &streamUri);
    LOGI("Stream server running on port %d", config.server_port);
  } else {
    LOGE("Stream server failed to start (port %d): %s", config.server_port, esp_err_to_name(err));
  }
}

// ============================================================================
// Camera
// ============================================================================

static bool initCamera() {
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  // GRAB_WHEN_EMPTY: the camera pauses when its frame buffers are full instead
  // of overflowing them. GRAB_LATEST overflowed constantly ("cam_hal: FB-OVF"
  // many times a second), and printing that from an interrupt starved Bluetooth.
  config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;

  if (psramFound()) {
    config.frame_size = FRAMESIZE_VGA; // 640x480; try SVGA/XGA/UXGA for bigger
    config.jpeg_quality = 12;          // 0-63, lower = better quality
    config.fb_count = 2;
    config.fb_location = CAMERA_FB_IN_PSRAM;
    LOGD("PSRAM found (%lu KB): VGA frames, 2 frame buffers in PSRAM",
         (unsigned long)(ESP.getPsramSize() / 1024));
  } else {
    LOGW("No PSRAM found: using small QVGA frames and 1 buffer");
    config.frame_size = FRAMESIZE_QVGA;
    config.jpeg_quality = 15;
    config.fb_count = 1;
    config.fb_location = CAMERA_FB_IN_DRAM;
  }

  esp_log_level_set("cam_hal", ESP_LOG_ERROR); // hide overflow warnings if any remain
  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    LOGE("Camera init failed: 0x%x (%s)", err, esp_err_to_name(err));
    if (err == ESP_ERR_NOT_FOUND || err == 0x105)
      LOGE("  -> camera not detected: check the ribbon cable is fully in and the latch closed");
    return false;
  }
  sensor_t *s = esp_camera_sensor_get();
  if (s) LOGI("Camera OK (sensor PID 0x%02X)", s->id.PID);
  return true;
}

// ============================================================================
// Bluetooth: listen for Nano commands, broadcast our status
// ============================================================================

class CommandListener : public NimBLEAdvertisedDeviceCallbacks {
  void onResult(NimBLEAdvertisedDevice *dev) override {
    advertsWindow++;
    if (!dev->haveManufacturerData()) return;
    std::string m = dev->getManufacturerData();
    const uint8_t *p = (const uint8_t *)m.data();
    int len = (int)m.size();
    if (!lpIsCommand(p, len)) return; // some other device

    if (p[LP_OFF_VERSION] != LP_VERSION) {
      badVersionWindow++;
      return;
    }
    if (p[LP_OFF_GROUP] != LIGHT_GROUP) {
      otherGroupWindow++;
      otherGroupSeen = p[LP_OFF_GROUP];
      return;
    }

    bool wasHearing = hearingNano();
    lastCmdMs = millis();
    lastCmdRssi = dev->getRSSI();
    cmdPacketsWindow++;
    if (!wasHearing) {
      LOGI("Hearing the Nano (%s, RSSI %d dBm)", dev->getAddress().toString().c_str(), dev->getRSSI());
      statusDirty = true;
    }

    uint8_t session = p[LP_OFF_SESSION];
    uint8_t seq = p[LP_OFF_SEQ];
    uint8_t want = p[LP_OFF_LEVELS + CAM_ID - 1];
    if (haveSeenCmd && session == seenSession && seq == seenSeq) return; // nothing new

    char hex[3 * LP_CMD_LEN + 1];
    lpHex(p, LP_CMD_LEN, hex, sizeof(hex));
    LOGD("New command packet: %s", hex);
    if (!haveSeenCmd) {
      LOGI("First command from the Nano: session %02X seq %u", session, seq);
    } else if (session != seenSession) {
      LOGI("The Nano restarted (session %02X -> %02X), taking its current state", (unsigned)seenSession, session);
    } else if ((uint8_t)(seq - seenSeq) > 1) {
      LOGD("Skipped %u update(s) (normal: the full state is resent every 100 ms)",
           (unsigned)(uint8_t)(seq - seenSeq - 1));
    }
    haveSeenCmd = true;
    seenSession = session;
    seenSeq = seq;
    cmdUpdatesTotal++;

    if (want == LP_LEVEL_UNSET) {
      LOGD("Command seq %u has no level for %s, leaving the light as it is", seq, CAM_NAME);
    } else {
      LOGD("Command seq %u: %s -> %u%%", seq, CAM_NAME, want);
      setLight(want, LP_SRC_NANO);
    }
    statusDirty = true; // so the Nano sees we're in sync
  }
};

static void updateStatusAdvert() {
  uint8_t percent, source;
  getLight(percent, source);
  uint8_t pkt[LP_STATUS_LEN];
  lpWriteHeader(pkt, 'S');
  pkt[LP_OFF_CAM_ID] = CAM_ID;
  pkt[LP_OFF_LEVEL] = percent;
  pkt[LP_OFF_SOURCE] = source;
  pkt[LP_OFF_SEEN_SESSION] = seenSession;
  pkt[LP_OFF_SEEN_SEQ] = seenSeq;
  pkt[LP_OFF_FLAGS] = hearingNano() ? LP_FLAG_HEARING_NANO : 0;

  NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
  adv->stop();
  adv->setManufacturerData(std::string((const char *)pkt, LP_STATUS_LEN));
  bool ok = adv->start();

  char hex[3 * LP_STATUS_LEN + 1];
  lpHex(pkt, LP_STATUS_LEN, hex, sizeof(hex));
  if (ok) LOGD("Status advert updated: %s", hex);
  else LOGE("Status advert failed to start (%s)", hex);
}

static void startScan() {
  NimBLEScan *scan = NimBLEDevice::getScan();
  bool ok = scan->start(0, nullptr, false); // 0 = scan forever
  if (ok) LOGD("Bluetooth scan started (passive, %u ms window every %u ms)", SCAN_WINDOW_MS, SCAN_INTERVAL_MS);
  else LOGE("Bluetooth scan failed to start");
}

static void startBle() {
  NimBLEDevice::init(CAM_NAME);
  NimBLEDevice::setPower(ESP_PWR_LVL_P9);                         // max range
  NimBLEDevice::setPower(ESP_PWR_LVL_P9, ESP_BLE_PWR_TYPE_ADV);
  NimBLEDevice::setPower(ESP_PWR_LVL_P9, ESP_BLE_PWR_TYPE_SCAN);
  LOGI("Bluetooth up, address %s", NimBLEDevice::getAddress().toString().c_str());

  // Status broadcast: non-connectable advert with our name + status bytes.
  NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
  adv->setAdvertisementType(BLE_GAP_CONN_MODE_NON);
  adv->setName(CAM_NAME);
  adv->setScanResponse(false);
  adv->setMinInterval(STATUS_ADV_INTERVAL);
  adv->setMaxInterval(STATUS_ADV_INTERVAL + 80);
  updateStatusAdvert();
  statusDirty = false;

  // Listen for the Nano's command broadcasts. Passive scan, every advert
  // reported (duplicates on), nothing stored (max results 0).
  NimBLEScan *scan = NimBLEDevice::getScan();
  scan->setAdvertisedDeviceCallbacks(new CommandListener(), true);
  scan->setActiveScan(false);
  scan->setInterval(SCAN_INTERVAL_MS);
  scan->setWindow(SCAN_WINDOW_MS);
  scan->setDuplicateFilter(false);
  scan->setMaxResults(0);
  startScan();
  LOGI("Bluetooth: broadcasting as \"%s\", listening for the Nano (LIGHT_GROUP %d)", CAM_NAME, LIGHT_GROUP);
}

// ============================================================================
// Periodic checks and debug output
// ============================================================================

static void printStatsLine() {
  static uint32_t lastPrint = 0;
  uint32_t now = millis();
  if (now - lastPrint < STATS_EVERY_MS) return;
  float secs = (now - lastPrint) / 1000.0f;
  lastPrint = now;

  uint32_t cmds = cmdPacketsWindow.exchange(0);
  uint32_t adverts = advertsWindow.exchange(0);
  uint32_t frames = framesWindow.exchange(0);
  uint32_t otherGroup = otherGroupWindow.exchange(0);
  uint32_t badVersion = badVersionWindow.exchange(0);
  uint8_t percent, source;
  getLight(percent, source);

  LOGI("Stats: light %u%% (%s) | Nano cmds %lu in %.0f s, RSSI %d | BLE adverts %lu | "
       "Wi-Fi clients %d | stream %d viewer(s) %.1f fps | heap %lu KB",
       percent, lpSourceName(source), (unsigned long)cmds, secs, (int)lastCmdRssi,
       (unsigned long)adverts, WiFi.softAPgetStationNum(), (int)streamViewers, frames / secs,
       (unsigned long)(ESP.getFreeHeap() / 1024));

  if (cmds == 0) {
    LOGW("No commands from the Nano in the last %.0f s. Check: Nano powered and running the new firmware, "
         "same LIGHT_GROUP (%d) on both, within range.", secs, LIGHT_GROUP);
  }
  if (otherGroup)
    LOGW("Ignored %lu command(s) from a Nano in LIGHT_GROUP %u (ours is %d)", (unsigned long)otherGroup,
         (unsigned)otherGroupSeen, LIGHT_GROUP);
  if (badVersion)
    LOGW("Ignored %lu command(s) with a different protocol version: upload the same code to both boards",
         (unsigned long)badVersion);
  if (adverts == 0)
    LOGW("Bluetooth heard nothing at all in %.0f s: the scanner may be stuck", secs);
}

static void checkNanoLink() {
  static bool wasHearing = false;
  bool hearing = hearingNano();
  if (hearing != wasHearing) {
    if (!hearing) LOGW("Lost the Nano: no command for %lu ms (light stays at its last level)",
                       (unsigned long)LINK_TIMEOUT_MS);
    wasHearing = hearing;
    statusDirty = true;
  }
}

static void ensureScanning() {
  static uint32_t lastCheck = 0;
  if (millis() - lastCheck < 1000) return;
  lastCheck = millis();
  if (!NimBLEDevice::getScan()->isScanning()) {
    LOGW("Bluetooth scan had stopped, restarting it");
    startScan();
  }
}

static void maybeUpdateStatusAdvert() {
  static uint32_t lastUpdate = 0;
  if (statusDirty && millis() - lastUpdate >= STATUS_ADV_MIN_GAP_MS) {
    statusDirty = false;
    lastUpdate = millis();
    updateStatusAdvert();
  }
}

// ============================================================================
// Serial Monitor commands
// ============================================================================

static void printHelp() {
  Serial.println(
      "Camera commands (Serial Monitor):\n"
      "  status        full status report\n"
      "  level <0-100> set the light locally (for testing without the Nano)\n"
      "  debug <0-2>   0 = errors only, 1 = normal, 2 = verbose\n"
      "  help          this list");
}

static void handleCommand(String line) {
  line.trim();
  line.toLowerCase();
  if (!line.length()) return;
  if (line == "help") {
    printHelp();
  } else if (line == "status") {
    char text[900];
    buildStatusText(text, sizeof(text));
    Serial.print(text);
  } else if (line.startsWith("level ")) {
    setLight((uint8_t)constrain(line.substring(6).toInt(), 0, 100), LP_SRC_SERIAL);
  } else if (line.startsWith("debug ")) {
    debugLevel = constrain(line.substring(6).toInt(), 0, 2);
    Serial.printf("Debug level is now %d\n", (int)debugLevel);
  } else {
    Serial.printf("Unknown command \"%s\"\n", line.c_str());
    printHelp();
  }
}

static void readSerial() {
  static String buf;
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == '\n' || ch == '\r') {
      handleCommand(buf);
      buf = "";
    } else if (buf.length() < 40) {
      buf += ch;
    }
  }
}

// ============================================================================
// Startup
// ============================================================================

static const char *resetReasonText(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_EXT: return "external reset";
    case ESP_RST_SW: return "software restart";
    case ESP_RST_PANIC: return "CRASH (panic) - the error is printed above the reboot";
    case ESP_RST_INT_WDT: return "interrupt watchdog (something blocked too long)";
    case ESP_RST_TASK_WDT: return "task watchdog (something blocked too long)";
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "wake from deep sleep";
    case ESP_RST_BROWNOUT: return "BROWNOUT - the 5V supply dipped; use a stronger power source";
    case ESP_RST_SDIO: return "SDIO";
    default: return "unknown";
  }
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  esp_reset_reason_t why = esp_reset_reason();
  LOGI("===== %s starting (built %s %s) =====", CAM_NAME, __DATE__, __TIME__);
  if (why == ESP_RST_PANIC || why == ESP_RST_BROWNOUT || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT)
    LOGW("Reset reason: %s", resetReasonText(why));
  else
    LOGI("Reset reason: %s", resetReasonText(why));
  LOGI("Chip %s rev %d, %lu MHz, flash %lu KB, debug level %d", ESP.getChipModel(), ESP.getChipRevision(),
       (unsigned long)ESP.getCpuFreqMHz(), (unsigned long)(ESP.getFlashChipSize() / 1024), (int)debugLevel);

  initFlash();

  if (!initCamera()) {
    LOGE("Restarting in 5 s...");
    delay(5000);
    ESP.restart();
  }

  WiFi.mode(WIFI_AP);
  // Don't call WiFi.setSleep(false): with Bluetooth on, the ESP32 needs Wi-Fi
  // modem sleep so the two can share the radio (it aborts otherwise).
  if (!WiFi.softAP(AP_SSID, AP_PASS)) {
    LOGE("Failed to start the Wi-Fi network. Restarting in 2 s...");
    delay(2000);
    ESP.restart();
  }
  LOGI("Wi-Fi network \"%s\" is up (password: %s)", AP_SSID, AP_PASS);

  startServers();
  LOGI("Join that network, then open http://%s", WiFi.softAPIP().toString().c_str());

  startBle();
  LOGI("Ready. Type \"help\" for debug commands.");
}

void loop() {
  readSerial();
  checkNanoLink();
  maybeUpdateStatusAdvert();
  ensureScanning();
  printStatsLine();
  delay(20);
}
