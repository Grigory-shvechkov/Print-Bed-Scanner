// cam_core.h: everything both ESP32-CAMs (A and B) have in common.
//
// Camera, flash LED, Wi-Fi, and the web server. Each sketch (espA.ino,
// espB.ino) sets its number and role, includes this file, and calls
// camCoreBegin() in setup() and camCoreLoop() in loop():
//
//   #define CAM_ID 1
//   #define CAM_ROLE "A"
//   #include "cam_core.h"
//
// Wi-Fi: the camera joins the shared network from wifi_config.h and answers
// as http://cam<CAM_ID>.local (cam1.local, cam2.local), so the web app on one
// computer reaches both cameras at once. With no wifi_config.h, or if that
// network can't be joined in 20 s, it makes its own network
// "ESP32-CAM-<CAM_ID>" (password camera123) at http://192.168.4.1 instead.
//
// Web server (port 80 unless noted):
//   /           page with live stream, light buttons and a status box
//   /capture    single JPEG snapshot, always freshly taken
//   /txpower?dbm=N  Wi-Fi transmit power until restart (default 11 dBm)
//   /flip?h=1&v=0  mirror the picture left-right / up-down (until restart)
//   /info       status as JSON (the web app's backend polls this)
//   /flash?level=0..100  (or ?on=1 / ?on=0)  set the flash LED
//   /status     plain-text status
//   :81/stream  MJPEG live stream (own server, so it never blocks the others),
//               320x240 at up to 5 fps to spare the Wi-Fi; snapshots stay 640x480
//
// The lights are set only from the web app (or the page / Serial Monitor)
// now. The old Bluetooth light link to the Nano is gone: it shared the radio
// with Wi-Fi and the stream (2026-12-17).
//
// Serial Monitor (115200 baud): type "help".
//
// Hooks: a sketch can add its own web pages, extra /info fields, extra
// status text and extra Serial Monitor commands by filling in CamHooks
// (espA.ino uses this for the carriage bridge).

#pragma once

#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <atomic>
#include <stdarg.h>
#include "esp_camera.h"
#include "esp_http_server.h"
#if __has_include("wifi_config.h")
#include "wifi_config.h" // WIFI_SSID / WIFI_PASS (copy wifi_config.example.h)
#endif

// ============================================================================
// Settings
// ============================================================================

#ifndef CAM_ID
#error "Define CAM_ID (1 or 2) before including cam_core.h"
#endif
#ifndef CAM_ROLE
#error "Define CAM_ROLE (\"A\" or \"B\") before including cam_core.h"
#endif
#define CC_STR_(x) #x
#define CC_STR(x) CC_STR_(x)
#define CAM_NAME "CAM-" CC_STR(CAM_ID)

// Name on the shared network: http://cam1.local, http://cam2.local
static const char *HOSTNAME = "cam" CC_STR(CAM_ID);
static const uint32_t WIFI_JOIN_TIMEOUT_MS = 20000; // then fall back to our own network

// Fallback network this camera creates. Password: at least 8 characters.
static const char *AP_SSID = "ESP32-CAM-" CC_STR(CAM_ID);
static const char *AP_PASS = "camera123";

// 0 = errors only, 1 = normal, 2 = verbose. Change at runtime with "debug N".
#ifndef DEBUG_LEVEL
#define DEBUG_LEVEL 1
#endif

static const uint32_t STATS_EVERY_MS = 10000; // periodic one-line summary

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

// Flash LED PWM. Channel 2, because the camera uses LEDC channel 0 / timer 0
// for its clock.
#define FLASH_LEDC_CHANNEL 2
#define FLASH_PWM_FREQ 5000
#define FLASH_PWM_BITS 8

// ============================================================================
// Hooks a sketch can fill in (all optional)
// ============================================================================

