# Firmware

All the code that runs on the scanner's boards. Each board's code is in its own folder, so you can review and version it on its own.

| Folder | Board | What it does |
|---|---|---|
| `nano/VCarriageControl/` | Arduino Nano 33 BLE Sense Rev2 | Drives the carriage stepper, the arm servo and the limit switches. Takes commands from USB, Bluetooth and **Cam A** (D0/D1). |
| `espA/` | ESP32-CAM **A** (`cam1.local`) | Camera, plus the **bridge to the Nano**: the web app sends carriage and arm commands to Cam A over Wi-Fi, and Cam A passes them to the Nano over two wires. Stops the carriage if the web app goes quiet during a move. Has a small test page at `/control`. |
| `espB/` | ESP32-CAM **B** (`cam2.local`) | Camera only. Talks to the web app over Wi-Fi. Not wired to the Nano. |
| `common/cam_core.h` | both cameras | Shared camera, Wi-Fi, web server and light code. Edit it once and both cameras get the change. |
| `wifi_config.example.h` | both cameras | Template for your Wi-Fi name, password and the control password. |

## Who is the boss

```
Web app (browser)  ->  backend on the PC (npm run backend)   <- the boss
                         |  Wi-Fi             | Wi-Fi
                         v                    v
                  Cam A: camera +          Cam B: camera
                  Nano bridge
                         |  2 wires (UART, 115200 baud)
                         v
                  Nano: stepper, servo, limit switches
```

The web app checks both cameras. Cam A has the extra job of passing commands to the Nano. The Nano's limit switches stop the carriage no matter what any web page says.

## Wiring: 4 wires per camera

Each camera gets the same 4-wire plug: **5V, GND, IO15, IO14** (data wires: **blue** = from the Nano, **green** = to the Nano). Both boards use 3.3 V logic on the data wires, so they connect straight to the Nano, with no level shifter. **Cross the data wires:** each board's TX goes to the other board's RX.

| Camera pin | Wire color | Cam A to Nano | Cam B to Nano |
|---|---|---|---|
| 5V | (power) | buck 5.5 V out | buck 5.5 V out |
| GND | (power) | buck GND (shared with Nano GND) | buck GND (shared with Nano GND) |
| **IO15** (camera receives) | **blue** | **D11** (Nano TX) | **D9** (wired, not used yet) |
| **IO14** (camera sends) | **green** | **D12** (Nano RX) | **D10** (wired, not used yet) |

- **Cam A's pair is live** on **D11/D12** (2026-12-17). Not D0/D1: those header pins aren't soldered on this Nano. The firmware puts a UART on D11/D12 (`camSerial` in the sketch).
- **Cam B's pair is wired to D9 (blue) / D10 (green) but not used yet** ("there if we need it"). Nothing in the firmware drives those pins, so it's harmless. To use it later, add a second link in the Nano sketch like `camSerial`: `UART camBSerial(digitalPinToPinName(9), digitalPinToPinName(10), NC, NC);` (the nRF52840 has two UARTs, so this uses the second one; Cam A already has the first).
- Never land a camera wire on D2–D7: those are the stepper driver, servo and limit switches. D8 is skipped too, because it was the old EN pin and may still have a trace on the PCB.
- No SD cards: IO14 is also the SD card's clock.

## Pin map (decided 2026-12-17)

Same layout on both cameras, so either board can become Cam A later.

| Pin | ESP A | ESP B |
|---|---|---|
| IO15 | Nano link: receives from Nano D11 (blue) | wired to Nano D9 (blue), unused |
| IO14 | Nano link: sends to Nano D12 (green) | wired to Nano D10 (green), unused |
| IO4 | white flash LED (built in) | white flash LED (built in) |
| **IO2** | **spare #1**: first choice for anything new (button, sensor, LED) | spare #1 |
| **IO13** | **spare #2** | spare #2 |
| IO12 | don't use (board won't boot if it's HIGH at power-up) | don't use |
| IO0 | camera clock, and upload mode (to GND while uploading) | same |
| IO1 / IO3 | USB programming + Serial Monitor | same |
| IO16 | internal memory (PSRAM), never use | same |
| 5V / GND | from the 5.5 V buck (head cable) | from the 5.5 V buck |

No SD cards: the SD slot would need IO2, IO12, IO13, IO14 and IO15.

## One-time setup

1. Copy `wifi_config.example.h` to `wifi_config.h` (same folder) and fill in your 2.4 GHz Wi-Fi name and password. Git ignores `wifi_config.h`, so your password is never committed.
2. *(Optional)* Set `CONTROL_PASS` in it too. Then Cam A's control page and carriage commands ask for a login (user `admin`). If you set it, also put `CAMA_PASS=<same password>` in `printer_keys.env` so the backend can log in.

## Compile and upload

Use `build.ps1` in this folder. It uses the arduino-cli that comes with the Arduino IDE. **Open it from VS Code's terminal in the `firmware` folder.**

Compile everything (checks that the code builds; uploads nothing):

```powershell
.\build.ps1
```

See which COM port each plugged-in board is on:

```powershell
.\build.ps1 -List
```

Upload one board (close any Serial Monitor or control page that has the port open first):

```powershell
.\build.ps1 espA -Upload -Port COM5
```

> The Arduino IDE can't build the camera sketches on its own: it doesn't see `common/` or `wifi_config.h`. Use `build.ps1`. The Nano sketch opens and uploads fine from the IDE as before.

### Upload order

Plug in **one board at a time**, so you always know which COM port is which board.

1. **Nano** (USB cable straight into the Nano), only if its code changed:
   `.\build.ps1 nano -Upload -Port COM3`
2. **ESP A.** Unplug the Nano's USB and plug Cam A into its programmer (ESP32-CAM-MB board, or a USB-serial adapter).
   - Run `.\build.ps1 -List` and note the new COM port.
   - **Plain USB-serial adapter only:** connect IO0 to GND and press RESET to enter upload mode. Afterwards, remove the IO0 wire and press RESET again. The ESP32-CAM-MB board does this for you.
   - `.\build.ps1 espA -Upload -Port COMx`
   - Open the Serial Monitor at 115200 baud. Check for `Joined "...": IP 192.168.x.x` and a line saying the Nano link is up (if the Nano is wired and powered).
3. **ESP B.** Unplug Cam A, plug Cam B into the same programmer, and repeat with `espB`.
4. Put both cameras back on the head and power everything from the 12 V supply.
5. On the PC, start the web app (see the main README): `npm run backend` and `npm run dev`.

Each camera's IP address is printed on its Serial Monitor. If `cam1.local` / `cam2.local` don't resolve on the PC, put the IPs in `printer_keys.env` as `CAM1_HOST=...` and `CAM2_HOST=...`.

## Nano command set

Unchanged from `VCarriageControl` (115200 baud, one command per line, each answered with a `STAT ...` line). See the comment at the top of `nano/VCarriageControl/VCarriageControl.ino`. New in STAT: `homed=1` after `hl` (or `z`), and `cam=1` while Cam A is talking to the Nano (on D11/D12).

The web app doesn't allow `c` (spin non-stop), `l`, `sw` or the servo calibration commands over Wi-Fi. Use USB for those.
