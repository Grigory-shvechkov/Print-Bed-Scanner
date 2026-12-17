// Carriage (A4988 stepper on a GT2 belt) and arm (MG996R servo) control for
// the Nano 33 BLE. Ported from VCarriageControl.ino; the commands and the
// "STAT ..." status line are unchanged, so the VCarriage Control web page
// (USB connection) works with this firmware as before.
#pragma once
#include <Arduino.h>

void carriageSetup();
void carriageLoop();                     // call every loop(): servo slewing, demo loop
bool carriageHandleLine(String line);    // true if it was a carriage/arm command
void carriageStop();                     // "!" arrived while a move was running
void carriagePrintHelp();

// Provided by main.cpp.
void carriageBeforeMove();               // called once just before a move starts
void carriageBackground();               // called every 64 steps while a move runs