struct CamHooks {
  // Register more URI handlers on the port-80 server.
  void (*registerHandlers)(httpd_handle_t server) = nullptr;
  // Append extra JSON fields to /info. Write them starting with a comma,
  // e.g. ,"carriageLink":true
  void (*infoJson)(char *out, size_t size) = nullptr;
  // Append extra lines to the status text (/status and "status").
  void (*statusText)(char *out, size_t size) = nullptr;
  // Handle an extra Serial Monitor command. Return true if it was handled.
  bool (*serialCommand)(const String &line) = nullptr;
  // Extra help lines for the Serial Monitor.
  const char *serialHelp = nullptr;
  // /info "hearingNano": true when this camera's link to the Nano is alive.
  bool (*nanoLinkAlive)() = nullptr;
  // Extra HTML put on the / page (e.g. a link to another page).
  const char *indexExtraHtml = nullptr;
  // Called every loop() pass.
  void (*loop)() = nullptr;
  // Register more URI handlers on the port-81 (stream) server.
  void (*registerStreamHandlers)(httpd_handle_t server) = nullptr;
};

static CamHooks camHooks;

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
// Flash LED
// ============================================================================

enum LightSource : uint8_t { LIGHT_BOOT = 0, LIGHT_WEB = 1, LIGHT_SERIAL = 2 };

static const char *lightSourceName(uint8_t s) {
  switch (s) {
    case LIGHT_BOOT: return "boot";
    case LIGHT_WEB: return "web";
    case LIGHT_SERIAL: return "serial";
    default: return "?";
  }
}

static portMUX_TYPE lightMux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t lightPercent = 0;          // guarded by lightMux
static uint8_t lightSource = LIGHT_BOOT;  // guarded by lightMux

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
  lightPercent = percent;
  lightSource = source;
  portEXIT_CRITICAL(&lightMux);

  uint8_t duty = percentToDuty(percent);
  ledcWrite(FLASH_LED_PIN, duty); // core 3.x / 4.x: write by pin
  if (oldPercent != percent)
    LOGI("Light %u%% -> %u%% (PWM %u/255), set by %s", oldPercent, percent, duty, lightSourceName(source));
}

static bool initFlash() {
  bool ok = ledcAttachChannel(FLASH_LED_PIN, FLASH_PWM_FREQ, FLASH_PWM_BITS, FLASH_LEDC_CHANNEL);
  if (!ok) LOGE("Flash LED PWM setup failed (GPIO %d, LEDC channel %d)", FLASH_LED_PIN, FLASH_LEDC_CHANNEL);
  // Light level right after power-up. A sketch can #define BOOT_LIGHT_PERCENT
  // before including this file (Cam A uses it as an "I'm powered" light).
#ifndef BOOT_LIGHT_PERCENT
#define BOOT_LIGHT_PERCENT 0
#endif
  setLight(BOOT_LIGHT_PERCENT, LIGHT_BOOT);
  return ok;
}

// ============================================================================
// Shared state and small helpers
// ============================================================================

static std::atomic<uint32_t> framesWindow{0};
static std::atomic<int> streamViewers{0};
static std::atomic<uint32_t> captureFailures{0};
static int fbCount = 1;            // camera frame buffers (set in initCamera)

// ---- Live stream limits (2026-12-17) ----------------------------------------
// Two cameras streaming full-size pictures flat out swamped the Wi-Fi (pings
// went from ~70 ms to 1-2 s with packets lost). The stream is only for aiming
// the arm, so it runs small and slow; snapshots (what scans save) stay full size.
#ifndef STREAM_MAX_FPS
#define STREAM_MAX_FPS 10                 // frames per second, at most (a viewer can ask ?fps=1..25)
#endif
#ifndef STREAM_FRAMESIZE
#define STREAM_FRAMESIZE FRAMESIZE_QVGA   // 320x240 while someone watches
#endif
// ---- Wi-Fi transmit power (2026-12-17) ---------------------------------------
// On the head the two cameras sit an inch apart; at full power (19.5 dBm) each
// one deafens the other and photos crawl. 11 dBm is plenty for a router in the
// same room. Units: quarter-dBm, as the ESP32 Wi-Fi driver wants (44 = 11 dBm).
// Change it live without reflashing: http://camN.local/txpower?dbm=13
//   allowed: 8.5 11 13 15 17 18.5 19.5   (higher = stronger, more crowding)
#ifndef WIFI_TX_QDBM
#define WIFI_TX_QDBM 44
#endif
static void applyTxPower(int qdbm) {
  WiFi.setTxPower((wifi_power_t)constrain(qdbm, 34, 78));
}

