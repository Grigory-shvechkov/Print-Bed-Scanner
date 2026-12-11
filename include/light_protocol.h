// Shared by the Nano 33 BLE (src/nano) and the ESP32-CAMs (src/esp32cam).
//
// How the light control works
// ---------------------------
// There are no Bluetooth connections. Both kinds of board only send
// advertisements (small broadcast packets) and listen for them:
//
//   Nano  --"command" advert, ~10x per second-->  every camera
//   each camera  --"status" advert, ~2x per second-->  Nano (for the status display)
//
// The command advert always carries the full wanted state (a brightness for
// every camera), so a lost packet doesn't matter: the next one, 100 ms later,
// says the same thing. A camera that reboots picks the state up within about
// a second. There are no connections that can drop and no limit on the
// number of cameras.
//
// Both packets use the "manufacturer specific data" field of the advert,
// with company ID 0xFFFF (reserved for testing, no real company).
//
// Command (Nano -> cameras), LP_CMD_LEN bytes:
//   [0..1]  0xFF 0xFF        company ID
//   [2..3]  'C' 'L'          magic: "camera lights command"
//   [4]     LP_VERSION
//   [5]     LIGHT_GROUP      cameras ignore commands from another group
//   [6]     session          random number picked each time the Nano boots
//   [7]     seq              goes up by one on every change
//   [8..15] level for CAM-1..CAM-8, in percent (0-100), or LP_LEVEL_UNSET
//
// Status (camera -> Nano), LP_STATUS_LEN bytes:
//   [0..1]  0xFF 0xFF        company ID
//   [2..3]  'C' 'S'          magic: "camera lights status"
//   [4]     LP_VERSION
//   [5]     LIGHT_GROUP
//   [6]     camera id (CAM_ID)
//   [7]     current level, percent
//   [8]     who set it (LpSource)
//   [9]     session of the last command the camera acted on
//   [10]    seq of the last command the camera acted on
//   [11]    flags (LP_FLAG_*)
#pragma once
#include <stdint.h>
#include <string.h>

// Pick any number 0-255. Every board in one setup must use the same one, so
// that two setups in the same room (e.g. classmates) don't control each other.
// Set it in platformio.ini under [common].
#ifndef LIGHT_GROUP
#define LIGHT_GROUP 1
#endif

#define LP_VERSION 1
#define LP_MAX_CAMS 8          // CAM_ID can be 1..8
#define LP_LEVEL_UNSET 0xFF    // "no command for this camera, leave it alone"

#define LP_CMD_LEN 16
#define LP_STATUS_LEN 12

// Byte offsets shared by both packets
#define LP_OFF_MAGIC0 2
#define LP_OFF_MAGIC1 3
#define LP_OFF_VERSION 4
#define LP_OFF_GROUP 5
// Command packet
#define LP_OFF_SESSION 6
#define LP_OFF_SEQ 7
#define LP_OFF_LEVELS 8
// Status packet
#define LP_OFF_CAM_ID 6
#define LP_OFF_LEVEL 7
#define LP_OFF_SOURCE 8
#define LP_OFF_SEEN_SESSION 9
#define LP_OFF_SEEN_SEQ 10
#define LP_OFF_FLAGS 11

#define LP_FLAG_HEARING_NANO 0x01 // camera heard a command in the last few seconds

enum LpSource : uint8_t {
  LP_SRC_BOOT = 0, // nothing has set the light since the camera booted
  LP_SRC_NANO = 1, // set by a Bluetooth command from the Nano
  LP_SRC_WEB = 2,  // set from the camera's web page
  LP_SRC_SERIAL = 3 // set from the camera's own Serial Monitor
};

inline const char *lpSourceName(uint8_t s) {
  switch (s) {
    case LP_SRC_BOOT: return "boot";
    case LP_SRC_NANO: return "Nano";
    case LP_SRC_WEB: return "web page";
    case LP_SRC_SERIAL: return "camera serial";
    default: return "?";
  }
}

inline bool lpHasHeader(const uint8_t *p, int len, int wantLen, char magic1) {
  return len >= wantLen && p[0] == 0xFF && p[1] == 0xFF &&
         p[LP_OFF_MAGIC0] == 'C' && p[LP_OFF_MAGIC1] == magic1;
}
inline bool lpIsCommand(const uint8_t *p, int len) { return lpHasHeader(p, len, LP_CMD_LEN, 'L'); }
inline bool lpIsStatus(const uint8_t *p, int len) { return lpHasHeader(p, len, LP_STATUS_LEN, 'S'); }

inline void lpWriteHeader(uint8_t *p, char magic1) {
  p[0] = 0xFF;
  p[1] = 0xFF;
  p[LP_OFF_MAGIC0] = 'C';
  p[LP_OFF_MAGIC1] = magic1;
  p[LP_OFF_VERSION] = LP_VERSION;
  p[LP_OFF_GROUP] = LIGHT_GROUP;
}

// Formats bytes as "FF FF 43 4C ..." for debug output.
inline void lpHex(const uint8_t *p, int len, char *out, int outSize) {
  static const char digits[] = "0123456789ABCDEF";
  int o = 0;
  for (int i = 0; i < len && o + 3 < outSize; i++) {
    out[o++] = digits[p[i] >> 4];
    out[o++] = digits[p[i] & 0x0F];
    out[o++] = ' ';
  }
  out[o > 0 ? o - 1 : 0] = '\0';
}
