/*
  VCarriage control - stepper carriage + MG996R shoulder servo
  ============================================================
  Board: Arduino Nano 33 BLE Sense Rev2 (3.3 V logic)

  Pins (per PROJECT_NOTES.md pin map, updated 2026-12-06 for the hand-made PCB):
    D2  -> A4988 EN   (active LOW; was D8 before 2026-12-06)
    D3  -> A4988 STEP
    D4  -> A4988 DIR
    D5  -> MG996R signal (orange)
    D6  -> LEFT limit switch, D7 -> RIGHT limit switch (swapped 2026-12-16)
           Wired NC (normally closed) pin -> switch -> GND, internal pull-up:
           pin reads LOW at rest, HIGH when pressed. A broken wire reads as
           pressed (fail-safe).
    D11 (TX) / D12 (RX) = serial link to ESP32-CAM A, 115200 baud (2026-12-17):
           D11 -> cam IO15 (blue wire), cam IO14 -> D12 (green wire).
           (Not D0/D1: those header pins aren't soldered on this Nano. The
           nRF52840's second UART can sit on any pins, so it's set up below.)
           Cam A forwards the web app's commands here and reads the replies.
           Cam B: D9 -> cam IO15 (blue), cam IO14 -> D10 (green). Wired but NOT
           used by this firmware yet (Cam B talks over Wi-Fi only).

  A4988: MS1-3 tied to VDD (1/16 microstepping), RESET jumpered to SLEEP,
         VDD from Nano 3V3, VMOT from 12 V.
  Servo: powered from the 5.5 V buck (NOT the Nano), GND shared.
  Servo uses the nRF52 HARDWARE PWM (mbed::PwmOut). The Servo library's
  software-timed pulses made the MG996R twitch on this board.

  Drive: GT2 belt + 20T pulley = 40 mm/rev = 3200 steps/rev -> 80 steps/mm.

  Serial: 115200 baud, newline-terminated. Every command answers with a
  STAT line (used by the GUI in VCarriageGUI/index.html).
  Bluetooth: the same commands over BLE (Nordic UART Service), device name
  "VCarriage". Needs the ArduinoBLE library.
  Cam A (camSerial, D11/D12): OFF since 2026-12-17 (USE_CAM_LINK 0). The
  camera data wires are not used; the web app drives the Nano over Bluetooth.

  Carriage (stepper):
    c [-1]        spin continuously (test) until "!"; c -1 = reverse
    m <steps>     move relative          g <pos>     go to absolute step position
    r <revs>      move relative revs     z           set current position = 0 (home)
    v <sps>       max speed, steps/s     a <sps2>    acceleration, steps/s^2
    e / d         enable / disable driver
    l             toggle demo loop (3 revs fast fwd, 3 revs slow back)
    hl            HOME LEFT: run left to the left switch, back off, touch
                  again slowly, then call that position 0
    hr            run right to the right switch the same way; reports the
                  position there (= usable travel when homed left first)
    ht            L/R test: touch right switch, then home left; reports travel
    !             STOP: decelerates any move in progress, stops sweep/loop

  Arm (servo):
    s <deg>       go to angle 0-180 (at the slew speed below)
    sv <deg/s>    slew speed, 0 = instant
    sh [deg]      set home angle (no arg = current angle)
    sg            go to home angle
    son / soff    hold / release (release = limp, the arm will drop!)
    sw            toggle slow sweep 0 <-> 180
    su <us>       raw pulse width (calibration)
    smin <us>     pulse width for 0 deg   (default 450, calibrated)
    smax <us>     pulse width for 180 deg (default 2325, calibrated)

  While the carriage moves (or homes), arm commands and p still run at once;
  other commands wait until the move ends. STAT mv=1 while a move runs.

  Limit switches: every move (m, g, r, c, demo) stops when the switch on
  the side it is heading toward closes, and won't start toward a pressed
  switch ("LIMIT STOP: ..."). Moving away from a pressed switch is allowed.
  STAT has limL / limR
  (1 = pressed), and each change sends a line "LIMIT L=<0|1> R=<0|1>".

  p               print status          ?    help

  STAT also has homed=1 after a successful "hl" (or "z"); it goes back to 0
  when homing fails or the driver is disabled ("d"), because the carriage can
  then be pushed by hand. cam=1 while Cam A has sent something in the last 5 s.
*/

#include "mbed.h"

// ---------------- Bluetooth (BLE) ----------------
// ON (2026-12-06): commands are accepted over USB serial AND Bluetooth.
// Set to 0 for USB only. Needs the ArduinoBLE library.
// "Nordic UART Service" layout, device name "VCarriage". The control panel's
// "Bluetooth" button connects to it with Web Bluetooth (Edge/Chrome).
// Data goes in 20-byte chunks; lines end in '\n'.
#ifndef ENABLE_BLE
#define ENABLE_BLE 1
// The data wires between the cameras and the Nano are NOT used (Gregory,
// 2026-12-17): the carriage is driven over Bluetooth (or USB). With 0 the
// Cam A UART on D11/D12 is never started, nothing is read from it (so a
// loose or floating wire can't inject commands or a stray stop) and nothing
// is sent to it. Set 1 to bring the wired link back.
#define USE_CAM_LINK 0
#endif