static int flipH = 0, flipV = 0; // sensor mirror / flip (set with /flip)
static framesize_t snapSize = FRAMESIZE_VGA;   // snapshot size (set in initCamera)
static framesize_t curSize = FRAMESIZE_VGA;    // size the sensor is set to now
static SemaphoreHandle_t camLock = NULL;       // one user of the sensor at a time
static uint8_t *streamCopy = NULL;             // stream frame copy (PSRAM)
static size_t streamCopyCap = 0;

// Throws away the frames already waiting in the buffers (taken earlier, or at
// the old size). Call with camLock held.
static void flushFrames() {
  for (int i = 0; i < fbCount + 1; i++) {
    camera_fb_t *old = esp_camera_fb_get();
    if (old) esp_camera_fb_return(old);
  }
}

// Live-view frames are compressed harder than snapshots (0-63, higher =
// smaller file): quality 30 is about a third of the bytes of 12, so the live
// view keeps moving on a slow, busy Wi-Fi (2026-12-17). Snapshots stay sharp.
#ifndef CAM_XCLK_HZ
#define CAM_XCLK_HZ 10000000
#endif
#ifndef STREAM_JPEG_QUALITY
#define STREAM_JPEG_QUALITY 30
#endif
static int snapQuality = 12; // set in initCamera

// Sets the picture size (and its JPEG quality); call with camLock held.
static void useSize(framesize_t size) {
  if (size == curSize) return;
  sensor_t *s = esp_camera_sensor_get();
  if (s && s->set_framesize(s, size) == 0) {
    s->set_quality(s, size == snapSize ? snapQuality : STREAM_JPEG_QUALITY);
    curSize = size;
    flushFrames();
  }
}
static bool wifiStation = false;   // true = joined the shared network, false = own network

static String ipText() {
  return (wifiStation ? WiFi.localIP() : WiFi.softAPIP()).toString();
}

static bool nanoLinkAlive() {
  return camHooks.nanoLinkAlive ? camHooks.nanoLinkAlive() : false;
}

// One line describing the Wi-Fi connection.
static void wifiText(char *out, size_t size) {
#ifdef CAM_WIFI_OFF
  snprintf(out, size, "off (pictures go to Cam A over the wire)");
  return;
#endif
  if (!wifiStation)
    snprintf(out, size, "own network \"%s\", %d client(s), IP %s", AP_SSID, WiFi.softAPgetStationNum(),
             ipText().c_str());
  else if (WiFi.status() == WL_CONNECTED)
    snprintf(out, size, "joined \"%s\" as %s.local, IP %s, signal %d dBm", WiFi.SSID().c_str(), HOSTNAME,
             ipText().c_str(), WiFi.RSSI());
  else
    snprintf(out, size, "NOT connected to the shared network (reconnecting)");
}

// Status text (Serial "status" command and the /status page).
static void buildStatusText(char *out, size_t size) {
  uint8_t percent, source;
  getLight(percent, source);
  char wifiLine[120];
  wifiText(wifiLine, sizeof(wifiLine));
  int n = snprintf(out, size,
                   "%s, role %s  (uptime %lu s)\n"
                   "light      : %u%% (PWM %u/255), set by %s\n"
                   "Wi-Fi      : %s\n"
                   "stream     : %d viewer(s), %lu capture failure(s)\n"
                   "memory     : heap %lu KB free (lowest %lu KB), PSRAM %lu KB free\n",
                   CAM_NAME, CAM_ROLE, (unsigned long)(millis() / 1000),
                   percent, percentToDuty(percent), lightSourceName(source),
                   wifiLine, (int)streamViewers, (unsigned long)captureFailures,
                   (unsigned long)(ESP.getFreeHeap() / 1024), (unsigned long)(ESP.getMinFreeHeap() / 1024),
                   (unsigned long)(ESP.getFreePsram() / 1024));
  if (camHooks.statusText && n > 0 && (size_t)n < size) camHooks.statusText(out + n, size - n);
}

