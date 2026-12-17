// Carriage (stepper) and arm (servo) control. Ported from VCarriageControl.ino.
//
// Pins (hand-made PCB, 2026-12-06):
//   D2 -> A4988 EN (active LOW)   D3 -> A4988 STEP   D4 -> A4988 DIR
//   D5 -> MG996R signal (orange)
// A4988: MS1-3 tied to VDD (1/16 microstepping), RESET jumpered to SLEEP,
//        VDD from the Nano's 3V3, VMOT from 12 V.
// Servo: powered from the 5.5 V buck (NOT the Nano), GND shared. It uses the
//        nRF52 hardware PWM (mbed::PwmOut); the Servo library's
//        software-timed pulses made the MG996R twitch on this board.
// Drive: GT2 belt + 20T pulley = 40 mm/rev = 3200 steps/rev -> 80 steps/mm.
//
// Commands (Serial Monitor or the web page, 115200 baud, one per line). Each
// one answers with a "STAT ..." line, which the web page reads.
//   Carriage:
//     c [-1]        spin continuously (test) until "!"; c -1 = reverse
//     m <steps>     move relative          g <pos>     go to absolute step position
//     r <revs>      move relative revs     z           set current position = 0 (home)
//     v <sps>       max speed, steps/s     a <sps2>    acceleration, steps/s^2
//     e / d         enable / disable driver
//     l             toggle demo loop (3 revs fast fwd, 3 revs slow back)
//     !             STOP: decelerates any move in progress, stops sweep/loop
//   Arm:
//     s <deg>       go to angle 0-180 (at the slew speed below)
//     sv <deg/s>    slew speed, 0 = instant
//     sh [deg]      set home angle (no arg = current angle)
//     sg            go to home angle
//     son / soff    hold / release (release = limp, the arm will drop!)
//     sw            toggle slow sweep 0 <-> 180
//     su <us>       raw pulse width (calibration)
//     smin <us>     pulse width for 0 deg   (default 450, calibrated)
//     smax <us>     pulse width for 180 deg (default 2325, calibrated)
//   p               print the STAT line

#include "carriage.h"
#include "mbed.h"

// ---------------- Pins ----------------
const uint8_t PIN_EN    = 2;
const uint8_t PIN_STEP  = 3;
const uint8_t PIN_DIR   = 4;
const uint8_t PIN_SERVO = 5;

// ---------------- Stepper config ----------------
const uint16_t FULL_STEPS_PER_REV = 200;   // MOONS MS17HD2P4100, 1.8 deg
const uint8_t  MICROSTEPS         = 16;    // MS1-3 hard-wired to VDD
const bool     INVERT_DIR         = false; // flip if the carriage runs backwards
const long     STEPS_PER_REV      = (long)FULL_STEPS_PER_REV * MICROSTEPS;
const float    MIN_SPEED          = 50.0;  // steps/s at start/end of a move

static float maxSpeed     = 2000.0;   // steps/s   (80 steps/mm -> 25 mm/s)
static float acceleration = 4000.0;   // steps/s^2

static long currentPos    = 0;
static bool driverEnabled = false;
static bool stopRequested = false;
static bool demoLoop      = false;

// ---------------- Servo config ----------------
const int SERVO_HOME_DEFAULT = 90;   // angle the arm goes to at power-up

static mbed::PwmOut servoPwm(digitalPinToPinName(PIN_SERVO));
static int   servoMinUs   = 450;    // calibrated 2026-12-16 (true 0 deg)
static int   servoMaxUs   = 2325;   // calibrated 2026-12-16 (true 180 deg)
static int   servoHome    = SERVO_HOME_DEFAULT;
static float servoPos     = SERVO_HOME_DEFAULT;  // angle currently commanded to the servo
static float servoTarget  = SERVO_HOME_DEFAULT;  // where it is slewing to
static float servoSpeed   = 60.0;                // deg/s, 0 = instant
static bool  servoHolding = false;
static bool  servoSweep   = false;
static unsigned long lastServoUpdate = 0;

static void updateServo();

static void serviceBackground() {
  updateServo();
  carriageBackground();
}

// =================================================
// Stepper
// =================================================
static void enableDriver(bool on) {
  digitalWrite(PIN_EN, on ? LOW : HIGH);
  driverEnabled = on;
}

static inline void stepPulse() {
  digitalWrite(PIN_STEP, HIGH);
  delayMicroseconds(2);
  digitalWrite(PIN_STEP, LOW);
}

// Blocking move with a trapezoidal speed profile. A "!" received during
// the move shortens it so the carriage decelerates to a stop.
static void moveSteps(long steps) {
  if (steps == 0) return;
  carriageBeforeMove();
  if (!driverEnabled) enableDriver(true);

  bool forward = steps > 0;
  digitalWrite(PIN_DIR, (forward ^ INVERT_DIR) ? HIGH : LOW);
  delayMicroseconds(5);

  long total = labs(steps);
  stopRequested = false;

  for (long i = 0; i < total; i++) {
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

    while (micros() - t0 < periodUs) { }
  }
}