#if ENABLE_BLE
#include <ArduinoBLE.h>
BLEService        uartService("6E400001-B5A3-F393-E0A9-E50E24DCCA9E");
BLECharacteristic rxChar("6E400002-B5A3-F393-E0A9-E50E24DCCA9E", BLEWrite | BLEWriteWithoutResponse, 20);
// Every Bluetooth write is copied here the moment it arrives (event handler,
// runs inside BLE.poll()). Until 2026-12-17 the sketch read rxChar's single
// value after BLE.poll(), so when two writes came in between polls (the
// page's status request and a Scan command), the second overwrote the first
// and the command was lost: Scan's "s 180" never reached the arm.
String bleRaw;
void onRxWritten(BLEDevice, BLECharacteristic c) {
  int len = c.valueLength();
  const uint8_t* d = c.value();
  if (bleRaw.length() < 512) for (int i = 0; i < len; i++) bleRaw += (char)d[i];
}
BLECharacteristic txChar("6E400003-B5A3-F393-E0A9-E50E24DCCA9E", BLENotify, 20);
String bleIn;
unsigned long lastBlePoll = 0;
#endif
bool bleOk = false;

// ---------------- Pins ----------------
const uint8_t PIN_STEP  = 3;
const uint8_t PIN_DIR   = 4;
const uint8_t PIN_EN    = 2;   // moved from D8 (2026-12-06) so EN/STEP/DIR are adjacent for the PCB
const uint8_t PIN_SERVO = 5;
const uint8_t PIN_LIM_L = 6;   // left limit switch (swapped from D7, 2026-12-16)
const uint8_t PIN_LIM_R = 7;   // right limit switch

// ---------------- Stepper config ----------------
const uint16_t FULL_STEPS_PER_REV = 200;   // MOONS MS17HD2P4100, 1.8 deg
const uint8_t  MICROSTEPS         = 16;    // MS1-3 hard-wired to VDD
const bool     INVERT_DIR         = true;  // flipped 2026-12-16: negative steps now move LEFT (was right)
const long     STEPS_PER_REV      = (long)FULL_STEPS_PER_REV * MICROSTEPS;
const float    MIN_SPEED          = 50.0;  // steps/s at start/end of a move

float maxSpeed     = 2000.0;   // steps/s   (80 steps/mm -> 25 mm/s)
float acceleration = 4000.0;   // steps/s^2

long currentPos    = 0;
bool driverEnabled = false;
bool stopRequested = false;
bool demoLoop      = false;
bool homed         = false;   // position 0 = left switch (set by hl or z)

// ---------------- Servo config ----------------
const int SERVO_HOME_DEFAULT = 0;    // angle the arm goes to at power-up (was 90; 0 since 2026-12-16)

mbed::PwmOut servoPwm(digitalPinToPinName(PIN_SERVO));
// The arm's slewing runs from a 10 ms hardware Ticker (servoTick), not from
// loop(): Bluetooth sends can block loop() for 100+ ms, which made the arm
// stop-start (jitter). Variables the Ticker touches are volatile.
volatile int   servoMinUs   = 450;    // calibrated 2026-12-16 (true 0 deg)
volatile int   servoMaxUs   = 2325;   // calibrated 2026-12-16 (true 180 deg)
int            servoHome    = SERVO_HOME_DEFAULT;
volatile float servoPos     = SERVO_HOME_DEFAULT;  // angle currently commanded to the servo
volatile float servoTarget  = SERVO_HOME_DEFAULT;  // where it is slewing to
volatile float servoSpeed   = 0.0;                 // deg/s, 0 = instant (full servo speed: smoothest going down, 2026-12-17)
volatile bool  servoHolding = false;
volatile bool  servoSweep   = false;
mbed::Ticker   servoTicker;
const float    SERVO_TICK_S = 0.010;

// ---------------- Limit switches ----------------
const bool LIMIT_ACTIVE_LOW = false;       // switches wired NC to GND + pull-up: rest = LOW, pressed = HIGH (tested 2026-12-16)
const unsigned long LIMIT_DEBOUNCE_MS = 15;
bool limL = false, limR = false;           // debounced: true = pressed
bool rawL = false, rawR = false;
unsigned long rawLChanged = 0, rawRChanged = 0;
bool inMove = false;
bool homing = false;
long leftTouchPos = 0;   // position the left switch was touched at, before it became 0   // no STAT pushes mid-sequence (STAT = command finished)

// ---------------- Homing ----------------
const bool  LEFT_IS_NEGATIVE = true;   // negative steps move the carriage left (GUI jog -mm = left)
const float HOME_FAST_SPS    = 4000;   // 50 mm/s first approach
const float HOME_SLOW_SPS    = 640;    //  8 mm/s second touch
const long  HOME_BACKOFF     = 400;    //  5 mm back off between touches
const long  HOME_MAX_STEPS   = 3400L * 80;  // give up after 3.4 m (longer than the rail)

// ---------------- Input buffer ----------------
String inLine;