// ============================================================================
// Web server
// ============================================================================

static httpd_handle_t server = NULL;       // port 80: page, capture, flash, status, info (+ sketch pages)
static httpd_handle_t streamServer = NULL; // port 81: stream

static const char INDEX_HTML_HEAD[] = R"rawliteral(
<!DOCTYPE html><html><head><meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32-CAM</title>
<style>body{font-family:sans-serif;text-align:center;background:#111;color:#eee}
a{color:#c084fc}
img{max-width:100%;border:2px solid #444;margin-top:10px}
button{font-size:1rem;padding:8px 16px;margin:4px}
pre{display:inline-block;text-align:left;background:#222;padding:8px;font-size:.8rem}</style></head>
<body><h2>)rawliteral";

static const char INDEX_HTML_BODY[] = R"rawliteral(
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
  httpd_resp_set_type(req, "text/html");
  httpd_resp_sendstr_chunk(req, INDEX_HTML_HEAD);
  httpd_resp_sendstr_chunk(req, CAM_NAME " (Cam " CAM_ROLE ")</h2>");
  if (camHooks.indexExtraHtml) {
    httpd_resp_sendstr_chunk(req, "<p>");
    httpd_resp_sendstr_chunk(req, camHooks.indexExtraHtml);
    httpd_resp_sendstr_chunk(req, "</p>");
  }
  httpd_resp_sendstr_chunk(req, INDEX_HTML_BODY);
  return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t statusHandler(httpd_req_t *req) {
  char text[1400];
  buildStatusText(text, sizeof(text));
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, text);
}

static esp_err_t infoHandler(httpd_req_t *req) {
  uint8_t percent, source;
  getLight(percent, source);
  char json[700];
  int n = snprintf(json, sizeof(json),
                   "{\"cam\":%d,\"name\":\"%s\",\"role\":\"%s\",\"host\":\"%s.local\",\"ip\":\"%s\","
                   "\"sharedWifi\":%s,\"rssi\":%d,\"light\":%u,\"lightSetBy\":\"%s\",\"hearingNano\":%s,"
                   "\"streamViewers\":%d,\"captureFailures\":%lu,\"uptimeS\":%lu,\"freeHeapKb\":%lu,"
                   "\"txDbm\":%.1f,\"flipH\":%d,\"flipV\":%d",
                   CAM_ID, CAM_NAME, CAM_ROLE, HOSTNAME, ipText().c_str(), wifiStation ? "true" : "false",
                   wifiStation ? WiFi.RSSI() : 0, percent, lightSourceName(source),
                   nanoLinkAlive() ? "true" : "false", (int)streamViewers, (unsigned long)captureFailures,
                   (unsigned long)(millis() / 1000), (unsigned long)(ESP.getFreeHeap() / 1024),
                   WiFi.getTxPower() / 4.0, flipH, flipV);
  if (camHooks.infoJson && n > 0 && (size_t)n < sizeof(json) - 2) {
    camHooks.infoJson(json + n, sizeof(json) - 2 - n);
    n = strlen(json);
  }
  if (n > 0 && (size_t)n < sizeof(json) - 1) { json[n] = '}'; json[n + 1] = '\0'; }
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, json);
}

static esp_err_t captureHandler(httpd_req_t *req) {
  uint32_t t0 = millis();
  xSemaphoreTake(camLock, portMAX_DELAY);
  // Full size for the snapshot (the live stream runs smaller). Also, with no
  // stream running, the buffers hold pictures from whenever they were last
  // emptied, maybe minutes ago before the carriage moved: throw those away so
  // the snapshot shows the scene right now.
  if (curSize != snapSize) useSize(snapSize);
  else flushFrames();
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) {
    if (streamViewers > 0) useSize(STREAM_FRAMESIZE);
    xSemaphoreGive(camLock);
    captureFailures++;
    LOGE("Snapshot: camera returned no frame");
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=capture.jpg");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t res = httpd_resp_send(req, (const char *)fb->buf, fb->len);
  LOGI("Snapshot: %u bytes, %ux%u, %lu ms", (unsigned)fb->len, fb->width, fb->height,
       (unsigned long)(millis() - t0));
  esp_camera_fb_return(fb);
  if (streamViewers > 0) useSize(STREAM_FRAMESIZE); // back to the small stream size
  xSemaphoreGive(camLock);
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
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

  int viewers = ++streamViewers;
  LOGI("Stream: viewer connected (%d watching)", viewers);
  uint32_t frames = 0, t0 = millis();

  // ?fps=N on the stream URL picks the frame-rate cap for this viewer (1-25).
  int fps = STREAM_MAX_FPS;
  {
    char query[32] = {0}, val[8] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "fps", val, sizeof(val)) == ESP_OK)
      fps = constrain(atoi(val), 1, 25);
  }
  LOGI("Stream: up to %d fps", fps);
  const uint32_t framePeriodMs = 1000 / fps;
  while (true) {
    uint32_t frameStart = millis();
    // Grab a frame and copy it out, so the sensor is free again (for a
    // snapshot) while the copy goes out over the slow Wi-Fi.
    xSemaphoreTake(camLock, portMAX_DELAY);
    uint32_t tLock = millis();
    useSize(STREAM_FRAMESIZE);
    uint32_t tSize = millis();
    camera_fb_t *fb = esp_camera_fb_get();
    uint32_t tGrab = millis();
    size_t len = 0;
    if (fb) {
      if (fb->len > streamCopyCap) {
        free(streamCopy);
        streamCopyCap = fb->len + 16 * 1024;
        streamCopy = (uint8_t *)ps_malloc(streamCopyCap);
        if (!streamCopy) streamCopy = (uint8_t *)malloc(streamCopyCap); // no PSRAM
        if (!streamCopy) streamCopyCap = 0;
      }
      if (streamCopy) {
        memcpy(streamCopy, fb->buf, fb->len);
        len = fb->len;
      }
      esp_camera_fb_return(fb);
    }
    xSemaphoreGive(camLock);
    if (!len) {
      captureFailures++;
      LOGE("Stream: camera returned no frame");
      res = ESP_FAIL;
      break;
    }
    size_t hlen = snprintf(partBuf, sizeof(partBuf), STREAM_PART, (unsigned)len);
    res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, partBuf, hlen);
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, (const char *)streamCopy, len);
    if (frames < 5)
      LOGI("Stream frame %lu: lock %lu ms, size %lu ms, grab %lu ms, send %lu ms, %u bytes",
           (unsigned long)frames, (unsigned long)(tLock - frameStart), (unsigned long)(tSize - tLock),
           (unsigned long)(tGrab - tSize), (unsigned long)(millis() - tGrab), (unsigned)len);
    if (res != ESP_OK) break; // viewer went away
    frames++;
    framesWindow++;
    // Frame-rate cap: leaves Wi-Fi airtime for the other camera and the printers.
    uint32_t spent = millis() - frameStart;
    if (spent < framePeriodMs) delay(framePeriodMs - spent);
  }

  viewers = --streamViewers;
  if (viewers == 0) { // nobody watching: back to full size for snapshots
    xSemaphoreTake(camLock, portMAX_DELAY);
    useSize(snapSize);
    xSemaphoreGive(camLock);
  }
  LOGI("Stream: viewer left after %lu s, %lu frames (%d still watching)",
       (unsigned long)((millis() - t0) / 1000), (unsigned long)frames, viewers);
  return res;
}

