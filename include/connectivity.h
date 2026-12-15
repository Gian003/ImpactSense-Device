#pragma once

#include <Arduino.h>
#include <Client.h>

// Prefers WiFi; falls back to a SIM800L GSM modem only when WiFi is
// unavailable. activeClient points at whichever transport can currently carry
// HTTP, so backend.cpp can send requests without caring which one that is.
//
// Two states are easy to confuse here:
//
//   currentNetwork tells you what the device can reach anyone by at all.
//   activeClient tells you whether HTTP specifically will work.
//
// They are not the same. NET_GSM with a null activeClient is the normal,
// expected state whenever WiFi is down: the modem is registered, so SMS and
// the voice call to the TOC hotline both work, but HTTP does not, because the
// backend is HTTPS-only and the SIM800L cannot do that handshake
// (GSM_DATA_ENABLED in config.h has the full reasoning). Callers that need to
// get a message out should not look at activeClient.

enum NetworkMode { NET_NONE, NET_WIFI, NET_GSM };
extern NetworkMode currentNetwork;
extern Client* activeClient;

// A one-line, honest summary of where the modem actually is, for telemetry.
// Cached rather than probed: calling it issues NO AT commands, so the
// telemetry block can print it every 1.5 s without talking over anything.
const char *modemStatus();

// Live probes, for after something failed. Unlike modemStatus() these DO put
// AT traffic on the wire, so they are for the bench console and error paths -
// never for the telemetry loop.
//
// The distinction they exist to draw: a send that fails because the network
// refused it, and a send that fails because the module stopped existing
// halfway through, look identical from the return value of sendSms(). One is
// a SIM or carrier problem. The other is the supply. Asking the modem whether
// it is still there settles it in two seconds.
bool modemRespondsNow();
bool modemRegisteredNow();

// Bench-only: make ensureConnectivity() ignore WiFi entirely, so the cellular
// path can be exercised while standing next to a working access point.
//
// It is not enough to merely skip the WiFi branch - connectWiFi() calls
// WiFi.begin(), which re-enables the radio and reassociates. So this drops the
// association and powers the radio down, and restoring it brings STA back.
//
// The honest alternative is driving out of coverage to test, and a test that
// cannot be repeated at the desk is a test that stops being run.
void suppressWifi(bool suppressed);
bool wifiSuppressed();

void modemInit();
bool connectWiFi(unsigned long timeoutMs);
bool connectGSM(unsigned long timeoutMs);
void ensureConnectivity();
bool sendSms(const String &number, const String &message);

// Must be called regularly from loop(). The modem speaks when nobody asked,
// and if nothing reads those lines the UART's RX buffer fills and the modem
// becomes permanently unreachable. See the comment on the definition.
void modemDrainUrcs();

// Sends ESC to cancel a half-finished AT+CMGS. Harmless otherwise.
void modemAbortPendingEntry();

// Raw AT passthrough for the bench console - bypasses TinyGSM completely.
void modemRawCommand(const String &cmd, uint32_t timeoutMs = 3000);
// callStart() dials and returns immediately (non-blocking).
// Play DFPlayer audio between callStart() and callEnd() — it transmits through
// SIM800L MIC+ when DAC_R (DFPlayer pin 4) is wired to MIC+ via 100 kΩ.
bool callStart(const String &number);
void callEnd();

// Returns the backend hostname to use for all HTTP requests.
// Always returns API_PUBLIC_HOST (config.h) — the backend is on Cloudflare Tunnel.
const char* getApiHost();