// ---------------- Cam A link (D11 = TX, D12 = RX) ----------------
// A UART on our own choice of pins (the nRF52840 can route a UART to any pin).
// Constructor order: TX pin, RX pin, RTS, CTS (no flow control).
UART camSerial(digitalPinToPinName(11), digitalPinToPinName(12), NC, NC);
// Replies to Cam A go through a ring buffer that is sent a byte at a time
// in the spare time between steps, so a STAT line (about 200 bytes = 17 ms
// at 115200 baud) never stalls the stepper during a move.
const unsigned long CAM_BAUD = 115200;
const unsigned long CAM_ALIVE_MS = 5000;   // cam=1 in STAT if Cam A spoke this recently
String camIn;
unsigned long lastCamRx = 0;
unsigned long camRxBytes = 0;   // debug: bytes received from Cam A
uint8_t camRxLast[24]; uint8_t camRxLastN = 0;   // debug: the last bytes received
bool fromCam = false;      // the line being handled came from Cam A
bool camOnly = false;      // send emit() output to Cam A only (its own "p" polls)
const uint16_t CAM_TX_SIZE = 2048;
char camTx[CAM_TX_SIZE];
volatile uint16_t camTxHead = 0, camTxTail = 0;   // head = next write, tail = next send

void camTxPut(const String& s) {
  if (!USE_CAM_LINK) return;
  for (unsigned int i = 0; i < s.length(); i++) {
    uint16_t next = (camTxHead + 1) % CAM_TX_SIZE;
    if (next == camTxTail) return;               // full: drop the rest of this line
    camTx[camTxHead] = s[i];
    camTxHead = next;
  }
}
inline bool camTxPending() { return camTxHead != camTxTail; }
inline void camTxSendOne() {
  if (!camTxPending()) return;
  camSerial.write((uint8_t)camTx[camTxTail]);
  camTxTail = (camTxTail + 1) % CAM_TX_SIZE;
}
void camTxSendAll() { while (camTxPending()) camTxSendOne(); }
inline bool camAlive() { return lastCamRx != 0 && millis() - lastCamRx < CAM_ALIVE_MS; }

// Waits until a step period is over. Sends one byte to Cam A while waiting
// if there is clearly time for it (one byte takes ~87 us at 115200 baud).
inline void waitStep(unsigned long t0, unsigned long periodUs) {
  if (camTxPending() && micros() - t0 + 150 < periodUs) camTxSendOne();
  while (micros() - t0 < periodUs) { }
}

// =================================================
// Stepper
// =================================================
void enableDriver(bool on) {
  digitalWrite(PIN_EN, on ? LOW : HIGH);
  driverEnabled = on;
  if (!on) homed = false;   // a free motor can be pushed: position no longer trusted
}

inline void stepPulse() {
  digitalWrite(PIN_STEP, HIGH);
  delayMicroseconds(2);
  digitalWrite(PIN_STEP, LOW);
}

void serviceBackground();
void printStatus();
void emit(const String& line);

bool readLimitPin(uint8_t pin) {
  bool high = digitalRead(pin) == HIGH;
  return LIMIT_ACTIVE_LOW ? !high : high;
}

// Debounces both switches. On a change: sends "LIMIT L=x R=y", plus a
// STAT line when no move is running (STAT tells the GUI a command ended).
void updateLimits() {
  unsigned long now = millis();
  bool l = readLimitPin(PIN_LIM_L), r = readLimitPin(PIN_LIM_R);
  if (l != rawL) { rawL = l; rawLChanged = now; }
  if (r != rawR) { rawR = r; rawRChanged = now; }
  bool changed = false;
  if (rawL != limL && now - rawLChanged >= LIMIT_DEBOUNCE_MS) { limL = rawL; changed = true; }
  if (rawR != limR && now - rawRChanged >= LIMIT_DEBOUNCE_MS) { limR = rawR; changed = true; }
  if (changed) {
    emit("LIMIT L=" + String(limL ? 1 : 0) + " R=" + String(limR ? 1 : 0));
    if (!inMove && !homing) printStatus();
  }
}

// Limit guard for ordinary moves: true if the switch on the side we are
// heading toward is pressed. Needs 3 reads in a row so one noise spike
// can't stop a move.
// forward = positive steps. Positive steps move RIGHT when LEFT_IS_NEGATIVE.
bool towardLeftOf(bool forward) { return forward != LEFT_IS_NEGATIVE; }
bool headingIntoLimit(bool forward) {
  bool towardLeft = towardLeftOf(forward);
  return readLimitPin(towardLeft ? PIN_LIM_L : PIN_LIM_R);
}
const char* sideName(bool forward) {
  return towardLeftOf(forward) ? "left" : "right";
}

