// camlink.h: the wire link between the two cameras (2026-12-17).
//
// Only Cam A uses Wi-Fi. Cam B keeps its radio off and sends its pictures
// to Cam A over a serial wire; Cam A serves them to the web app as if they
// came from Cam B. One radio on the head instead of two side by side.
//
// Wiring (short wires on the head, crossed like any serial link):
//   Cam A IO14 (TX) -> Cam B IO15 (RX)
//   Cam B IO14 (TX) -> Cam A IO15 (RX)
//   GND to GND (already shared through the 5 V buck)
//
// Protocol: Cam A sends one-line commands, Cam B answers.
//   S          snapshot (full size)   -> "J <bytes> <crc32>\n" + JPEG bytes
//   F          live-view frame (small) -> same as S
//   L <0-100>  white LED %             -> "OK\n"
//   M <h> <v>  mirror / flip (0 or 1)  -> "OK\n"
//   I          status                  -> "I {json fields}\n"
//   An error answer is "E <text>\n".
// The CRC catches a picture garbled by noise; Cam A then asks again.
//
// Include after cam_core.h. Cam B: #define CAMLINK_FOLLOWER. Cam A: #define CAMLINK_LEADER.

#pragma once

#ifndef CAMLINK_BAUD
#define CAMLINK_BAUD 2000000 // 2 Mbit/s: a 30 KB snapshot takes ~0.15 s. Use 921600 if pictures keep failing.
#endif
static const int CAMLINK_RX_PIN = 15;
static const int CAMLINK_TX_PIN = 14;

static uint32_t camLinkCrc32(const uint8_t *p, size_t n) {
  uint32_t c = 0xFFFFFFFF;
  while (n--) {
    c ^= *p++;
    for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320 & (0u - (c & 1)));
  }
  return ~c;
}

static void camLinkStartUart() {
  Serial2.setRxBufferSize(16384); // must come before begin()
  Serial2.begin(CAMLINK_BAUD, SERIAL_8N1, CAMLINK_RX_PIN, CAMLINK_TX_PIN);
  LOGI("Camera link on IO%d (RX) / IO%d (TX), %lu baud", CAMLINK_RX_PIN, CAMLINK_TX_PIN,
       (unsigned long)CAMLINK_BAUD);
}

// ============================================================================
// Cam B side
// ============================================================================
#ifdef CAMLINK_FOLLOWER

static char followerLine[64];
static size_t followerLen = 0;
static uint32_t lastStreamFrameMs = 0;
static uint32_t followerSent = 0;

// Quiet mode (2026-12-17): Cam A's Wi-Fi slowed to ~1 fps whenever Cam B was
// powered next to it, even with Cam B's radio off. So when nobody has asked
// Cam B for a picture for a few seconds, it switches its camera chip fully
// off (no camera clock, no picture data moving), and wakes it on the next
// request (~0.5 s). Its CPU also runs at 80 MHz instead of 240.
#ifndef CAMB_SLEEP_AFTER_MS
#define CAMB_SLEEP_AFTER_MS 5000
#endif
static bool camAwake = true;
static bool justWoke = false;
static uint32_t lastUseMs = 0;

static void followerSleep() {
  esp_camera_deinit();
  pinMode(PWDN_GPIO_NUM, OUTPUT);
  digitalWrite(PWDN_GPIO_NUM, HIGH); // sensor power-down
  camAwake = false;
  LOGI("Camera asleep (quiet for Cam A's Wi-Fi)");
}

static bool followerWake() {
  if (camAwake) return true;
  uint32_t t0 = millis();
  if (!initCamera()) return false;
  sensor_t *s = esp_camera_sensor_get();
  if (s) {
    s->set_hmirror(s, flipH);
    s->set_vflip(s, flipV);
  }
  camAwake = true;
  justWoke = true;
  LOGI("Camera awake in %lu ms", (unsigned long)(millis() - t0));
  return true;
}

