#pragma once

#include <Arduino.h>

// Posts to the Laravel backend over whichever transport connectivity.h
// currently has active (WiFi or GSM) - the caller doesn't need to know which.

String severityFromImpact(float totalAccel);
bool reportCrash(float totalAccel, float totalGyro);
void retryPendingCrashReport();
bool reportDeviceStatus();

// Collects device_code, model and signing secret from the backend, identifying
// this board by its MAC address. Call once, after connectivity is up and
// before anything that talks to the backend as a provisioned unit.
//
// Does nothing and returns false unless deviceNeedsEnrolment() — a unit that
// already has an identity is left alone.
//
// The server answers one of three ways:
//   403  enrolment is closed. Gives up immediately; an operator has to open
//        the window on the TOC device page.
//   202  seen, but not registered yet. Keeps asking for up to
//        ENROLMENT_WAIT_MS so the operator has time to finish the form.
//   200  credentials. Saves them and returns true.
//
// Failure is never fatal: the unit boots unprovisioned, exactly as it does
// today, and SET / SECRET over serial still work.
bool attemptDeviceEnrolment();
bool fetchEmergencyContact(String &riderName, String &contactName, String &contactPhone);

// Asks the BACKEND to send a test SMS through Semaphore. The Semaphore API key
// stays on the server, which is the only place it can safely live: this repo
// has a public GitHub origin, and firmware is readable off the flash of any
// unit someone picks up. Proves the whole data path - WiFi or LTE, TLS, device
// signing, the backend, and the gateway - which is exactly the half that a
// modem-sent SMS does not touch.
//
// Returns false if the request never got out. A request that got out and was
// refused returns true with statusOut set, because "the server said 403" and
// "there is no network" are different answers and the console prints both.
bool sendTestSmsViaBackend(const String &note, int &statusOut, String &bodyOut);
