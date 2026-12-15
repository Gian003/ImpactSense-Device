#include <Arduino.h>

#include "config.h"

#include <esp_system.h>
#include "device_identity.h"
#include "sensors.h"
#include "gps.h"
#include "connectivity.h"
#include "backend.h"
#include "crash_response.h"
#include "contact_cache.h"
#include "audio.h"
#include "mic.h"
#include "button.h"
#include "power_state.h"
#include "standby.h"
#include "telemetry.h"
#include "dev_console.h"

// DEPLOYMENT - STEP 3 (see deployment.h): uncomment with the watchdog blocks
// in setup() and loop().
// #include <esp_task_wdt.h>

unsigned long lastCrashReportAt     = 0;
unsigned long lastDeviceStatusAt    = 0;
unsigned long lastPrecautionAlertAt = 0;

void setup() {
  Serial.begin(115200);
  delay(500); // give Serial Monitor time to attach after upload
  Serial.println();
  Serial.println("ImpactSense - Full Firmware (Modules 1-7)");

  // Why the last run ended. Printed first because every other line in this
  // log is worth less if the board has been silently restarting underneath
  // it: a reset mid-session drops back to the provisioning window, re-runs
  // startup, and looks on screen like a device that simply ignored you.
  //
  // BROWNOUT is the one that matters on this build. The modem can pull ~2 A
  // in a transmit burst, and if the rail sags far enough the ESP32 resets
  // too - so "the modem stopped responding" and "the board rebooted" can be
  // the same event, seen from two sides.
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:
      Serial.println("Reset reason: power-on. Normal.");
      break;
    case ESP_RST_SW:
      Serial.println("Reset reason: software restart. Normal after an upload.");
      break;
    case ESP_RST_EXT:
      Serial.println("Reset reason: the EN/reset pin. Someone or something pulled it.");
      break;
    case ESP_RST_BROWNOUT:
      Serial.println("*** Reset reason: BROWNOUT. The supply collapsed. ***");
      Serial.println("    This is a power fault, not a firmware one. On this build");
      Serial.println("    the usual cause is the modem's transmit burst dragging a");
      Serial.println("    rail the ESP32 shares. Check 5.10 V AT THE MODEM'S PINS");
      Serial.println("    under load, and that the 1000 uF is across them.");
      break;
    case ESP_RST_PANIC:
      Serial.println("*** Reset reason: PANIC. The firmware crashed. ***");
      Serial.println("    A backtrace was printed just before this boot - scroll up.");
      break;
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
      Serial.println("*** Reset reason: WATCHDOG. Something blocked too long. ***");
      break;
    default:
      Serial.println("Reset reason: other/unknown.");
      break;
  }

  // First, before anything reaches the backend: this unit has to know which
  // device_code it is, and boot is the only point where that can be changed.
  deviceIdentityInit();
  runProvisioningWindow();

  sensorsInit();
  powerStateInit();
  standbyInit();
  crashResponseInit();
  gpsInit();
  audioInit();

  // Said HERE, not at the end of setup(), and that move is the other half of
  // the fix for the missing startup announcement.
  //
  // Two reasons. The first is the bug: this used to be the last line of
  // setup(), so it was the one clip ever sent with the radio already up, and
  // AUDIO_PRECISE_TX explains why that lost it. The second is that it is a
  // better moment anyway - ensureConnectivity() can spend 5 s on WiFi and
  // longer on the modem, and a rider who flips the switch deserves to hear
  // the helmet answer immediately rather than half a minute later.
  //
  // It claims nothing about the network, so there is nothing to wait for:
  // "ImpactSense is active" is true the moment the speaker works.
  audioPlay(TRACK_STARTUP); // "ImpactSense is active. Ride safe."

  micInit();
  modemInit();          // brings up SIM800 for SMS, independent of WiFi/GPRS
  contactCacheInit();   // loads last-known emergency contact from flash
  ensureConnectivity(); // tries WiFi first, falls back to GSM

  // Does the DFPlayer still answer now that the radio is up?
  //
  // This one line separates the two faults that both present as "audio
  // worked on the bench and not in the field", and which have nothing in
  // common: a serial link the radio is corrupting, and a 5 V rail the radio
  // is dragging down. Guessing between them has cost whole evenings.
  if (audioReady()) {
    if (audioLinkAlive()) {
      Serial.println("[Audio] Module still answering with the radio up - link is good.");
    } else {
      Serial.println("[Audio] See above. If it says RESET, that is the 5 V rail sagging");
      Serial.println("[Audio] when the radio transmits. Fit the 1000 uF across the");
      Serial.println("[Audio] DFPlayer's own VCC and GND, AT the module - that is right");
      Serial.println("[Audio] whether it is fed from the MT3608 or from the ESP32 5V pin.");
      Serial.println("[Audio] Resyncing so playback carries on meanwhile.");
      audioResync();
    }
  }

  // Must come after connectivity and before anything that talks to the backend
  // as a provisioned unit. Does nothing on a board that already has an
  // identity, so this is inert on every boot after the first.
  attemptDeviceEnrolment();

  refreshContactCache(); // fetch a fresh copy now if connectivity is up

  lastDeviceStatusAt = millis();

  // DEPLOYMENT - STEP 3 (see deployment.h). Nothing currently recovers a unit
  // whose I2C bus or modem has wedged, and from the backend a dead unit looks
  // identical to one that simply has not crashed. 90 s, not the usual 5-10,
  // because handleCrash() blocks on purpose for CALL_CONNECT_WAIT_MS +
  // CALL_HOLD_MS + the HTTP timeout, and a shorter watchdog would reboot the
  // device in the middle of the emergency call.
  //
  // if (DEPLOYMENT_MODE) {
  //   esp_task_wdt_init(90, true); // panic + reboot on expiry
  //   esp_task_wdt_add(NULL);      // watch the Arduino loop task
  // }

  Serial.println("Setup complete. Monitoring for crashes...");
  telemetryBanner(); // one-off key for whichever format TELEMETRY_MODE selects
  devConsoleBanner(); // nothing in deployment; the bench commands otherwise
}

