#pragma once

// Crash detection response, manual SOS, and precaution alerts.
//
// handleCrash()    — plays audio, runs the cancellation window (button OR voice),
//                    then reports and calls if not cancelled.
// handlePrecautionAlert() — three short buzzer beeps for non-crash anomalies.
// checkManualSos() — call every loop iteration; fires SOS after MANUAL_SOS_HOLD_MS
//                    of continuous button hold outside an active crash window.

void crashResponseInit();
void handleCrash(float totalAccel, float totalGyro);
void handlePrecautionAlert();
void checkManualSos();

// Forget any hold in progress, so the press currently down cannot fire an SOS.
//
// Exists for one caller: standbyExit(). Waking the device can take longer than
// MANUAL_SOS_HOLD_MS all by itself (the modem comes back up inside it), which
// would leave a thumb that is merely still resting on the button looking
// exactly like a deliberate three-second hold - and send a real message to a
// real person. After a wake the rider releases and holds again to mean it.
void resetManualSosHold();