// Spins forever (test mode) until "!" arrives: ramps up to maxSpeed at the
// set acceleration, holds that speed, then ramps down when stopped.
// Speed ramp per step: v^2 = v_prev^2 +/- 2 * acceleration.
static void spinContinuous(bool forward) {
  carriageBeforeMove();
  if (!driverEnabled) enableDriver(true);
  digitalWrite(PIN_DIR, (forward ^ INVERT_DIR) ? HIGH : LOW);
  delayMicroseconds(5);

  stopRequested = false;
  bool stopping = false;
  float v = MIN_SPEED;

  for (unsigned long i = 0; ; i++) {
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

    while (micros() - t0 < periodUs) { }
  }
}

static void runDemoCycle() {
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
static void servoWriteAngle(float a) {
  int us = servoMinUs + (int)((servoMaxUs - servoMinUs) * a / 180.0 + 0.5);
  servoPwm.pulsewidth_us(us);
}

static void servoRelease() {
  servoPwm.pulsewidth_us(0);   // no pulses -> servo stops driving (limp)
  servoHolding = false;
  servoSweep = false;
}

static void servoHold() {
  servoHolding = true;
  servoWriteAngle(servoPos);
}

// Moves servoPos toward servoTarget at servoSpeed. Called often.
static void updateServo() {
  unsigned long now = millis();
  unsigned long dt = now - lastServoUpdate;
  if (dt < 10) return;
  lastServoUpdate = now;
  if (!servoHolding) return;

  if (servoSweep && fabs(servoPos - servoTarget) < 0.01) {
    servoTarget = (servoTarget >= 90) ? 0 : 180;
  }
  if (servoPos == servoTarget) return;

  if (servoSpeed <= 0) {
    servoPos = servoTarget;
  } else {
    float stepDeg = servoSpeed * dt / 1000.0;
    float diff = servoTarget - servoPos;
    if (fabs(diff) <= stepDeg) servoPos = servoTarget;
    else servoPos += (diff > 0 ? stepDeg : -stepDeg);
  }
  servoWriteAngle(servoPos);
}

// =================================================
// Status / commands
// =================================================
static void printStatus() {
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
  s += " sv="    + String(servoSpeed, 0);
  s += " smin="  + String(servoMinUs);
  s += " smax="  + String(servoMaxUs);
  Serial.println(s);
}

void carriagePrintHelp() {
  Serial.println("Carriage: m <steps>, g <pos>, r <revs>, c [-1] (spin until !), z, v <sps>, a <sps2>, e, d, l, !");
  Serial.println("Arm: s <deg>, sv <deg/s>, sh [deg], sg, son, soff, sw, su <us>, smin <us>, smax <us>");
  Serial.println("p = carriage/arm status line");
}

void carriageStop() {
  stopRequested = true;
  demoLoop = false;
  servoSweep = false;
  servoTarget = servoPos;   // freeze the arm where it is
}

bool carriageHandleLine(String line) {
  line.trim();
  if (line.length() == 0) return false;

  int sp = line.indexOf(' ');
  String cmd = (sp < 0) ? line : line.substring(0, sp);
  String arg = (sp < 0) ? String("") : line.substring(sp + 1);
  cmd.toLowerCase();
  arg.trim();
  bool hasArg = arg.length() > 0;

  // --- general ---
  if (cmd == "!") carriageStop();
  else if (cmd == "p") { }

  // --- carriage ---
  else if (cmd == "m") moveSteps(arg.toInt());
  else if (cmd == "g") moveSteps(arg.toInt() - currentPos);
  else if (cmd == "r") moveSteps((long)(arg.toFloat() * STEPS_PER_REV));
  else if (cmd == "c") spinContinuous(!(hasArg && arg.toInt() < 0));
  else if (cmd == "z") currentPos = 0;
  else if (cmd == "v") { if (arg.toFloat() > 0) maxSpeed = arg.toFloat(); }
  else if (cmd == "a") { if (arg.toFloat() > 0) acceleration = arg.toFloat(); }
  else if (cmd == "e") enableDriver(true);
  else if (cmd == "d") enableDriver(false);
  else if (cmd == "l") demoLoop = !demoLoop;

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

  else return false;   // not ours: main.cpp tries the light commands

  printStatus();
  return true;
}

// =================================================
void carriageSetup() {
  pinMode(PIN_STEP, OUTPUT);
  pinMode(PIN_DIR,  OUTPUT);
  pinMode(PIN_EN,   OUTPUT);
  digitalWrite(PIN_STEP, LOW);
  enableDriver(true);

  servoPwm.period_ms(20);         // 50 Hz servo frame
  servoHold();                    // arm goes to SERVO_HOME_DEFAULT
}

void carriageLoop() {
  updateServo();
  if (demoLoop) { runDemoCycle(); printStatus(); }
}
