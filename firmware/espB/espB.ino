// ESP32-CAM B: camera on a wire, no Wi-Fi (since 2026-12-17).
//
// Cam B keeps its radio OFF. Cam A (the master, on Wi-Fi) asks it for
// pictures over a short serial wire and serves them to the web app, so only
// one radio is on the head. Two radios ~25 mm apart crowded each other.
//
// Wiring (see ../common/camlink.h):
//   Cam B IO15 (RX) <- Cam A IO14 (TX)
//   Cam B IO14 (TX) -> Cam A IO15 (RX)
//   5 V and GND from the buck, as before.
// Not wired to the Nano.
//
// Upload: see firmware/README.md (it needs the common folder on the
// include path, so use the build script or the arduino-cli command there).

#define CAM_ID 2
#define CAM_ROLE "B"
#define CAM_WIFI_OFF
#define CAMLINK_FOLLOWER
#include "cam_core.h"
#include "camlink.h"

void setup() {
  CamHooks hooks; // no extras for Cam B
  camCoreBegin(hooks);
  camLinkStartUart();
  setCpuFrequencyMhz(80); // quieter; plenty for passing pictures down the wire
  lastUseMs = millis();
  LOGI("Waiting for Cam A's requests on the wire");
}

void loop() {
  camCoreLoop();
  camLinkFollowerLoop();
  delay(1);
}