static void followerSendFrame(bool stream) {
  uint32_t t0 = millis();
  lastUseMs = millis();
  if (!followerWake()) {
    captureFailures++;
    Serial2.print("E camera did not wake\n");
    return;
  }
  xSemaphoreTake(camLock, portMAX_DELAY);
  if (justWoke && !stream) {
    // Let exposure settle after waking, or the snapshot comes out dark.
    for (int i = 0; i < 4; i++) {
      camera_fb_t *f = esp_camera_fb_get();
      if (f) esp_camera_fb_return(f);
    }
  }
  justWoke = false;
  if (stream) useSize(STREAM_FRAMESIZE);
  else if (curSize != snapSize) useSize(snapSize);
  else flushFrames(); // the waiting frame may be old: take a fresh one
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) {
    xSemaphoreGive(camLock);
    captureFailures++;
    Serial2.print("E no frame\n");
    LOGE("Link: camera returned no frame");
    return;
  }
  char hdr[48];
  snprintf(hdr, sizeof(hdr), "J %u %lu\n", (unsigned)fb->len, (unsigned long)camLinkCrc32(fb->buf, fb->len));
  Serial2.write((const uint8_t *)hdr, strlen(hdr));
  Serial2.write(fb->buf, fb->len);
  Serial2.flush();
  size_t len = fb->len;
  esp_camera_fb_return(fb);
  xSemaphoreGive(camLock);
  followerSent++;
  if (stream) {
    lastStreamFrameMs = millis();
    framesWindow++;
  } else {
    LOGI("Link: snapshot %u bytes sent in %lu ms", (unsigned)len, (unsigned long)(millis() - t0));
  }
}

static void followerHandle(char *line) {
  switch (line[0]) {
    case 'S': followerSendFrame(false); break;
    case 'F': followerSendFrame(true); break;
    case 'L':
      setLight((uint8_t)constrain(atoi(line + 1), 0, 100), LIGHT_WEB);
      Serial2.print("OK\n");
      break;
    case 'M': {
      int h = 0, v = 0;
      sscanf(line + 1, "%d %d", &h, &v);
      flipH = h ? 1 : 0;
      flipV = v ? 1 : 0;
      sensor_t *s = camAwake ? esp_camera_sensor_get() : NULL; // asleep: applied on wake
      if (s) {
        s->set_hmirror(s, flipH);
        s->set_vflip(s, flipV);
      }
      LOGI("Picture flip: left-right %d, up-down %d", flipH, flipV);
      Serial2.print("OK\n");
      break;
    }
    case 'I': {
      uint8_t percent, source;
      getLight(percent, source);
      char json[200];
      snprintf(json, sizeof(json),
               "I \"light\":%u,\"lightSetBy\":\"%s\",\"flipH\":%d,\"flipV\":%d,\"captureFailures\":%lu,"
               "\"uptimeS\":%lu,\"freeHeapKb\":%lu,\"linkFramesSent\":%lu,\"camAwake\":%s\n",
               percent, lightSourceName(source), flipH, flipV, (unsigned long)captureFailures,
               (unsigned long)(millis() / 1000), (unsigned long)(ESP.getFreeHeap() / 1024),
               (unsigned long)followerSent, camAwake ? "true" : "false");
      Serial2.print(json);
      break;
    }
    default:
      Serial2.print("E unknown\n");
  }
}

static void camLinkFollowerLoop() {
  while (Serial2.available()) {
    char c = (char)Serial2.read();
    if (c == '\r') continue;
    if (c == '\n') {
      followerLine[followerLen] = '\0';
      if (followerLen) followerHandle(followerLine);
      followerLen = 0;
    } else if (followerLen < sizeof(followerLine) - 1) {
      followerLine[followerLen++] = c;
    } else {
      followerLen = 0; // junk with no newline: drop it
    }
  }
  // Nobody asked for a picture for a while: camera fully off until next time.
  if (camAwake && millis() - lastUseMs > CAMB_SLEEP_AFTER_MS) {
    followerSleep();
    return;
  }
  // Nobody asked for live-view frames for 3 s: back to full size for snapshots.
  if (camAwake && curSize != snapSize && millis() - lastStreamFrameMs > 3000) {
    xSemaphoreTake(camLock, portMAX_DELAY);
    useSize(snapSize);
    xSemaphoreGive(camLock);
  }
}