static esp_err_t flashHandler(httpd_req_t *req) {
  char query[32] = {0}, val[8] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    if (httpd_query_key_value(query, "level", val, sizeof(val)) == ESP_OK) {
      setLight((uint8_t)constrain(atoi(val), 0, 100), LIGHT_WEB);
    } else if (httpd_query_key_value(query, "on", val, sizeof(val)) == ESP_OK) {
      setLight(atoi(val) ? 100 : 0, LIGHT_WEB);
    }
  }
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return statusHandler(req);
}

// /flip?h=0|1&v=0|1 mirrors the picture left-right (h) and/or up-down (v) on
// the sensor itself, so both the live view and snapshots change. Until restart
// (the backend puts it back from camera_settings.json).
static esp_err_t flipHandler(httpd_req_t *req) {
  char query[32] = {0}, val[4] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    sensor_t *s = esp_camera_sensor_get();
    if (httpd_query_key_value(query, "h", val, sizeof(val)) == ESP_OK && s) {
      flipH = atoi(val) ? 1 : 0;
      s->set_hmirror(s, flipH);
    }
    if (httpd_query_key_value(query, "v", val, sizeof(val)) == ESP_OK && s) {
      flipV = atoi(val) ? 1 : 0;
      s->set_vflip(s, flipV);
    }
    LOGI("Picture flip: left-right %d, up-down %d", flipH, flipV);
  }
  char json[40];
  snprintf(json, sizeof(json), "{\"flipH\":%d,\"flipV\":%d}", flipH, flipV);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_sendstr(req, json);
}