// Blocking move with a trapezoidal speed profile. A "!" received during
// the move shortens it so the carriage decelerates to a stop.
void moveSteps(long steps) {
  if (steps == 0) return;
  bool forward = steps > 0;
  if (headingIntoLimit(forward)) {
    emit(String("LIMIT STOP: ") + sideName(forward) + " switch is pressed, won't move further " + sideName(forward));
    return;
  }
  if (!driverEnabled) enableDriver(true);

  digitalWrite(PIN_DIR, (forward ^ INVERT_DIR) ? HIGH : LOW);
  delayMicroseconds(5);

  long total = labs(steps);
  stopRequested = false;
  inMove = true;
  uint8_t limHits = 0;

  for (long i = 0; i < total; i++) {
    if (headingIntoLimit(forward)) {
      if (++limHits >= 3) { emit(String("LIMIT STOP: hit the ") + sideName(forward) + " switch"); break; }
    } else limHits = 0;

    float vAccel = sqrt(2.0 * acceleration * (i + 1));
    float vDecel = sqrt(2.0 * acceleration * (total - i));
    float v = min(maxSpeed, min(vAccel, vDecel));
    if (v < MIN_SPEED) v = MIN_SPEED;

    unsigned long periodUs = (unsigned long)(1000000.0 / v);
    unsigned long t0 = micros();

    stepPulse();
    currentPos += forward ? 1 : -1;

    if ((i & 63) == 0) {
      serviceBackground();
      if (stopRequested) {
        long stopSteps = (long)(v * v / (2.0 * acceleration));
        if (i + 1 + stopSteps < total) total = i + 1 + stopSteps;
        stopRequested = false;
      }
    }

    waitStep(t0, periodUs);
  }
  inMove = false;
}

// Spins forever (test mode) until "!" arrives: ramps up to maxSpeed at the
// set acceleration, holds that speed, then ramps down when stopped.
// Speed ramp per step: v^2 = v_prev^2 +/- 2 * acceleration.
void spinContinuous(bool forward) {
  if (headingIntoLimit(forward)) {
    emit(String("LIMIT STOP: ") + sideName(forward) + " switch is pressed, won't move further " + sideName(forward));
    return;
  }
  if (!driverEnabled) enableDriver(true);
  digitalWrite(PIN_DIR, (forward ^ INVERT_DIR) ? HIGH : LOW);
  delayMicroseconds(5);

  stopRequested = false;
  inMove = true;
  bool stopping = false;
  float v = MIN_SPEED;
  uint8_t limHits = 0;

  for (unsigned long i = 0; ; i++) {
    if (headingIntoLimit(forward)) {
      if (++limHits >= 3) { emit(String("LIMIT STOP: hit the ") + sideName(forward) + " switch"); break; }
    } else limHits = 0;

    unsigned long periodUs = (unsigned long)(1000000.0 / v);
    unsigned long t0 = micros();

    stepPulse();
    currentPos += forward ? 1 : -1;

    if (stopping) {
      float v2 = v * v - 2.0 * acceleration;
      if (v2 <= MIN_SPEED * MIN_SPEED) break;       // slowed right down: done
      v = sqrt(v2);
    } else if (v < maxSpeed) {
      v = min(maxSpeed, (float)sqrt(v * v + 2.0 * acceleration));
    }

    if ((i & 63) == 0) {
      serviceBackground();
      if (stopRequested) { stopping = true; stopRequested = false; }
    }

    waitStep(t0, periodUs);
  }
  inMove = false;
}

// Runs toward one limit switch at constant speed (short ramp up) until that
// switch closes. Returns 1 = hit the wanted switch, -1 = the OTHER switch
// closed (wrong direction or wiring), -2 = stopped with '!', -3 = gave up
// after maxSteps. Switches are read raw every step so it stops at once.
int seekLimit(bool towardLeft, float speed, long maxSteps) {
  if (!driverEnabled) enableDriver(true);
  bool forward = (towardLeft == !LEFT_IS_NEGATIVE);   // forward = positive steps
  digitalWrite(PIN_DIR, (forward ^ INVERT_DIR) ? HIGH : LOW);
  delayMicroseconds(5);
  uint8_t want = towardLeft ? PIN_LIM_L : PIN_LIM_R;
  uint8_t other = towardLeft ? PIN_LIM_R : PIN_LIM_L;
  stopRequested = false;
  inMove = true;
  int result = -3;
  float v = MIN_SPEED;
  // Starting ON the other switch (e.g. L/R test from the left end) is fine:
  // only count the other switch once it has been released and closes again.
  bool otherArmed = !readLimitPin(other);
  for (long i = 0; i < maxSteps; i++) {
    if (readLimitPin(want)) { result = 1; break; }
    if (readLimitPin(other)) { if (otherArmed) { result = -1; break; } }
    else otherArmed = true;
    unsigned long periodUs = (unsigned long)(1000000.0 / v);
    unsigned long t0 = micros();
    stepPulse();
    currentPos += forward ? 1 : -1;
    if (v < speed) v = min(speed, (float)sqrt(v * v + 2.0 * acceleration));
    if ((i & 63) == 0) {
      serviceBackground();
      if (stopRequested) { stopRequested = false; result = -2; break; }
    }
    waitStep(t0, periodUs);
  }
  inMove = false;
  // Sync the debounced state with what stopped us, so STAT shows it at once.
  limL = rawL = readLimitPin(PIN_LIM_L); rawLChanged = millis();
  limR = rawR = readLimitPin(PIN_LIM_R); rawRChanged = millis();
  return result;
}

const char* seekError(int r) {
  return r == -1 ? "the OTHER limit switch closed: direction or switch wiring is swapped"
       : r == -2 ? "stopped"
       : "no switch within 3.4 m";
}

// Full homing on one side: (back off if already on the switch), fast
// approach, back off 5 mm, slow approach. Left side sets position 0.
bool homeSideInner(bool left);
bool homeSide(bool left) { homing = true; bool ok = homeSideInner(left); homing = false; return ok; }

