#pragma once

#include <Arduino.h>
#include "sensors.h"

// Rider-controlled standby: double-tap the button to put the helmet down,
// press it at all to bring it back.
//
// This is the third power tier and the only one a rider asks for by hand.
// power_state.h's idle tier is automatic, invisible, and deliberately keeps
// detecting crashes. Standby is the opposite on all three counts - it is asked
// for, it is announced out loud, and it STOPS DETECTING. Everything about the
// design follows from that last fact:
//
//   Two taps to enter, because switching protection off should take something
//   a pocket, a knock or a jacket sleeve cannot do by accident.
//
//   Any press at all to leave, because the moment a rider most wants the
//   device back is the moment they are least able to perform a gesture. A
//   wake must never have a failure mode.
//
//   Stillness required to enter (STANDBY_MIN_STILL_MS), because nobody means
//   to disable crash detection while actually riding.
//
//   Said out loud on both transitions, because a helmet that has silently
//   stopped protecting its rider is worse than one that never protected them:
//   the rider is relying on it.
//
// The ESP32 stays awake throughout. See STEP 5 in deployment.h for the costing
// of the alternative - on a DevKit board deep sleep is the wrong lever, and
// the radios are where the current is.
//
// WHAT STANDBY DOES NOT STOP, and must not: modemDrainUrcs() and the dev
// console. The URC drain is a hard requirement - if nothing reads the modem's
// unsolicited lines the UART buffer fills and the modem is unreachable the
// next time it matters, which is exactly the failure that cost 2026-12-14.
// The console is how a bench operator gets a confused device back.

void standbyInit();

// Call once per loop, after the motion sample is read, with this iteration's
// button reading. Owns the double-tap detector and both transitions.
//
// The button value is passed in rather than read here because buttonIsDown()
// also services the simulated-press timers, and the firmware is clearer when
// exactly one caller per iteration does that.
void standbyTick(bool buttonDown, const MotionReading &motion);

bool inStandby();

// Drive the transitions without the gesture - for the dev console's STANDBY
// command, and for anything later that wants to park the device from the app.
//
// standbyEnter() can REFUSE, and returns whether it actually entered. It
// refuses a device that is moving. It explains either way.
bool standbyEnter(const char *reason);
void standbyExit(const char *reason);