// /txpower?dbm=13 sets the Wi-Fi transmit power until the next restart.
static esp_err_t txPowerHandler(httpd_req_t *req) {
  char query[32] = {0}, val[8] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
      httpd_query_key_value(query, "dbm", val, sizeof(val)) == ESP_OK) {
    applyTxPower((int)lroundf(atof(val) * 4));
    LOGI("Wi-Fi transmit power set to %.1f dBm", WiFi.getTxPower() / 4.0);
  }
  char json[48];
  snprintf(json, sizeof(json), "{\"txDbm\":%.1f}", WiFi.getTxPower() / 4.0);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_sendstr(req, json);
}

static void startServers() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.max_uri_handlers = 16;  // room for the sketch's own pages
  config.lru_purge_enable = true; // drop idle connections instead of refusing new ones

  httpd_uri_t indexUri = {"/", HTTP_GET, indexHandler, NULL};
  httpd_uri_t captureUri = {"/capture", HTTP_GET, captureHandler, NULL};
  httpd_uri_t flashUri = {"/flash", HTTP_GET, flashHandler, NULL};
  httpd_uri_t statusUri = {"/status", HTTP_GET, statusHandler, NULL};
  httpd_uri_t infoUri = {"/info", HTTP_GET, infoHandler, NULL};
  httpd_uri_t txPowerUri = {"/txpower", HTTP_GET, txPowerHandler, NULL};
  httpd_uri_t flipUri = {"/flip", HTTP_GET, flipHandler, NULL};
  esp_err_t err = httpd_start(&server, &config);
  if (err == ESP_OK) {
    httpd_register_uri_handler(server, &indexUri);
    httpd_register_uri_handler(server, &captureUri);
    httpd_register_uri_handler(server, &flashUri);
    httpd_register_uri_handler(server, &statusUri);
    httpd_register_uri_handler(server, &infoUri);
    httpd_register_uri_handler(server, &txPowerUri);
    httpd_register_uri_handler(server, &flipUri);
    if (camHooks.registerHandlers) camHooks.registerHandlers(server);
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
    if (camHooks.registerStreamHandlers) camHooks.registerStreamHandlers(streamServer);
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
  // 10 MHz camera clock: the OV3660 runs steadier below 20 MHz, and a slower
  // clock makes the board quieter for the Wi-Fi antenna next to it (Cam B
  // sits ~25 mm from Cam A's antenna). Plenty for 320x240 at 5-10 fps.
  config.xclk_freq_hz = CAM_XCLK_HZ;
  config.pixel_format = PIXFORMAT_JPEG;
  // GRAB_WHEN_EMPTY: the camera pauses when its frame buffers are full instead
  // of overflowing them ("cam_hal: FB-OVF" spam with GRAB_LATEST, tried again
  // and kept out 2026-12-17). Pausing also keeps an idle camera quieter.
  config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;

  if (psramFound()) {
    config.frame_size = FRAMESIZE_VGA; // 640x480; try SVGA/XGA/UXGA for bigger
    config.jpeg_quality = 12;          // 0-63, lower = better quality
    config.fb_count = 2;
    config.fb_location = CAMERA_FB_IN_PSRAM;
    fbCount = 2;
    LOGD("PSRAM found (%lu KB): VGA frames, 2 frame buffers in PSRAM",
         (unsigned long)(ESP.getPsramSize() / 1024));
  } else {
    LOGW("No PSRAM found: using small QVGA frames and 1 buffer");
    config.frame_size = FRAMESIZE_QVGA;
    config.jpeg_quality = 15;
    config.fb_count = 1;
    config.fb_location = CAMERA_FB_IN_DRAM;
  }

  esp_log_level_set("cam_hal", ESP_LOG_ERROR);
  snapSize = curSize = config.frame_size;
  snapQuality = config.jpeg_quality;
  if (!camLock) camLock = xSemaphoreCreateMutex();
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
// Housekeeping
// ============================================================================

static void printStatsLine() {
  static uint32_t lastPrint = 0;
  uint32_t now = millis();
  if (now - lastPrint < STATS_EVERY_MS) return;
  float secs = (now - lastPrint) / 1000.0f;
  lastPrint = now;
  char wifiLine[120];
  wifiText(wifiLine, sizeof(wifiLine));
  uint32_t frames = framesWindow.exchange(0);
  uint8_t percent, source;
  getLight(percent, source);
  LOGI("Stats: light %u%% | Wi-Fi: %s | stream %d viewer(s) %.1f fps | heap %lu KB%s", percent, wifiLine,
       (int)streamViewers, frames / secs, (unsigned long)(ESP.getFreeHeap() / 1024),
       camHooks.nanoLinkAlive ? (nanoLinkAlive() ? " | Nano link OK" : " | Nano link DOWN") : "");
}

static void checkWifi() {
  if (!wifiStation) return;
  static bool wasConnected = true;
  static uint32_t lostAt = 0, lastNudge = 0;
  bool connected = WiFi.status() == WL_CONNECTED;
  if (connected != wasConnected) {
    wasConnected = connected;
    if (connected) LOGI("Wi-Fi back: IP %s (http://%s.local)", ipText().c_str(), HOSTNAME);
    else {
      LOGW("Wi-Fi lost, reconnecting...");
      lostAt = lastNudge = millis();
    }
  }
  if (!connected && millis() - lastNudge > 15000) {
    lastNudge = millis();
    LOGW("Still no Wi-Fi after %lu s, retrying", (unsigned long)((millis() - lostAt) / 1000));
    WiFi.reconnect();
  }
}

// ============================================================================
// Serial Monitor commands
// ============================================================================

static void printHelp() {
  Serial.println(
      "Camera commands (Serial Monitor):\n"
      "  status        full status report\n"
      "  level <0-100> set the light (for testing)\n"
      "  debug <0-2>   0 = errors only, 1 = normal, 2 = verbose\n"
      "  help          this list");
  if (camHooks.serialHelp) Serial.println(camHooks.serialHelp);
}

static void handleCommand(String line) {
  line.trim();
  if (!line.length()) return;
  if (camHooks.serialCommand && camHooks.serialCommand(line)) return;
  String lower = line;
  lower.toLowerCase();
  if (lower == "help") {
    printHelp();
  } else if (lower == "status") {
    char text[1400];
    buildStatusText(text, sizeof(text));
    Serial.print(text);
  } else if (lower.startsWith("level ")) {
    setLight((uint8_t)constrain(lower.substring(6).toInt(), 0, 100), LIGHT_SERIAL);
  } else if (lower.startsWith("debug ")) {
    debugLevel = constrain(lower.substring(6).toInt(), 0, 2);
    Serial.printf("Debug level is now %d\n", (int)debugLevel);
  } else {
    Serial.printf("Unknown command \"%s\"\n", line.c_str());
    printHelp();
  }
}

static void readSerialMonitor() {
  static String buf;
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == '\n' || ch == '\r') {
      handleCommand(buf);
      buf = "";
    } else if (buf.length() < 80) {
      buf += ch;
    }
  }
}