// L/R test: touch the right switch, then home left. Reports the travel
// between the two switches.
void limitTest() {
  homing = true;
  if (homeSideInner(false)) {
    long rightPos = currentPos;
    if (homeSideInner(true))
      emit("TEST done: travel between switches = " + String(rightPos - leftTouchPos) + " steps (" + String((rightPos - leftTouchPos) / 80.0, 1) + " mm)");
  }
  homing = false;
}

bool homeSideInner(bool left) {
  const char* name = left ? "left" : "right";
  uint8_t pin = left ? PIN_LIM_L : PIN_LIM_R;
  if (left) homed = false;                    // until this homing succeeds
  long away = (left == LEFT_IS_NEGATIVE) ? 1 : -1;   // sign of a step away from this switch

  if (readLimitPin(pin)) {                    // already pressed: move off it first
    float sv = maxSpeed; maxSpeed = HOME_SLOW_SPS;
    moveSteps(away * HOME_BACKOFF * 2);
    maxSpeed = sv;
    if (readLimitPin(pin)) { emit(String("ERR home ") + name + ": switch still pressed after backing off 10 mm"); return false; }
  }
  int r = seekLimit(left, HOME_FAST_SPS, HOME_MAX_STEPS);
  if (r != 1) { emit(String("ERR home ") + name + ": " + seekError(r)); return false; }

  float sv = maxSpeed; maxSpeed = HOME_FAST_SPS;
  moveSteps(away * HOME_BACKOFF);
  maxSpeed = sv;

  r = seekLimit(left, HOME_SLOW_SPS, HOME_BACKOFF * 2);
  if (r != 1) { emit(String("ERR home ") + name + ": " + seekError(r)); return false; }

  if (left) { leftTouchPos = currentPos; currentPos = 0; homed = true; emit("HOME left done: position set to 0"); }
  else      emit("HOME right done: pos=" + String(currentPos) + " steps");
  return true;
}

void runDemoCycle() {
  float savedV = maxSpeed, savedA = acceleration;
  maxSpeed = 4800; acceleration = 6000;
  moveSteps(3 * STEPS_PER_REV);
  if (demoLoop) {
    delay(300);
    maxSpeed = 800; acceleration = 1500;
    moveSteps(-3 * STEPS_PER_REV);
    delay(300);
  }
  maxSpeed = savedV; acceleration = savedA;
}

// =================================================
// Servo
// =================================================
void servoWriteAngle(float a) {
  int us = servoMinUs + (int)((servoMaxUs - servoMinUs) * a / 180.0 + 0.5);
  servoPwm.pulsewidth_us(us);
}

void servoRelease() {
  servoPwm.pulsewidth_us(0);   // no pulses -> servo stops driving (limp)
  servoHolding = false;
  servoSweep = false;
}

void servoHold() {
  servoHolding = true;
  servoWriteAngle(servoPos);
}

// Moves servoPos toward servoTarget at servoSpeed. Runs every 10 ms from
// servoTicker (interrupt context: no Serial, no String, no delay here).
// PwmOut::pulsewidth_us is safe to call from an interrupt.
void servoTick() {
  if (!servoHolding) return;
  float pos = servoPos, target = servoTarget;
  if (servoSweep && fabsf(pos - target) < 0.01f) {
    target = (target >= 90) ? 0 : 180;
    servoTarget = target;
  }
  if (pos == target) return;
  if (servoSpeed <= 0) {
    pos = target;
  } else {
    float stepDeg = servoSpeed * SERVO_TICK_S;
    float diff = target - pos;
    if (fabsf(diff) <= stepDeg) pos = target;
    else pos += (diff > 0 ? stepDeg : -stepDeg);
  }
  servoPos = pos;
  servoWriteAngle(pos);
}

// Kept so older call sites still compile; the Ticker does the work now.
inline void updateServo() { }

// =================================================
// Status / commands
// =================================================
#if ENABLE_BLE
// During a move, Bluetooth output waits in this queue and goes out one
// 20-byte chunk per background tick (every 20 ms), so a STAT line (about 200
// bytes = 10 radio writes) never holds up the step loop. Sending a whole line
// at once mid-move made the motor stutter (2026-12-17).
const uint16_t BLE_Q_SIZE = 1024;
char bleQ[BLE_Q_SIZE];
uint16_t bleQHead = 0, bleQTail = 0;
void bleQPut(const String& s) {
  // Whole lines only: if the line doesn't fit, drop all of it. (Until
  // 2026-12-17 it kept the start and dropped the rest, so a cut STAT ran into
  // the next line and the page read old or wrong values, e.g. "still moving".)
  uint16_t used = (bleQHead + BLE_Q_SIZE - bleQTail) % BLE_Q_SIZE;
  if (s.length() >= (unsigned int)(BLE_Q_SIZE - 1 - used)) return;
  for (unsigned int i = 0; i < s.length(); i++) {
    bleQ[bleQHead] = s[i];
    bleQHead = (bleQHead + 1) % BLE_Q_SIZE;
  }
}
// Sends up to one 20-byte chunk; keeps it queued if the radio is busy.
void bleQSendOne() {
  if (bleQHead == bleQTail) return;
  if (!(bleOk && BLE.connected() && txChar.subscribed())) { bleQTail = bleQHead; return; }
  uint8_t chunk[20];
  uint16_t t = bleQTail;
  unsigned int n = 0;
  while (n < 20 && t != bleQHead) { chunk[n++] = (uint8_t)bleQ[t]; t = (t + 1) % BLE_Q_SIZE; }
  if (txChar.writeValue(chunk, n)) bleQTail = t;
}
#endif

