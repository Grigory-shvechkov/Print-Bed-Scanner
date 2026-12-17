# CameraSetup: ESP32-CAM test

PlatformIO project for the AI-Thinker ESP32-CAM. The board starts its own Wi-Fi network and serves a web page with a live camera stream.

## Build and upload

1. Install VS Code and the **PlatformIO IDE** extension.
2. Clone this repo and open the folder in VS Code (PlatformIO detects `platformio.ini`).
3. Connect the ESP32-CAM through a USB-serial adapter, then click **Upload** in the PlatformIO toolbar.
4. Open the **Serial Monitor** (115200 baud) to see status messages.

## Using it

1. On your computer or phone, join the Wi-Fi network **`ESP32-CAM`** (password `camera123`).
2. Open http://192.168.4.1 in a browser.

| URL | What it does |
| --- | --- |
| `/` | Page with live stream and buttons |
| `/capture` | Single JPEG snapshot |
| `:81/stream` | MJPEG live stream |
| `/flash?on=1` / `/flash?on=0` | Turn the onboard flash LED on or off |

The network name and password are set at the top of [src/main.cpp](src/main.cpp).

## Controlling the lights from an Arduino Nano 33 BLE

The Nano 33 BLE ([src/nano/main.cpp](src/nano/main.cpp)) sets the flash LED brightness on every camera over Bluetooth. No wires are needed between the boards.

**How it works:** there are no Bluetooth connections. About 10 times a second, the Nano broadcasts the brightness it wants for each camera, and the cameras listen and set their LED. Each camera also broadcasts its own status, which the Nano listens for every 10 seconds to show which cameras are on and whether they're in sync. A lost packet doesn't matter because the next one 100 ms later carries the same state, and a camera that reboots picks it up within a second. The packet format is documented in [include/light_protocol.h](include/light_protocol.h), which both boards share.

This project has two PlatformIO environments. Choose one with the environment switcher in the VS Code status bar before you build or upload:

| Environment | Board | Code |
| --- | --- | --- |
| `esp32cam` | ESP32-CAM | [src/esp32cam/](src/esp32cam/) |
| `nano33ble` | Arduino Nano 33 BLE | [src/nano/](src/nano/) |

### Setup

1. **Cameras:** give each camera its own number. In `platformio.ini`, set `-DCAM_ID=1` and upload to the first camera, then change it to `-DCAM_ID=2` for the second camera, and so on (1–8). Each camera creates its own Wi-Fi network, `ESP32-CAM-<number>`.
2. **Nano:** switch to the `nano33ble` environment and upload.
3. **Group number:** `LIGHT_GROUP` under `[common]` in `platformio.ini` must be the same on every board. If someone nearby runs this same code, choose a different number so your Nano doesn't control their cameras.
4. *(Optional)* Wire a push button between **D9** and **GND** on the Nano. Each press turns all the lights on or off. (D2 is taken by the stepper driver's EN pin.)

### Carriage and arm

The same Nano also drives the carriage stepper (A4988: EN = D2, STEP = D3, DIR = D4) and the arm servo (D5). Pins, wiring and every command are listed at the top of [src/nano/carriage.cpp](src/nano/carriage.cpp). The VCarriage Control web page works with this firmware over **USB** (Connect USB). Close the PlatformIO Serial Monitor first, because only one program can use the port. Typing `?` or `help` lists both the carriage and the light commands.

The Nano's orange LED stays on when it has heard at least one camera recently, and blinks when it hasn't heard any.

### Nano commands (Serial Monitor, 115200 baud)

| Command | Effect |
| --- | --- |
| `on` / `off` / `toggle` | All cameras |
| `0`–`100` | Brightness in percent for all cameras (e.g. `40`) |
| `2 on`, `2 off`, `2 25` | Only camera 2 |
| `2 release` | Stop controlling camera 2 (it keeps its current level) |
| `status` | Table of cameras: level, who set it, in sync or not, signal strength |
| `scan` | List every Bluetooth device the Nano hears for 10 s |
| `debug 0` / `1` / `2` | Less or more Serial Monitor detail |

After the Nano boots, cameras keep their current light until you send a command.

### Camera commands and status

- **Serial Monitor:** `status`, `level <0-100>` (test the LED without the Nano), `debug 0/1/2`, `help`. Every 10 s the camera prints a stats line (Nano packets heard, signal strength, stream fps, free memory). It also prints a warning if it can't hear the Nano.
- **Web page:** buttons for 0/25/50/100% and a status box that updates every 2 s. The same text is available at `/status`, and `/flash?level=0..100` sets the light.

If the web page or camera serial sets the light, the Nano shows that camera as "overridden on the camera" until you send it a new command.

### Troubleshooting

| You see | Meaning / fix |
| --- | --- |
| Camera: `No commands from the Nano` | The Nano is off, running old code, out of range, or using a different `LIGHT_GROUP`. |
| Nano: `No camera status heard` | Same checks from the other side. Type `scan` on the Nano and look for a line marked `<-- camera status`. |
| Nano: camera `WAITING for latest command` | The camera hasn't heard the newest broadcast yet. If it stays like this, the camera is too far away. |
| Camera: `Reset reason: BROWNOUT` | The camera's 5V supply is too weak. Use a better USB port or power supply. |
| Camera: `Reset reason: CRASH` | Copy the error printed just before the reboot. |