void loop() {
  // DEPLOYMENT - STEP 3: pairs with esp_task_wdt_init() in setup().
  // if (DEPLOYMENT_MODE) esp_task_wdt_reset();

  // Typed commands from the serial monitor: a simulated button press, or a
  // whole crash response with nothing actually sent. Compiled past in
  // deployment. Polled before the button check so a press typed this
  // iteration is seen by it rather than waiting for the next one.
  // Read anything the modem said unprompted. This MUST run every iteration:
  // with no consumer the UART's RX buffer fills with URCs and the modem goes
  // permanently unreachable, which is what happened on 2026-12-14. See
  // modemDrainUrcs() in connectivity.cpp.
  modemDrainUrcs();

  devConsolePoll();

  // Read once per iteration and shared below. buttonIsDown() also services the
  // simulated-press timers, so having a single reader per pass keeps a timed
  // bench press from expiring between two callers in the same iteration.
  const bool buttonDown = buttonIsDown();

  checkManualSos(); // detects button held ≥ MANUAL_SOS_HOLD_MS outside a crash window

  // Read first, at the same 10 Hz in both power states — idle is never allowed
  // to cost crash-detection latency. See power_state.h.
  MotionReading motion;
  readMotion(motion);
  powerStateUpdate(motion);

  // Double-tap to park the helmet, any press to bring it back. Placed after the
  // motion read because entering standby is refused on a device that is moving,
  // and that decision needs this iteration's sample, not the last one's.
  standbyTick(buttonDown, motion);

  // Standby does the one thing the idle tier refuses to do: it stops watching.
  // Crash detection, GPS, telemetry and the heartbeat are all skipped, and both
  // radios are already down.
  //
  // What is deliberately ABOVE this line and still runs: modemDrainUrcs(),
  // devConsolePoll() and checkManualSos(). The URC drain is not optional - a
  // modem nobody reads fills its RX buffer and is unreachable the next time it
  // is needed, which is precisely the 2026-12-14 failure. The console is how a
  // bench operator recovers a confused device. And the SOS hold keeps working
  // because the press that wakes the helmet is the same press a rider in
  // trouble is already making.
  if (inStandby()) {
    delay(100);
    return;
  }

  // A stationary device's position is not changing, so parsing NMEA it already
  // agrees with is pure work. Resumes the instant anything moves.
  if (!isIdle()) {
    pollGps();
  }

  float totalAccel = motion.totalAccel;
  float totalGyro  = motion.totalGyro;

  bool crashDetected     = (totalAccel > ACCEL_THRESHOLD) && (totalGyro > GYRO_THRESHOLD);
  bool precautionDetected = (totalAccel > PRECAUTION_ACCEL_THRESHOLD) || (totalGyro > PRECAUTION_GYRO_THRESHOLD);

  telemetryReport(motion); // owns format, rate-limiting and the resting line

  // Full crash takes priority — it's a strict superset of the precaution condition.
  if (crashDetected && (millis() - lastCrashReportAt > CRASH_REPORT_COOLDOWN_MS)) {
    lastCrashReportAt = millis();
    handleCrash(totalAccel, totalGyro);
  } else if (precautionDetected && (millis() - lastPrecautionAlertAt > PRECAUTION_COOLDOWN_MS)) {
    lastPrecautionAlertAt = millis();
    handlePrecautionAlert();
  }

  // Tells the rider when the helmet becomes able to reach the backend - at
  // boot, and again whenever it gets back after losing it. Everything the
  // speaker said before this feature was bad news, so a working helmet and a
  // dead one sounded identical. Edge-triggered and rate-limited inside; this
  // is two comparisons on the boring path.
  audioOnlineCueTick(activeClient != nullptr);

  // Interval comes from the power state — 60 s active, 5 min idle.
  if (millis() - lastDeviceStatusAt > statusIntervalMs()) {
    lastDeviceStatusAt = millis();
    retryPendingCrashReport(); // flush any crash report that failed to send earlier
    reportDeviceStatus();
    refreshContactCache();
  }

  delay(100); // ~10 readings per second, easy to read in Serial Monitor
}
