// ESP32-CAM B: camera only.
//
// Cam B is a follower. It is NOT wired to the Nano; it only talks over
// Wi-Fi. The web app's backend polls it (/info), takes snapshots (/capture),
// shows its live stream (:81/stream) and sets its light (/flash?level=).
// Everything it does lives in ../common/cam_core.h, shared with Cam A.
//
// Wiring: 5 V and GND from the buck (brown pair of the head cable). Its
// IO13 / IO14 can stay on the spare green pair, unused.
//
// Upload: see firmware/README.md (it needs the common folder on the
// include path, so use the build script or the arduino-cli command there).

#define CAM_ID 2
#define CAM_ROLE "B"
// Cam B full Wi-Fi power (19.5 dBm): its spot on the head is weaker, and at
// 11 dBm it never got onto the network there (2026-12-17). Cam A stays at 11.
#define WIFI_TX_QDBM 78
#include "cam_core.h"

void setup() {
  CamHooks hooks; // no extras for Cam B
  camCoreBegin(hooks);
}

void loop() {
  camCoreLoop();
  delay(20);
}
