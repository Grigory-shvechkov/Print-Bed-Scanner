# Print Bed Scanner

Web app that watches the print shelf: a carriage rides a rail along the shelf, an arm swings two ESP32-CAMs
over the printers, and this page drives the carriage, shows each printer's PrusaLink status and saves photos.

## What runs where

```
Browser (this page, npm run dev)
   │
   ▼
Backend on the PC (npm run backend, port 3001)   <- the boss: decides what happens
   │ Wi-Fi                │ Wi-Fi                │ LAN
   ▼                      ▼                      ▼
Cam A (ESP32-CAM)      Cam B (ESP32-CAM)      Prusa printers (PrusaLink)
camera + Nano bridge   camera only
   │ 2 serial wires (Nano D0/D1 <-> Cam A IO14/IO13)
   ▼
Arduino Nano 33 BLE: stepper, arm servo, limit switches
```

- The backend checks both cameras every 5 s, Cam A's carriage status every 2 s (every 0.5 s while moving), and
  every printer every 30 s.
- Commands (Home, jog, Go to, arm angle, STOP) go backend -> Cam A -> Nano. Cam A only passes them on.
- Safety lives on the carriage: the Nano's limit switches stop it at both ends whatever the page says, and Cam A
  sends STOP itself if it stops hearing from the backend for 3 s during a move it started (laptop asleep,
  Wi-Fi gone).
- The firmware for all three boards is in [firmware/](firmware/).

## Getting started

Install Node.js LTS, then:

```sh
npm install
npm run backend   # terminal 1: talks to the cameras, carriage and printers (port 3001)
npm run dev       # terminal 2: the page; open the URL it prints
```

`npm run build` type-checks and builds into `dist`; `npm run lint` checks the source.

The cameras must be on the same Wi-Fi as this computer (see `firmware/README.md`). The printers must be
reachable from this computer too (their IPs are in `printers.json`).

## Settings (printer_keys.env)

All optional. The file is git-ignored, so passwords never get committed.

| Setting | Meaning |
| --- | --- |
| `CAMERA_COUNT=2` | How many cameras (default 2: Cam A = cam1, Cam B = cam2) |
| `CAM1_HOST=192.168.137.23` | Cam A's IP, if `cam1.local` isn't found |
| `CAM2_HOST=192.168.137.24` | Cam B's IP, if `cam2.local` isn't found |
| `CAMA_PASS=...` | Password of Cam A's carriage control, if one is set in its firmware (user `admin`) |
| `TIGRESS_USER=...` / `TIGRESS_PASS=...` | PrusaLink login for one printer: its name in capitals |
| `PRUSALINK_USER=...` | One user name for every printer (each still needs its `<NAME>_PASS`) |

The older pair `MK4_USER` + `TIGRESS=<password>` still works. A printer without a login shows
"not configured".

## Page sections

- **Carriage:** position, homed or not, switches, arm angle. STOP (always on), Home, jog ±1/10/100 mm,
  Go to (mm from the left end), speed, arm angle. Shows the Nano's recent messages.
- **Printers:** one card per printer from `printers.json`, with its PrusaLink state (printing = state
  `PRINTING`), progress, temperatures, and the latest scan photo.
- **Cameras:** snap, live view, flash LED (Off/25/50/100), saved photos.

## Positions and scans

1. Press **Home** (position 0 = left switch). Positions only mean something after homing, so saving and
   scanning are refused until then.
2. Drive the carriage and the arm until a printer's bed is in view, choose the camera (Cam A or Cam B) on that
   printer's card, and press **Save carriage position here**. It goes into `printer_positions.json`:
   rail position (steps and mm), arm angle and camera.
3. **Scan** drives back there, sets the arm, waits for it to settle and saves a photo named
   `cam1_<time>_<Printer>.jpg` in `captures/`. The card shows the newest one.

Only one scan runs at a time. If the carriage doesn't arrive (limit switch, STOP), the scan fails and says
where it stopped.

## Later: alignment symbols

Each printer will get a printed symbol (marker) on its frame; `printers.json` already has a `marker` field for
its id. The plan: on a scan, the camera looks for that printer's symbol, the backend measures how far off
centre it is, nudges the carriage (and arm) by that amount and only then takes the photo. The saved position
stays as the starting point; the symbol fixes the last few millimetres.

## API (backend)

| Route | Does |
| --- | --- |
| `GET /api/carriage` | Carriage status (from Cam A) |
| `POST /api/carriage/command {cmd}` | One Nano command (allowed: m, g, r, hl, hr, ht, z, e, d, p, v, a, s, sv, sg, son, soff) |
| `POST /api/carriage/stop` | STOP |
| `GET /api/carriage/log?since=N` | Recent Nano messages |
| `GET /api/printers` | Printers with status, saved position, last scan |
| `POST /api/printers/:name/position {cam}` | Save the current carriage position for a printer |
| `POST /api/printers/:name/scan` | Drive there and take a photo |
| `GET /api/cameras`, `POST /api/cameras/:id/snap`, `POST /api/snap-all` | Cameras |
| `POST /api/cameras/:id/light {level}` | Flash LED 0-100 % |
| `GET /api/cameras/:id/stream`, `GET /api/captures`, `GET /captures/<file>` | Live view and photos |

Not allowed over Wi-Fi: `c` (spins until stopped), `l` and `sw` (endless loops) and the servo calibration
commands. Use the USB control panel for those.