// ============================================================================
// Wi-Fi
// ============================================================================

static bool joinSharedWifi() {
#ifdef WIFI_SSID
  WiFi.setHostname(HOSTNAME);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false); // smoother stream and faster replies
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  applyTxPower(WIFI_TX_QDBM);
  LOGI("Joining Wi-Fi \"%s\"...", WIFI_SSID);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < WIFI_JOIN_TIMEOUT_MS) delay(250);
  if (WiFi.status() != WL_CONNECTED) {
    LOGE("Couldn't join \"%s\" in %lu s (status %d). Check the name and password in firmware/wifi_config.h, "
         "and that the network is 2.4 GHz.", WIFI_SSID, (unsigned long)(WIFI_JOIN_TIMEOUT_MS / 1000),
         (int)WiFi.status());
    WiFi.disconnect(true);
    return false;
  }
  wifiStation = true;
  applyTxPower(WIFI_TX_QDBM); // again: some driver versions reset it on connect
  LOGI("Wi-Fi transmit power %.1f dBm", WiFi.getTxPower() / 4.0);
  LOGI("Joined \"%s\": IP %s, signal %d dBm", WIFI_SSID, ipText().c_str(), WiFi.RSSI());
  if (MDNS.begin(HOSTNAME)) {
    MDNS.addService("http", "tcp", 80);
    LOGI("Reachable as http://%s.local (or http://%s)", HOSTNAME, ipText().c_str());
  } else {
    LOGW("mDNS failed to start: use http://%s instead of %s.local", ipText().c_str(), HOSTNAME);
  }
  return true;