// Sends one line to USB serial and, if a Bluetooth client is listening, over BLE.
void emit(const String& line) {
  camTxPut(line + "\n");
  if (!inMove && !homing) camTxSendAll();   // idle: send now (during a move waitStep sends it)
  if (camOnly) return;   // Cam A's status polls (every 0.5-2 s) don't flood USB / Bluetooth
  // USB: only when a program has the port open. With nobody reading, the USB
  // buffer fills and println() blocks, which stuttered the motor mid-move.
  if (Serial) Serial.println(line);
#if ENABLE_BLE
  if ((inMove || homing) && bleOk && BLE.connected() && txChar.subscribed()) {
    bleQPut(line + "\n");                       // sent between steps, see bleQSendOne()
  } else if (bleOk && BLE.connected() && txChar.subscribed()) {
    unsigned long tq = millis();                 // anything left from the move goes first
    while (bleQHead != bleQTail && millis() - tq < 200) { bleQSendOne(); BLE.poll(); }
    // Still some left (the radio was slow): drop it rather than let old lines
    // and this one go out mixed together. Whole lines were queued, so the page
    // just misses a few old ones.
    if (bleQHead != bleQTail) {
      // Cut at the last line end already sent, so no half line goes out.
      bleQTail = bleQHead;
      txChar.writeValue((const uint8_t*)"\n", 1);   // close any half-sent line
    }
    String s = line + "\n";
    // writeValue() returns 0 when the radio's send buffers are full; the
    // chunk is then lost (that garbled console lines). When idle, wait and
    // retry (up to 50 ms a chunk). During a move, don't wait: the motor
    // would stutter and could stall.
    bool canWait = !inMove && !homing;
    for (unsigned int i = 0; i < s.length(); i += 20) {
      unsigned int n = s.length() - i;
      if (n > 20) n = 20;
      unsigned long t0 = millis();
      while (!txChar.writeValue((const uint8_t*)s.c_str() + i, n)) {
        if (!canWait || millis() - t0 > 50 || !BLE.connected()) break;
        BLE.poll();
      }
    }
  }
#endif
}

bool bleConnected() {
#if ENABLE_BLE
  return bleOk && BLE.connected();
#else
  return false;
#endif
}

void printStatus() {
  String s = "STAT pos=" + String(currentPos);
  s += " vmax="  + String(maxSpeed, 0);
  s += " acc="   + String(acceleration, 0);
  s += " en="    + String(driverEnabled ? 1 : 0);
  s += " loop="  + String(demoLoop ? 1 : 0);
  s += " sa="    + String(servoPos, 1);
  s += " st="    + String(servoTarget, 1);
  s += " shome=" + String(servoHome);
  s += " hold="  + String(servoHolding ? 1 : 0);
  s += " sw="    + String(servoSweep ? 1 : 0);
  s += " sv="    + String((long)(servoSpeed + 0.5));   // String(0.0f, 0) gives " 0" on mbed
  s += " smin="  + String(servoMinUs);
  s += " smax="  + String(servoMaxUs);
  s += " ble="   + String(bleConnected() ? 1 : 0);
  s += " limL="  + String(limL ? 1 : 0);
  s += " limR="  + String(limR ? 1 : 0);
  s += " mv="    + String((inMove || homing) ? 1 : 0);   // 1 = carriage move/homing running
  s += " homed=" + String(homed ? 1 : 0);
  s += " cam="   + String(camAlive() ? 1 : 0);
  emit(s);
}

void printHelp() {
  emit("Carriage: m <steps>, g <pos>, r <revs>, c [-1] (spin until !), z, v <sps>, a <sps2>, e, d, l, hl, hr, ht, !");
  emit("Arm: s <deg>, sv <deg/s>, sh [deg], sg, son, soff, sw, su <us>, smin <us>, smax <us>");
  emit("p = status, ? = help, cd = what arrived from Cam A (debug)");
}

