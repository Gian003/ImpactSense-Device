#include "standby.h"
#include "config.h"
#include "audio.h"
#include "button.h"
#include "connectivity.h"
#include "crash_response.h"
#include "power_state.h"

#include <Arduino.h>
#include <WiFi.h>

static bool sInStandby = false;

// --- double-tap detector state ---------------------------------------------
// Edge-based on RELEASE, not on press. A press cannot be classified until it
// ends, because the thing that distinguishes a tap from the start of a manual
// SOS is how long it lasted.
static bool          sWasDown = false;
static unsigned long sPressStartedAt = 0;
static unsigned long sFirstTapReleasedAt = 0; // 0 = no tap waiting for a partner

// How many motion samples in a row came back substituted. See
// STANDBY_MOTION_BLIND_SAMPLES in config.h for why this is tracked.
static int sSubstitutedRun = 0;

// Taps are ignored until this deadline, 0 meaning "not set". Set on waking.
//
// Without it the gesture eats itself: a rider who does not know that waking
// takes only one press double-taps anyway, the first press wakes the device,
// and the second lands inside the tap window and puts it straight back to
// sleep. Usually the blocking wake swallows the second press by itself, but
// "usually" is not a safety property when the thing being toggled is crash
// detection. Compared with a signed difference so it survives the 49-day
// millis() wrap, the same way button.cpp's due() does.
static unsigned long sIgnoreTapsUntil = 0;

void standbyInit() {
  sInStandby = false;
  sWasDown = false;
  sPressStartedAt = 0;
  sFirstTapReleasedAt = 0;
  sSubstitutedRun = 0;
  sIgnoreTapsUntil = 0;
}

bool inStandby() {
  return sInStandby;
}

bool standbyEnter(const char *reason) {
  if (sInStandby) {
    return false;
  }

  const bool motionBlind = sSubstitutedRun >= STANDBY_MOTION_BLIND_SAMPLES;
  const unsigned long stillMs = stillForSeconds() * 1000UL;

  if (!motionBlind && stillMs < STANDBY_MIN_STILL_MS) {
    Serial.printf("\n[standby] REFUSED (%s): still for %lus, needs %lus.\n",
                  reason, stillMs / 1000, STANDBY_MIN_STILL_MS / 1000);
    Serial.println("  Standby switches crash detection off, so it is not entered");
    Serial.println("  on a device that is moving. Park it, wait, tap twice again.");
    return false;
  }

  Serial.printf("\n[standby] ENTERING (%s).\n", reason);

  if (motionBlind) {
    Serial.println("  Stillness could NOT be checked: the MPU has not returned a");
    Serial.println("  real sample in ~2 s. Entered anyway, and that is not a");
    Serial.println("  loosened safety rule - a device that cannot read the MPU is");
    Serial.println("  not detecting crashes in the first place, so standby takes");
    Serial.println("  nothing away from the rider. Fix the sensor; this line is");
    Serial.println("  how you find out it is still broken.");
  }

  Serial.println("  *** CRASH DETECTION IS NOW OFF. *** It stays off until the");
  Serial.println("  button is pressed. That is the point of the state and also");
  Serial.println("  its entire risk.");

  // Said BEFORE anything is switched off. An announcement that a device has
  // stopped protecting you is worth nothing if it arrives after the fact, and
  // the DFPlayer shares a 5 V rail with the radio that is about to change
  // state - so the clip is started while the rail is still what it was.
  audioPlay(TRACK_STANDBY);
  delay(600);

  // WiFi first: the bigger radio, and the one that comes back fastest, so it
  // is the cheapest thing to drop and the least missed.
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);

  // CFUN=0 parks the modem's radio while the module itself keeps answering on
  // the UART, so CFUN=1 brings it back with no power cycle and no baud
  // re-detection. The module's own sleep (AT+CSCLK) is deliberately NOT used:
  // it needs DTR, which is not wired on this build and is not on the CN101
  // header (G R T K U G S). Parking the radio is the deepest this hardware
  // goes under firmware control.
  if (CELLULAR_ENABLED) {
    modemRawCommand("AT+CFUN=0", 5000);
  }

  // Said plainly to the rest of the firmware: there is no transport. Anything
  // that checks activeClient before sending now correctly finds nothing,
  // rather than blocking on a radio that is off.
  currentNetwork = NET_NONE;
  activeClient = nullptr;

  if (IDLE_CPU_SCALING) {
    setCpuFrequencyMhz(IDLE_CPU_MHZ);
  }

  sInStandby = true;

  Serial.printf("  Done: CPU %u MHz, both radios down. Any press wakes it.\n",
                (unsigned) getCpuFrequencyMhz());
  return true;
}