#endif // CAMLINK_FOLLOWER

// ============================================================================
// Cam A side: /b/info, /b/capture, /b/flash, /b/flip and :81/b/stream
// ============================================================================
#ifdef CAMLINK_LEADER

static SemaphoreHandle_t linkLock = NULL;
static std::atomic<uint32_t> linkOk{0}, linkFail{0};
static std::atomic<int> bViewers{0};
static volatile uint32_t lastLinkOkMs = 0;
static char linkLastError[48] = "not tried yet";

static bool camBLinkAlive() { return lastLinkOkMs != 0 && millis() - lastLinkOkMs < 15000; }

static void linkDrain() {
  while (Serial2.available()) Serial2.read();
}

static bool linkReadLine(char *out, size_t size, uint32_t timeoutMs) {
  size_t n = 0;
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    while (Serial2.available()) {
      char c = (char)Serial2.read();
      if (c == '\n') { out[n] = '\0'; return true; }
      if (c != '\r' && n < size - 1) out[n++] = c;
    }
    delay(1);
  }
  out[n] = '\0';
  return false;
}

static void linkError(const char *what) {
  linkFail++;
  strncpy(linkLastError, what, sizeof(linkLastError) - 1);
  linkLastError[sizeof(linkLastError) - 1] = '\0';
}

// One command with a one-line answer. Returns false on no / wrong answer.
static bool linkCommand(const char *cmd, char *reply, size_t size, uint32_t timeoutMs = 1000) {
  xSemaphoreTake(linkLock, portMAX_DELAY);
  linkDrain();
  Serial2.print(cmd);
  Serial2.print('\n');
  bool ok = linkReadLine(reply, size, timeoutMs);
  xSemaphoreGive(linkLock);
  if (!ok || reply[0] == 'E') {
    linkError(ok ? reply : "Cam B did not answer");
    return false;
  }
  linkOk++;
  lastLinkOkMs = millis();
  return true;
}

// Asks Cam B for a picture ('S' snapshot or 'F' live-view frame). Returns a
// buffer the caller must free(), or NULL. Tries twice.
static uint8_t *linkGetJpeg(char cmd, size_t &len) {
  for (int attempt = 0; attempt < 2; attempt++) {
    xSemaphoreTake(linkLock, portMAX_DELAY);
    linkDrain();
    Serial2.print(cmd);
    Serial2.print('\n');
    char hdr[64];
    unsigned n = 0;
    unsigned long crc = 0;
    if (!linkReadLine(hdr, sizeof(hdr), 2500)) {
      xSemaphoreGive(linkLock);
      linkError("Cam B did not answer");
      continue;
    }
    if (sscanf(hdr, "J %u %lu", &n, &crc) != 2 || n == 0 || n > 500000) {
      xSemaphoreGive(linkLock);
      linkError(hdr[0] == 'E' ? hdr : "bad picture header");
      continue;
    }
    uint8_t *buf = (uint8_t *)ps_malloc(n);
    if (!buf) buf = (uint8_t *)malloc(n);
    if (!buf) {
      xSemaphoreGive(linkLock);
      linkError("out of memory");
      return NULL;
    }
    Serial2.setTimeout(1000 + n / 50);
    size_t got = Serial2.readBytes(buf, n);
    xSemaphoreGive(linkLock);
    if (got != n) {
      free(buf);
      linkError("picture cut short");
      continue;
    }
    if (camLinkCrc32(buf, n) != (uint32_t)crc) {
      free(buf);
      linkError("picture garbled (CRC)");
      LOGW("Link: picture from Cam B garbled, asking again");
      continue;
    }
    linkOk++;
    lastLinkOkMs = millis();
    len = n;
    return buf;
  }
  return NULL;
}

static esp_err_t bSendJson(httpd_req_t *req, const char *json, const char *status = "200 OK") {
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, json);
}