void handleLine(String line) {
  line.trim();
  if (line.length() == 0) return;

  int sp = line.indexOf(' ');
  String cmd = (sp < 0) ? line : line.substring(0, sp);
  String arg = (sp < 0) ? String("") : line.substring(sp + 1);
  cmd.toLowerCase();
  arg.trim();
  bool hasArg = arg.length() > 0;

  // --- general ---
  if (cmd == "!") {
    demoLoop = false;
    servoSweep = false;
    servoTarget = servoPos;               // freeze the arm where it is
  }
  else if (cmd == "p") { camOnly = fromCam; printStatus(); camOnly = false; return; }
  else if (cmd == "?" || cmd == "help") { printHelp(); return; }
  else if (cmd == "cd") {   // debug: what has arrived from Cam A (raw bytes, hex)
    String h = "CAMDBG bytes=" + String(camRxBytes) + " buf=" + String(camIn.length()) + " last:";
    for (uint8_t i = 0; i < camRxLastN; i++) { h += ' '; if (camRxLast[i] < 16) h += '0'; h += String(camRxLast[i], HEX); }
    emit(h);
    return;
  }

  // --- carriage ---
  else if (cmd == "m") moveSteps(arg.toInt());
  else if (cmd == "g") moveSteps(arg.toInt() - currentPos);
  else if (cmd == "r") moveSteps((long)(arg.toFloat() * STEPS_PER_REV));
  else if (cmd == "c") spinContinuous(!(hasArg && arg.toInt() < 0));
  else if (cmd == "z") { currentPos = 0; homed = true; }
  else if (cmd == "v") { if (arg.toFloat() > 0) maxSpeed = arg.toFloat(); }
  else if (cmd == "a") { if (arg.toFloat() > 0) acceleration = arg.toFloat(); }
  else if (cmd == "e") enableDriver(true);
  else if (cmd == "d") enableDriver(false);
  else if (cmd == "l") demoLoop = !demoLoop;
  else if (cmd == "hl") homeSide(true);
  else if (cmd == "hr") homeSide(false);
  else if (cmd == "ht") limitTest();

  // --- arm ---
  else if (cmd == "s" && hasArg) {
    servoSweep = false;
    servoTarget = constrain(arg.toFloat(), 0.0, 180.0);
    if (!servoHolding) {
      // Relaxed: the arm is (by the user's word) already at this angle, so
      // start holding right there instead of slewing from the stale angle.
      servoPos = servoTarget;
      servoHold();
    }
  }
  else if (cmd == "sv")   servoSpeed = max(0.0f, arg.toFloat());
  else if (cmd == "sh")   servoHome = hasArg ? constrain(arg.toInt(), 0, 180) : (int)(servoPos + 0.5);
  else if (cmd == "sg")   { servoSweep = false; servoTarget = servoHome; if (!servoHolding) servoHold(); }
  else if (cmd == "son")  servoHold();
  else if (cmd == "soff") servoRelease();
  else if (cmd == "sw")   { servoSweep = !servoSweep; if (servoSweep) { if (!servoHolding) servoHold(); servoTarget = (servoPos >= 90) ? 0 : 180; } else servoTarget = servoPos; }
  else if (cmd == "su" && hasArg) {
    int us = constrain(arg.toInt(), 400, 2700);
    servoSweep = false;
    servoPos = servoTarget = (us - servoMinUs) * 180.0 / (servoMaxUs - servoMinUs);
    servoHolding = true;
    servoPwm.pulsewidth_us(us);
  }
  else if (cmd == "smin") { servoMinUs = constrain(arg.toInt(), 400, 1500); if (servoHolding) servoWriteAngle(servoPos); }
  else if (cmd == "smax") { servoMaxUs = constrain(arg.toInt(), 1500, 2700); if (servoHolding) servoWriteAngle(servoPos); }

  else {
    emit("ERR unknown command: " + line);
    return;
  }
  printStatus();
}

// Reads serial without blocking. During a move, a '!' anywhere in the
// incoming bytes stops it at once; everything else waits in inLine and runs
// after the move ends. (The old version only saw '!' if it was first in line,
// so a queued command could block STOP during a long or continuous move.)
// Arm commands (s...) and status (p) may run while the carriage moves;
// everything else waits for the move to end.
// Commands that move the carriage.
bool isMotionLine(const String& line) {
  String t = line; t.trim(); t.toLowerCase();
  int sp = t.indexOf(' ');
  String c = sp < 0 ? t : t.substring(0, sp);
  return c == "m" || c == "g" || c == "r" || c == "c" || c == "hl" || c == "hr" || c == "ht";
}

// The waiting lines minus any motion commands.
String withoutMotionLines(const String& lines) {
  String out;
  int start = 0, nl;
  while ((nl = lines.indexOf('\n', start)) >= 0) {
    String l = lines.substring(start, nl);
    start = nl + 1;
    if (!isMotionLine(l)) out += l + "\n";
  }
  return out;
}

bool runsDuringMove(const String& line) {
  String t = line; t.trim(); t.toLowerCase();
  return t.length() > 0 && (t[0] == 's' || t == "p");
}

// Runs complete lines from buf. While moving, only arm/status lines run
// (taken out of the queue); other lines keep their order for later.
void processLines(String& buf, bool moving) {
  if (buf.indexOf('\n') < 0) return;      // nothing complete yet (the usual case)
  String keep;
  int nl;
  while ((nl = buf.indexOf('\n')) >= 0) {
    String line = buf.substring(0, nl);
    // Take the line out BEFORE running it: a move started by handleLine()
    // reads this same buffer for new input, and must not see this line again
    // (it would count as a newer motion command and stop its own move).
    buf = buf.substring(nl + 1);
    if (moving && line == "!") {          // stop sent as a whole line (Cam A)
      stopRequested = true;
      demoLoop = false;
      servoSweep = false;
      servoTarget = servoPos;
      continue;
    }
    if (!moving || runsDuringMove(line)) handleLine(line);
    else if (isMotionLine(line)) {
      // Newest motion command wins (2026-12-17): stop the current move and
      // drop any older motion commands still waiting; this one runs next.
      stopRequested = true;
      keep = withoutMotionLines(keep) + line + "\n";
    }
    else keep += line + "\n";
  }
  buf = keep + buf;
}