#else
  LOGW("No firmware/wifi_config.h, so not joining a shared network (copy wifi_config.example.h to set one)");
  return false;
#endif
}

static void startOwnNetwork() {
  WiFi.mode(WIFI_AP);
  if (!WiFi.softAP(AP_SSID, AP_PASS)) {
    LOGE("Failed to start the Wi-Fi network. Restarting in 2 s...");
    delay(2000);
    ESP.restart();
  }
  applyTxPower(WIFI_TX_QDBM);
  LOGI("Created Wi-Fi network \"%s\" (password: %s). Join it, then open http://%s", AP_SSID, AP_PASS,
       ipText().c_str());
}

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

// ============================================================================
// Entry points for the sketch
// ============================================================================

// Call once from setup(), after filling in any hooks.
static void camCoreBegin(const CamHooks &hooks) {
  camHooks = hooks;
  Serial.begin(115200);
  delay(200);
  Serial.println();
  esp_reset_reason_t why = esp_reset_reason();
  LOGI("===== %s (Cam %s) starting (built %s %s) =====", CAM_NAME, CAM_ROLE, __DATE__, __TIME__);
  if (why == ESP_RST_PANIC || why == ESP_RST_BROWNOUT || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT)
    LOGW("Reset reason: %s", resetReasonText(why));
  else
    LOGI("Reset reason: %s", resetReasonText(why));

  initFlash();

  if (!initCamera()) {
    LOGE("Restarting in 5 s...");
    delay(5000);
    ESP.restart();
  }

#ifdef CAM_WIFI_OFF
  // This camera has no Wi-Fi at all: its radio stays off (no crowding of the
  // other camera's radio, and less current from the shared 5 V). Its pictures
  // go to Cam A over the wire (camlink.h).
  WiFi.mode(WIFI_OFF);
  LOGI("Wi-Fi off: pictures go to Cam A over the wire");
#else
  if (!joinSharedWifi()) startOwnNetwork();
  startServers();
#endif
  LOGI("Ready. Type \"help\" for Serial Monitor commands.");
}

// Call from loop().
static void camCoreLoop() {
  readSerialMonitor();
  checkWifi();
  printStatsLine();
  if (camHooks.loop) camHooks.loop();
}