static esp_err_t bLinkDown(httpd_req_t *req) {
  char json[120];
  snprintf(json, sizeof(json), "{\"error\":\"Cam B not answering on the wire: %s\"}", linkLastError);
  return bSendJson(req, json, "502 Bad Gateway");
}

// Looks like Cam B's own /info, so the backend treats it as a camera.
static esp_err_t bInfoHandler(httpd_req_t *req) {
  char reply[220];
  if (!linkCommand("I", reply, sizeof(reply)) || reply[0] != 'I') return bLinkDown(req);
  char json[600];
  snprintf(json, sizeof(json),
           "{\"cam\":2,\"name\":\"CAM-2\",\"role\":\"B\",\"via\":\"%s\",\"host\":\"%s.local\",\"ip\":\"%s\","
           "\"sharedWifi\":true,\"rssi\":%d,\"hearingNano\":false,\"streamViewers\":%d,\"txDbm\":null,"
           "\"linkOk\":%lu,\"linkFail\":%lu,%s}",
           CAM_NAME, HOSTNAME, ipText().c_str(), wifiStation ? WiFi.RSSI() : 0, (int)bViewers,
           (unsigned long)linkOk, (unsigned long)linkFail, reply + 2);
  return bSendJson(req, json);
}

static esp_err_t bCaptureHandler(httpd_req_t *req) {
  uint32_t t0 = millis();
  size_t len = 0;
  uint8_t *buf = linkGetJpeg('S', len);
  if (!buf) {
    LOGE("Cam B snapshot failed: %s", linkLastError);
    return bLinkDown(req);
  }
  uint32_t tLink = millis();
  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=capture.jpg");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t res = httpd_resp_send(req, (const char *)buf, len);
  free(buf);
  LOGI("Cam B snapshot: %u bytes, wire %lu ms, Wi-Fi %lu ms", (unsigned)len, (unsigned long)(tLink - t0),
       (unsigned long)(millis() - tLink));
  return res;
}

static esp_err_t bFlashHandler(httpd_req_t *req) {
  char query[32] = {0}, val[8] = {0}, cmd[16], reply[32];
  int level = 0;
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    if (httpd_query_key_value(query, "level", val, sizeof(val)) == ESP_OK) level = constrain(atoi(val), 0, 100);
    else if (httpd_query_key_value(query, "on", val, sizeof(val)) == ESP_OK) level = atoi(val) ? 100 : 0;
  }
  snprintf(cmd, sizeof(cmd), "L %d", level);
  if (!linkCommand(cmd, reply, sizeof(reply))) return bLinkDown(req);
  char json[32];
  snprintf(json, sizeof(json), "{\"light\":%d}", level);
  return bSendJson(req, json);
}

static esp_err_t bFlipHandler(httpd_req_t *req) {
  char query[32] = {0}, val[4] = {0}, cmd[16], reply[32];
  int h = 0, v = 0;
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    if (httpd_query_key_value(query, "h", val, sizeof(val)) == ESP_OK) h = atoi(val) ? 1 : 0;
    if (httpd_query_key_value(query, "v", val, sizeof(val)) == ESP_OK) v = atoi(val) ? 1 : 0;
  }
  snprintf(cmd, sizeof(cmd), "M %d %d", h, v);
  if (!linkCommand(cmd, reply, sizeof(reply))) return bLinkDown(req);
  char json[40];
  snprintf(json, sizeof(json), "{\"flipH\":%d,\"flipV\":%d}", h, v);
  return bSendJson(req, json);
}