void standbyExit(const char *reason) {
  if (!sInStandby) {
    return;
  }

  sInStandby = false;
  Serial.printf("\n[standby] WAKING (%s).\n", reason);

  // CPU back up first - everything below it talks to a UART, and the Arduino
  // core re-derives the dividers on this call.
  if (IDLE_CPU_SCALING) {
    setCpuFrequencyMhz(ACTIVE_CPU_MHZ);
  }

  // Explicit, even though the Arduino core's WiFi.begin() does call
  // enableSTA(true) for itself. standbyEnter() put the radio in WIFI_OFF, and
  // a wake path that depends on an undocumented side effect inside a library
  // call to undo that is not a wake path anyone should have to debug at 2 a.m.
  WiFi.mode(WIFI_STA);

  if (CELLULAR_ENABLED) {
    modemRawCommand("AT+CFUN=1", 10000);
  }

  // Synchronous on purpose, and it can cost several seconds. A rider who wakes
  // the helmet in order to raise an SOS should find the radios already back
  // when they do, rather than halfway up underneath the send.
  ensureConnectivity();

  // The press that woke the device must not also count toward a manual SOS.
  // Without this the arithmetic does it for you: ensureConnectivity() above
  // can burn more than MANUAL_SOS_HOLD_MS, so a thumb still resting on the
  // button when it returns is already "held for 3 seconds" and would fire an
  // SOS to a real person. The rider releases and holds again to mean it.
  resetManualSosHold();

  // Any tap arriving in the next window is treated as part of the gesture that
  // woke the device, not a fresh one. See sIgnoreTapsUntil.
  sFirstTapReleasedAt = 0;
  sIgnoreTapsUntil = millis() + STANDBY_TAP_WINDOW_MS;
  if (sIgnoreTapsUntil == 0) {
    sIgnoreTapsUntil = 1; // 0 is the "not set" sentinel
  }

  audioPlay(TRACK_STARTUP); // "ImpactSense is active. Ride safe."
  Serial.println("  Crash detection is back on.");
}

void standbyTick(bool buttonDown, const MotionReading &motion) {
  if (!STANDBY_ENABLED) {
    return;
  }

  if (motion.substituted) {
    if (sSubstitutedRun < STANDBY_MOTION_BLIND_SAMPLES) {
      sSubstitutedRun++;
    }
  } else {
    sSubstitutedRun = 0;
  }

  // ---- in standby: any press wakes, on the down edge -----------------------
  // No tap length, no rhythm, no window. See the header for why this half of
  // the gesture is deliberately not symmetric with the other.
  if (sInStandby) {
    if (buttonDown && !sWasDown) {
      sWasDown = true;
      standbyExit("button pressed");
      return;
    }
    sWasDown = buttonDown;
    return;
  }

  // ---- awake: two short taps inside the window -----------------------------

  // Just woke up. Track the button so edges stay coherent, but count nothing.
  if (sIgnoreTapsUntil != 0) {
    if ((long) (millis() - sIgnoreTapsUntil) < 0) {
      sWasDown = buttonDown;
      sFirstTapReleasedAt = 0;
      return;
    }
    sIgnoreTapsUntil = 0;
  }

  if (buttonDown && !sWasDown) {
    sPressStartedAt = millis();
    sWasDown = true;
    return;
  }

  if (!buttonDown && sWasDown) {
    sWasDown = false;
    const unsigned long heldMs = millis() - sPressStartedAt;

    // Too long to be a tap: a cancel press, or a manual SOS let go of early.
    // Either way it clears any waiting tap rather than counting as one, so a
    // hold can never contribute half a double-tap.
    if (heldMs > STANDBY_TAP_MAX_MS) {
      sFirstTapReleasedAt = 0;
      return;
    }

    if (sFirstTapReleasedAt != 0 &&
        (millis() - sFirstTapReleasedAt) <= STANDBY_TAP_WINDOW_MS) {
      sFirstTapReleasedAt = 0;
      standbyEnter("double-tap");
      return;
    }

    // First tap of a possible pair. If no partner arrives it expires below,
    // costing nothing - a single tap outside an alert has never done anything.
    sFirstTapReleasedAt = millis();
    return;
  }

  if (sFirstTapReleasedAt != 0 &&
      (millis() - sFirstTapReleasedAt) > STANDBY_TAP_WINDOW_MS) {
    sFirstTapReleasedAt = 0;
  }
}
