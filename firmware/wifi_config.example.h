// Wi-Fi settings for both ESP32-CAMs (Cam A and Cam B).
//
// 1. Copy this file to firmware/wifi_config.h (same folder as this one).
// 2. Put your network's name and password below.
// 3. Build and upload both cameras (see firmware/README.md).
//
// wifi_config.h is in .gitignore, so your passwords never get committed.
// Without wifi_config.h each camera makes its own network instead
// ("ESP32-CAM-1" / "ESP32-CAM-2", password camera123, at http://192.168.4.1),
// and the web app can't reach both cameras at once.
//
// The network must be 2.4 GHz (the ESP32 can't use 5 GHz) and can't be one
// with a login page (most school/enterprise Wi-Fi). Easiest: turn on Windows
// "Mobile hotspot" on the computer running the web app (Settings > Network &
// internet > Mobile hotspot, band 2.4 GHz) and use its name and password here.
#pragma once

#define WIFI_SSID "your-network-name"
#define WIFI_PASS "your-password"

// Optional: password for Cam A's carriage controls (/control and /carriage/...).
// When set, the browser asks for a login: user "admin", this password. The
// web app's backend needs the same password in printer_keys.env:
//   CAMA_PASS=the-same-password
// Leave it commented out for no login (fine on your own hotspot).
// #define CONTROL_PASS "choose-a-password"