static esp_err_t bStreamHandler(httpd_req_t *req) {
  char partBuf[64];
  esp_err_t res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
  if (res != ESP_OK) return res;
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  int fps = STREAM_MAX_FPS;
  {
    char query[32] = {0}, val[8] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "fps", val, sizeof(val)) == ESP_OK)
      fps = constrain(atoi(val), 1, 25);
  }
  const uint32_t framePeriodMs = 1000 / fps;
  int viewers = ++bViewers;
  LOGI("Cam B stream: viewer connected (%d watching), up to %d fps", viewers, fps);
  uint32_t frames = 0, t0 = millis();
  int misses = 0;
  while (true) {
    uint32_t frameStart = millis();
    size_t len = 0;
    uint8_t *buf = linkGetJpeg('F', len);
    if (!buf) {
      if (++misses >= 3) { res = ESP_FAIL; break; }
      delay(200);
      continue;
    }
    misses = 0;
    size_t hlen = snprintf(partBuf, sizeof(partBuf), STREAM_PART, (unsigned)len);
    res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, partBuf, hlen);
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, (const char *)buf, len);
    free(buf);
    if (res != ESP_OK) break; // viewer went away
    frames++;
    uint32_t spent = millis() - frameStart;
    if (spent < framePeriodMs) delay(framePeriodMs - spent);
  }
  viewers = --bViewers;
  LOGI("Cam B stream: viewer left after %lu s, %lu frames (%d still watching)",
       (unsigned long)((millis() - t0) / 1000), (unsigned long)frames, viewers);
  return res;
}

static void camLinkRegisterHandlers(httpd_handle_t srv) {
  static httpd_uri_t infoUri = {"/b/info", HTTP_GET, bInfoHandler, NULL};
  static httpd_uri_t captureUri = {"/b/capture", HTTP_GET, bCaptureHandler, NULL};
  static httpd_uri_t flashUri = {"/b/flash", HTTP_GET, bFlashHandler, NULL};
  static httpd_uri_t flipUri = {"/b/flip", HTTP_GET, bFlipHandler, NULL};
  httpd_register_uri_handler(srv, &infoUri);
  httpd_register_uri_handler(srv, &captureUri);
  httpd_register_uri_handler(srv, &flashUri);
  httpd_register_uri_handler(srv, &flipUri);
}

static void camLinkRegisterStreamHandlers(httpd_handle_t srv) {
  static httpd_uri_t streamUri = {"/b/stream", HTTP_GET, bStreamHandler, NULL};
  httpd_register_uri_handler(srv, &streamUri);
}

// Cam B's live view also gets its own server on port 82. A server answers one
// request at a time, so with Cam A's and Cam B's streams both on port 81 the
// second one waited until the first stopped. With port 82, both play at once.
static httpd_handle_t bStreamServer = NULL;
static void camLinkStartStreamServer() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 82;
  config.ctrl_port = 32770; // 32768 and 32769 are taken by ports 80 and 81
  config.max_uri_handlers = 2;
  config.lru_purge_enable = true;
  esp_err_t err = httpd_start(&bStreamServer, &config);
  if (err == ESP_OK) {
    static httpd_uri_t streamUri = {"/b/stream", HTTP_GET, bStreamHandler, NULL};
    httpd_register_uri_handler(bStreamServer, &streamUri);
    LOGI("Cam B stream server running on port 82");
  } else {
    LOGE("Cam B stream server failed to start (port 82): %s", esp_err_to_name(err));
  }
}

static void camLinkInfoJson(char *out, size_t size) {
  snprintf(out, size, ",\"camBLink\":%s,\"camBLinkOk\":%lu,\"camBLinkFail\":%lu", camBLinkAlive() ? "true" : "false",
           (unsigned long)linkOk, (unsigned long)linkFail);
}

static void camLinkStatusText(char *out, size_t size) {
  snprintf(out, size, "Cam B link : %s (%lu ok, %lu failed, last error: %s)\n",
           camBLinkAlive() ? "OK" : "not heard lately", (unsigned long)linkOk, (unsigned long)linkFail, linkLastError);
}

static void camLinkLeaderBegin() {
  linkLock = xSemaphoreCreateMutex();
  camLinkStartUart();
}

// Asks Cam B once after boot, so the log shows straight away if the wire works.
static void camLinkLeaderCheck() {
  char reply[220];
  if (linkCommand("I", reply, sizeof(reply))) LOGI("Cam B answers on the wire");
  else LOGW("Cam B not answering on the wire yet (%s)", linkLastError);
}

#endif // CAMLINK_LEADER