// Adds one received character to a line buffer. If 256 characters pile up
// with no newline (noise, e.g. while Cam A boots or wires are swapped), that
// junk is thrown away. (Before 2026-12-17 new characters were dropped
// instead, newlines included, so a full buffer stopped all commands from that
// input until the Nano was restarted.)
void addToLine(String& buf, char c) {
  if (buf.length() >= 256 && buf.indexOf('\n') < 0) buf = "";
  if (buf.length() < 512) buf += c;
}

// Reads one byte stream (USB or Cam A) into its own line buffer.
void readStream(Stream& in, String& buf, bool moving) {
  while (in.available()) {
    char c = in.read();
    if (fromCam) {
      camRxBytes++;
      if (camRxLastN < sizeof(camRxLast)) camRxLast[camRxLastN++] = (uint8_t)c;
      else { memmove(camRxLast, camRxLast + 1, sizeof(camRxLast) - 1); camRxLast[sizeof(camRxLast) - 1] = (uint8_t)c; }
    }
    if (c == '\r') continue;
    // A lone '!' byte stops a move at once: from USB (and Bluetooth, below).
    // NOT from Cam A's wire: when that link is broken or loose, motor noise
    // on the floating RX pin makes random bytes, and a stray '!' among them
    // stopped moves a few seconds in (2026-12-17). Cam A always sends "!" as
    // a whole line, which processLines() acts on during a move.
    if (moving && c == '!' && !fromCam) {
      stopRequested = true;
      demoLoop = false;
      servoSweep = false;
      servoTarget = servoPos;
      continue;
    }
    addToLine(buf, c);
  }
  processLines(buf, moving);
}

void readSerial(bool moving) {
  readStream(Serial, inLine, moving);
#if USE_CAM_LINK
  if (camSerial.available()) lastCamRx = millis();
  fromCam = true;
  readStream(camSerial, camIn, moving);
  fromCam = false;
#endif
}

// Same as readSerial, for Bluetooth. During a move only '!' is acted on;
// everything else waits in bleIn until the move ends.
void pollBle(bool moving) {
#if ENABLE_BLE
  if (!bleOk) return;
  BLE.poll();
  if (bleRaw.length()) {
    String raw = bleRaw;
    bleRaw = "";
    for (unsigned int i = 0; i < raw.length(); i++) {
      char c = raw[i];
      if (moving && c == '!') {
        stopRequested = true;
        demoLoop = false;
        servoSweep = false;
        servoTarget = servoPos;
      }
      if (c == '\r') continue;
      addToLine(bleIn, c);
    }
  }
  processLines(bleIn, moving);
#endif
}

void serviceBackground() {
  camTxSendOne();
  updateServo();
  updateLimits();
  readSerial(true);
#if ENABLE_BLE
  if (millis() - lastBlePoll >= 20) {   // BLE.poll() is slower; don't do it every step
    lastBlePoll = millis();
    pollBle(true);
    bleQSendOne();
  }
#endif
}

// =================================================
void setup() {
  pinMode(PIN_STEP, OUTPUT);
  pinMode(PIN_DIR,  OUTPUT);
  pinMode(PIN_EN,   OUTPUT);
  pinMode(PIN_LIM_L, INPUT_PULLUP);
  pinMode(PIN_LIM_R, INPUT_PULLUP);
  delay(2);
  limL = rawL = readLimitPin(PIN_LIM_L);
  limR = rawR = readLimitPin(PIN_LIM_R);
  digitalWrite(PIN_STEP, LOW);
  enableDriver(true);

  servoPwm.period_ms(20);         // 50 Hz servo frame
  servoHold();                    // arm goes to SERVO_HOME_DEFAULT
  servoTicker.attach(servoTick, std::chrono::milliseconds(10));

  Serial.begin(115200);
#if USE_CAM_LINK
  camSerial.begin(CAM_BAUD);      // Cam A link on D11 (TX) / D12 (RX)
#endif

#if ENABLE_BLE
  if (BLE.begin()) {
    BLE.setLocalName("VCarriage");
    BLE.setDeviceName("VCarriage");
    BLE.setAdvertisedService(uartService);
    rxChar.setEventHandler(BLEWritten, onRxWritten);
    uartService.addCharacteristic(rxChar);
    uartService.addCharacteristic(txChar);
    BLE.addService(uartService);
    BLE.advertise();
    bleOk = true;
  }
#endif

  unsigned long t0 = millis();
  while (!Serial && millis() - t0 < 3000) { updateServo(); pollBle(false); }

#if ENABLE_BLE
  emit(bleOk ? "VCarriage control ready (USB + Bluetooth \"VCarriage\"). ? for help."
             : "VCarriage control ready (USB only - Bluetooth failed to start). ? for help.");
#else
  emit("VCarriage control ready (USB). ? for help.");
#endif
  printStatus();
}

void loop() {
  camTxSendAll();
  readSerial(false);
  pollBle(false);
#if ENABLE_BLE
  bleQSendOne();                  // leftovers queued during a move
#endif
  updateServo();
  updateLimits();
  if (demoLoop) { runDemoCycle(); printStatus(); }
}
