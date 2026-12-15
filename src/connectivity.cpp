#include "connectivity.h"
#include "config.h"
#include "redact.h"

#include <stdarg.h>

#include <WiFi.h>
#include <WiFiClientSecure.h>

// A7670SA (LTE Cat-1), which replaced the SIM800L. TinyGSM has no A7670
// class of its own: the A7672X one drives it, because the whole A76xx family
// shares an AT command set. It brings two things the SIM800 class never had -
// TinyGsmSSL, and a GsmClientSecure whose connect path sets TLS 1.2 and
// AT+CSSLCFG="enableSNI",0,1. SNI is the one thing Cloudflare requires that
// the SIM800L could not send.
#define TINY_GSM_MODEM_A7672X
#include <TinyGsmClient.h>

static HardwareSerial SerialGSM(1);
static TinyGsm modem(SerialGSM);
static WiFiClientSecure secureWifiClient;
static WiFiClient plainWifiClient;
static TinyGsmClient plainGsmClient(modem);
static TinyGsmClientSecure secureGsmClient(modem);

// Which WiFi client HTTP should use, decided by the port rather than by a
// second flag - a TLS client pointed at port 80 (or a plain one at 443) fails
// in a way that looks like a network fault, and keeping the two in sync by
// hand is exactly the kind of thing that gets missed when switching into
// deployment mode. API_PORT is a compile-time constant, so this costs nothing
// at runtime.
static Client *wifiHttpClient()
{
  if (API_PORT == 443)
  {
    secureWifiClient.setInsecure(); // Cloudflare Tunnel terminates TLS; no cert store on-device
    return &secureWifiClient;
  }
  return &plainWifiClient;
}

// The cellular equivalent, chosen the same way and for the same reason: one
// value (API_PORT) decides plain-or-TLS on both paths, so WiFi and cellular
// cannot drift apart.
//
// No certificate is loaded, so the chain is not validated - the same trade
// secureWifiClient makes with setInsecure(), and deliberate: the A7672X
// driver only issues AT+CSSLCFG="cacert" when a cert has been set, which
// means no CA has to be squeezed into the module's cert store.
static Client *gsmHttpClient()
{
  if (API_PORT == 443)
  {
    return &secureGsmClient;
  }
  return &plainGsmClient;
}

NetworkMode currentNetwork = NET_NONE;
Client *activeClient = nullptr;

// See suppressWifi() in connectivity.h. Never true in deployment - nothing in
// the firmware sets it except the bench console.
static bool sWifiSuppressed = false;

bool wifiSuppressed()
{
  return sWifiSuppressed;
}

void suppressWifi(bool suppressed)
{
  sWifiSuppressed = suppressed;

  if (suppressed)
  {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    currentNetwork = NET_NONE;
    activeClient = nullptr;
    Serial.println("[net] WiFi suppressed and powered down.");
  }
  else
  {
    WiFi.mode(WIFI_STA);
    Serial.println("[net] WiFi no longer suppressed.");
  }
}

const char *getApiHost()
{
  return API_PUBLIC_HOST;
}

// Reads and reports anything the modem says when nobody asked.
//
// FOUND 2026-12-14, and it is the bug behind "the modem stopped answering".
// NOTHING in this firmware ever read SerialGSM between TinyGSM commands, and
// the A7670 talks unprompted: registration changes, +CGEV, clock updates,
// *ATREADY after any internal restart. Those URCs land in the UART's RX ring
// buffer, which Arduino-ESP32 sizes at 256 bytes by default, and they stay
// there because there is no consumer.
//
// Once that buffer is full the driver DROPS every new byte - including the OK
// the modem sends back to a bare AT. From that instant testAT() fails for
// ever, and it fails while the module is perfectly healthy with its NETLIGHT
// blinking. That is exactly the observed fault: registered fine at boot, dead
// to the ESP32 minutes later, alive on the bench the whole time.
//
// modem_console.cpp never hit this because its ask() flushes the port before
// every single command. The real firmware had no equivalent. This is it.
void modemDrainUrcs()
{
  static String line;
  int budget = 256; // bounded, so a chatty modem cannot stall the 10 Hz loop

  while (SerialGSM.available() && budget-- > 0)
  {
    const char c = (char)SerialGSM.read();
    if (c == '\n' || c == '\r')
    {
      line.trim();
      if (line.length() > 0)
      {
        // Worth printing, not just discarding: a "+CEREG: 0" arriving on its
        // own is the modem telling you it lost the network, which is the kind
        // of thing that used to be invisible.
        Serial.printf("[modem URC] %s\n", line.c_str());
      }
      line = "";
    }
    else if (line.length() < 120)
    {
      line += c;
    }
    else
    {
      line = ""; // runaway line, drop it rather than grow the heap
    }
  }
}

// Gets the module out of SMS text-entry mode.
//
// ADDED 2026-12-14. AT+CMGS puts the modem into text entry: it prints ">" and
// then swallows EVERYTHING sent to it as message body until it sees Ctrl-Z
// (0x1A) or ESC (0x1B). If a send is interrupted - the ESP32 reset, the
// firmware reflashed, a timeout abandoned mid-exchange - the module is left
// sitting in that mode. It is alive, its NETLIGHT keeps blinking, and it
// answers AT with nothing at all, because "AT" is just more message text to
// it.
//
// And it CANNOT be cleared by resetting the ESP32: R104 straps PWRKEY low, so
// the module follows its own VCC and survives anything this board does. Until
// now the only cure was unplugging the modem, which is not a thing firmware
// should require of a helmet.
//
// ESC is the documented way out and is harmless when the module is not in
// text entry - it is simply ignored. So send it before trusting a silence.
void modemAbortPendingEntry()
{
  SerialGSM.write(0x1B); // ESC - leaves SMS text entry if that is where we are
  SerialGSM.print("\r\n");
  delay(120);

  // ATV1 as well. ADDED 2026-12-14.
  //
  // Belt and braces against TinyGSM's A7672X initImpl(), which ends every
  // init() with ATV0 and so leaves the library unable to match the "OK" it
  // waits for. modemInit() now undoes that straight away, but this runs on the
  // one path that matters most - a send that has already failed once - and it
  // costs nothing on the healthy path, because it is only ever reached after a
  // testAT has already come back silent.
  //
  // Raw, not modem.sendAT(): confirming it through TinyGSM would mean waiting
  // for the very "OK" that is missing.
  SerialGSM.print("ATV1\r\n");
  delay(150);

  modemDrainUrcs();
}

// Finds the rate the modem is actually listening at.
//
// SIM800L ships in autobaud mode and keeps whichever rate it last locked onto,
// so a module that settled on 9600 is deaf to a port opened at 115200. An
// autobauding module also needs to see a few ATs before it syncs, hence the
// repeats rather than a single attempt per rate.
//
// Returns the working rate, or 0 if nothing answered at any of them.
static uint32_t detectModemBaud()
{
  static const uint32_t candidates[] = {GSM_BAUD, 9600, 115200, 57600, 38400, 19200, 4800};

  for (uint32_t baud : candidates)
  {
    SerialGSM.end();
    SerialGSM.setRxBufferSize(1024); // 256 is the default and it is not enough
    SerialGSM.begin(baud, SERIAL_8N1, GSM_RX_PIN, GSM_TX_PIN);
    delay(200);

    // Force verbose result codes before asking anything. ADDED 2026-12-14.
    //
    // The module was found on the bench answering every AT with a bare "0"
    // instead of "OK" - ATV0, numeric result codes, where 0 means OK and 4
    // means ERROR. It was registered on Globe LTE at the time and answering
    // perfectly; it was simply answering in numbers.
    //
    // TinyGSM cannot talk to a module in that state AT ALL. waitResponse()
    // matches the literal string "OK", so every command it sends - testAT
    // first of all - waits out its full timeout and reports failure. That is
    // the whole of the "modem is not responding" fault this firmware has
    // been reporting at a module whose NETLIGHT was blinking the entire time.
    //
    // Sent raw rather than through TinyGSM because TinyGSM would itself be
    // waiting for "OK" to confirm it, which is exactly what cannot arrive
    // yet. Blind-write, settle, flush, then ask. ATV1 is a no-op on a module
    // that is already verbose, so this costs nothing in the normal case.
    //
    // An ESP32 reset does NOT clear ATV0: R104 straps PWRKEY low, so the
    // module follows its own VCC and keeps its runtime state across every
    // reflash. Asserting it here is the only way to be sure.
    SerialGSM.print("ATV1\r\n");
    delay(150);
    while (SerialGSM.available())
    {
      SerialGSM.read();
    }

    for (int attempt = 0; attempt < 3; attempt++)
    {
      if (modem.testAT(800))
      {
        return baud;
      }
    }
  }

  return 0;
}

// Set at each point the modem's situation actually changes. Never inferred:
// if nothing has set it, it still says exactly that.
//
// FIXED 2026-12-07. The first version of this only wrote the FAILURE paths,
// so a modem that answered, registered and read 25/31 still reported
// "off (config.h)" in every telemetry line - the telemetry field added to
// stop the log lying was itself lying, and about the one thing it existed to
// report. Every exit from modemInit() and connectGSM() now sets it.
static char modemState[56] = "off (config.h)";

static void setModemState(const char *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  vsnprintf(modemState, sizeof(modemState), fmt, args);
  va_end(args);
}

const char *modemStatus()
{
  return modemState;
}

// Attaches to data once and reports whether the network hands out an address.
// Deliberately separate from connectGSM(): this has to run even with
// GSM_DATA_ENABLED off, because its whole purpose is to find out whether
// turning that on could ever work on the SIM that is fitted. Getting an IP
// does not prove the backend is reachable over it - STEP 1 in deployment.h
// covers that part.
//
// REWORDED 2026-12-07. This used to report a failure here as "no 2G data on
// this SIM" and advise fitting a 4G module. Both were SIM800L-era: the module
// IS the 4G one now, so a failed attach says nothing about 2G and the advice
// pointed at a part already fitted.
static void runGprsSelfTest()
{
  Serial.printf("[GPRS test] Attaching to data with APN '%s' (%s SIM)...\n",
                GPRS_APN, SIM_CARRIER == CARRIER_GLOBE_TM ? "Globe/TM" : "Smart/TNT");

  unsigned long start = millis();
  if (!modem.gprsConnect(GPRS_APN, GPRS_USER, GPRS_PASS))
  {
    Serial.printf("[GPRS test] FAILED after %lus - the network did not attach this SIM to data.\n",
                  (millis() - start) / 1000);
    Serial.println("[GPRS test]   The modem itself is FINE: it answered, registered and has signal.");
    Serial.println("[GPRS test]   SMS and calls are unaffected; the crash path still works.");
    Serial.println("[GPRS test]   Check, in this order:");
    Serial.println("[GPRS test]   1. Does the SIM have a DATA promo, not just regular load?");
    Serial.println("[GPRS test]      Regular load alone does not buy a data session on Globe.");
    Serial.println("[GPRS test]   2. Has the SIM ever been used in a phone? A brand-new SIM");
    Serial.println("[GPRS test]      often needs one activation in a handset first.");
    Serial.printf ("[GPRS test]   3. Does SIM_CARRIER match? APN tried was '%s'.\n", GPRS_APN);
    Serial.println("[GPRS test]   4. Which technology did it register on? Run the modem-only");
    Serial.println("[GPRS test]      build and send AT+CPSI? - if it says GSM rather than LTE,");
    Serial.println("[GPRS test]      the carrier has no 2G data left and the fix is LTE, not a SIM.");
    setModemState("registered, no data");
    return;
  }

  Serial.printf("[GPRS test] OK in %lus - network assigned IP %s. Data works on this SIM.\n",
                (millis() - start) / 1000, modem.getLocalIP().c_str());
  setModemState("registered + data");
  modem.gprsDisconnect();
}

// Brings the SIM800 modem up once at boot so SMS - which only needs cellular
// registration, not an active GPRS/data session - works regardless of whether
// WiFi or GPRS ends up carrying HTTP traffic. Without this, the modem was only
// ever touched inside connectGSM(), which only runs when WiFi fails - meaning
// SMS would silently never work on a device that has working WiFi.
void modemInit()
{
  if (!CELLULAR_ENABLED)
  {
    setModemState("off (config.h)");
    Serial.println("Cellular disabled in config.h - skipping modem init.");
    Serial.println("  NOTHING below this line touches the modem, so this boot");
    Serial.println("  cannot tell you whether it works. To find out, either set");
    Serial.println("  CELLULAR_ENABLED = true in config.h, or flash the");
    Serial.println("  modem-only build:  pio run -e modem -t upload");
    return;
  }

  Serial.println("Initializing cellular modem for SMS...");

  // A SIM800L takes several seconds from power-up before it answers AT at all.
  // The previous 1000ms was inside that window, so a perfectly healthy module
  // could be written off before it had finished booting.
  SerialGSM.setRxBufferSize(1024);
  SerialGSM.begin(GSM_BAUD, SERIAL_8N1, GSM_RX_PIN, GSM_TX_PIN);

  // The module outlives this board's resets, so it may still be mid-SMS from
  // a run that ended badly. Clear that before deciding it is not there.
  modemAbortPendingEntry();
  delay(3000);

  // Probe before restarting. restart() issues AT+CFUN=1,1, which reboots the
  // radio and pulls peak current; if the real problem is that we are talking
  // at the wrong baud rate, that reboot fails for a reason that has nothing to
  // do with the modem's health, and the old code reported exactly that.
  uint32_t baud = detectModemBaud();

  if (baud == 0)
  {
    Serial.println("Modem not responding at any baud rate.");
    Serial.println("  IF IT ANSWERED ON AN EARLIER BOOT AND NOT THIS ONE, read this");
    Serial.println("  first: an ESP32 reset does NOT power-cycle the modem. On the");
    Serial.println("  BK-7670 PWRKEY is strapped to GND through R104, so the module");
    Serial.println("  follows its VCC and nothing else. If it shut down under load it");
    Serial.println("  is STILL shut down now, and no amount of resetting this board");
    Serial.println("  will wake it. Remove its VCC for a few seconds, then reapply.");
    Serial.println("  Otherwise it is wiring or power:");
    Serial.println("  - modem T -> ESP32 GPIO 26, modem R -> ESP32 GPIO 27 (crossed)");
    Serial.println("  - VCC 5.0-10V (5.0 recommended) able to deliver ~2A bursts.");
    Serial.println("    NOT 3.4-4.4V - that was the SIM800L. This board regulates");
    Serial.println("    its own rail and will not start below 5.0 V.");
    Serial.println("  - grounds tied together, and the 1000uF across the modem's");
    Serial.println("    OWN U and G pins, not on the ESP32 header");
    Serial.println("  - green NETLIGHT blinking; dark means it is not running");
    setModemState("NO REPLY");
    return;
  }

  if (baud != GSM_BAUD)
  {
    Serial.printf("Modem answered at %lu baud, not the configured %lu.\n",
                  (unsigned long)baud, (unsigned long)GSM_BAUD);
    Serial.printf("  Set GSM_BAUD = %lu in config.h to skip this probe next boot.\n",
                  (unsigned long)baud);
  }
  else
  {
    Serial.printf("Modem answered at %lu baud.\n", (unsigned long)baud);
  }

  // The A7670 is deliberately NOT restarted here. FIXED 2026-12-14.
  //
  // TinyGSM's A7672X restartImpl() sends AT+CRESET and then, without ever
  // waiting for the module to come back, immediately sends AT+CFUN=0:
  //
  //     sendAT(GF("+CRESET"));
  //     waitResponse();
  //     if (!setPhoneFunctionality(0)) { return false; }   // <- mid-reboot
  //
  // An A7670 takes ten to fifteen seconds to reboot from CRESET, so that
  // CFUN=0 arrives at a module which is not listening yet and restart()
  // returns false EVERY TIME - on any supply, however generous.
  //
  // The old code read that failure as "usually an undersized supply", then
  // fell straight through to init(), which was by then talking to a module
  // still mid-reboot and so failed as well. The result was a healthy modem,
  // already registered on the network, being reported dead - and the printed
  // diagnosis pointed at the power supply, which was the one thing that had
  // nothing to do with it.
  //
  // There is also nothing to restart FOR. PWRKEY is strapped to GND through
  // R104, so the module follows its own VCC and is already up - usually
  // already registered - before the ESP32 has finished booting. CRESET threw
  // that registration away and cost fifteen seconds to get back.
  //
  // init() is the whole job: ATE0, CMEE, CTZR/CTZU and a SIM status read.
  // CORRECTED 2026-12-14: this used to say init() sends ATV0. It does not -
  // TinyGSM initImpl() never touches V, and ATV0 is precisely the state that
  // breaks it, so detectModemBaud() now forces ATV1 before this point.
  if (!modem.init())
  {
    Serial.println("Modem answered the baud probe but would not initialise.");
    Serial.println("  The serial link is proven, so this is the module or the SIM,");
    Serial.println("  not the wiring and not the baud rate.");
    Serial.println("  An ESP32 reset will NOT help: R104 holds PWRKEY low, so the");
    Serial.println("  module only restarts when its VCC is removed. Pull the modem's");
    Serial.println("  power for five seconds, then reapply.");
    setModemState("init failed");
    return;
  }

  // UNDO TinyGSM's OWN ATV0. THIS IS THE FAULT. FOUND 2026-12-14.
  //
  // TinyGsmClientA7672x.h initImpl() - the init() call directly above - ends
  // with this:
  //
  //     #ifdef TINY_GSM_DEBUG
  //         sendAT(GF("V1"));  // turn on verbose error codes
  //     #else
  //         sendAT(GF("V0"));  // turn off error codes
  //     #endif
  //
  // The comment is wrong. ATV0 does not turn off error codes - that is
  // AT+CMEE=0, which this same function already sent. ATV0 switches EVERY
  // result code to its numeric form: OK becomes "0" and ERROR becomes "4".
  //
  // And TinyGSM's own waitResponse() matches the literal string "OK". So on
  // every release build - TINY_GSM_DEBUG is not defined - the library ends its
  // own initialisation by making itself unable to read the modem's replies.
  //
  // What made this so hard to see is that it only breaks SOME commands.
  // getSimStatus() matches on the "+CPIN:" prefix and getRegistrationStatus()
  // on "+CEREG:", and prefix matches are unaffected by ATV0. Only commands
  // whose success is a bare OK break - which is testAT() and sendSMS(), and
  // nothing else this firmware depends on. That is why the modem could report
  // SIM READY, register on Globe LTE and print "registered" at boot, and then
  // answer "the modem is not responding" to every send: it WAS answering, with
  // a "0" that nothing in the library would accept.
  //
  // Written raw rather than through modem.sendAT(), for the same reason the
  // probe in detectModemBaud() is: TinyGSM confirming this would mean
  // TinyGSM waiting for an "OK" that the module is not yet speaking.
  SerialGSM.print("ATV1\r\n");
  delay(150);
  modemDrainUrcs();

  if (!modem.testAT(2000))
  {
    Serial.println("Modem initialised but will not answer a plain AT afterwards.");
    Serial.println("  ATV1 was just sent to undo the ATV0 that TinyGSM's own");
    Serial.println("  initImpl() ends with. If this still fails, use the AT command");
    Serial.println("  on this console (e.g. just: AT) to see the raw bytes - that");
    Serial.println("  probe bypasses TinyGSM entirely.");
    setModemState("no OK after init");
    return;
  }

  // Separating these tells you which half is wrong. A locked or absent SIM and
  // a weak signal need completely different fixes, and both used to surface as
  // the same "registration failed" line.
  SimStatus sim = modem.getSimStatus();
  if (sim != SIM_READY)
  {
    Serial.printf("SIM not ready (status %d) - absent, badly seated, or PIN-locked.\n",
                  (int)sim);
    Serial.println("  Put the SIM in a phone and switch the PIN off, then retry.");
    setModemState("SIM not ready");
    return;
  }

  Serial.print("Waiting for cellular network (for SMS)...");
  if (!modem.waitForNetwork(20000))
  {
    Serial.println();

    // REWRITTEN 2026-12-14. Two separate faults were fixed here.
    //
    // 1. This branch opened with modem.getSignalQuality(), i.e. AT+CSQ - the
    //    one command that hangs this module and blocks everything behind it
    //    for ~40 s. Asking it at the exact moment registration has already
    //    gone wrong is the worst possible time: it guarantees that whatever
    //    this firmware tries next also gets no reply, which then reads as a
    //    dead modem on top of a network problem.
    //
    // 2. Everything it printed was SIM800L-era and simply false for this
    //    module: "no 2G network found", 2G-only advice, and a SIM800L LED
    //    cadence table. The A7670SA is an LTE Cat-1 module - it is not
    //    looking for 2G at all, and it has no SIM800L LED.
    //
    // Reaching this point means the SIM already passed getSimStatus() above,
    // so it is readable and unlocked. Said explicitly because a failed
    // registration looks like a bad SIM, and swapping SIMs is the first thing
    // anyone tries - which cannot help when the fault is the network or the
    // antenna.
    Serial.println("Cellular registration failed inside 20 s. The SIM itself read fine,");
    Serial.println("so this is coverage, the antenna, or the carrier - not the card.");
    Serial.println("  No signal number is printed on purpose: AT+CSQ hangs this");
    Serial.println("  module for ~40 s and blocks every command behind it, so asking");
    Serial.println("  for one here would make a network fault look like a dead modem.");
    Serial.println("  Check, in the modem-only build (pio run -e modem -t upload):");
    Serial.println("    AT+CPSI?    band and cell actually in use - the real reading");
    Serial.println("    AT+CEREG?   want 0,1 (home) or 0,5 (roaming)");
    Serial.println("    AT+COPS=?   full scan; empty means it hears nothing at all");
    Serial.println("  An empty scan with a blinking NETLIGHT points at the antenna:");
    Serial.println("  wrong u.FL socket, not seated, or indoors against a wall.");
    setModemState("no network");
    return;
  }
  Serial.println(" done.");

  // AT+CSQ IS NOT SENT HERE ANY MORE. REMOVED 2026-12-14.
  //
  // On the bench this module answered AT+CSQ with nothing at all three times
  // running and then returned "+CME ERROR: AT command timeout" roughly forty
  // seconds later. While it was stuck, EVERY OTHER COMMAND GOT NO REPLY -
  // AT+CEREG? included - and the instant the CSQ finally errored out, CEREG
  // answered immediately. One stuck command blocks the whole channel.
  //
  // TinyGSM makes that far worse than it sounds. getSignalQuality() is:
  //
  //     sendAT(GF("+CSQ"));
  //     if (waitResponse(GF(GSM_NL "+CSQ:")) != 1) { return 99; }
  //
  // waitResponse() defaults to a 1000 ms timeout, so it gives up after one
  // second, returns a confident-looking 99, and LEAVES THE MODULE STILL
  // PROCESSING THE COMMAND. Everything this firmware sends for the next ~40 s
  // then gets no reply, and the late "+CME ERROR: AT command timeout" lands
  // in front of some unrelated command's response and desynchronises the
  // parser on top of that. A modem reported as "not responding" with its
  // NETLIGHT blinking is the exact signature.
  //
  // Registration is the better answer anyway, and it is free: a module cannot
  // attach to a cell it cannot hear, so +CEREG: 0,1 already proves there is
  // usable signal. MODEM_A7670SA.md has said "AT+CSQ is unreliable on this
  // family, use AT+CPSI?" since the swap - the firmware just had not caught
  // up. A number we cannot trust is worse than no number.
  Serial.println("Cellular modem ready (registered on the network).");
  Serial.println("  No signal number is printed: AT+CSQ hangs this module and");
  Serial.println("  blocks every command behind it. Registration is the proof -");
  Serial.println("  it cannot attach to a cell it cannot hear. For a real reading");
  Serial.println("  use AT+CPSI? in the modem-only build.");
  setModemState("registered");

  if (GPRS_SELF_TEST)
  {
    runGprsSelfTest();
  }
}

bool connectWiFi(unsigned long timeoutMs)
{
  Serial.printf("Connecting to WiFi '%s'", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs)
  {
    delay(300);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED)
  {
    Serial.printf("WiFi connected. Device IP: %s\n", WiFi.localIP().toString().c_str());
    return true;
  }

  Serial.println("WiFi connection failed.");
  return false;
}

bool connectGSM(unsigned long timeoutMs)
{
  if (!CELLULAR_ENABLED)
  {
    return false;
  }

  // modemInit() already brought the modem up at boot; only (re-)wait for
  // network registration here if that hasn't succeeded yet.
  if (!modem.isNetworkConnected())
  {
    Serial.println("Attempting GSM fallback...");
    if (!modem.waitForNetwork(timeoutMs))
    {
      Serial.println("GSM network registration failed.");
      setModemState("no network");
      return false;
    }
  }

  // Registration alone is what SMS and voice calls need, and with
  // GSM_DATA_ENABLED off those are the only things GSM carries - so stop
  // here rather than spending ~20 s and prepaid data on a session no one
  // will use. See the flag's note in config.h for why it is off.
  if (!GSM_DATA_ENABLED)
  {
    Serial.println("GSM registered - SMS and voice available (GPRS data disabled in config.h).");
    setModemState("registered");
    return true;
  }

  Serial.printf("Connecting to APN '%s'...\n", GPRS_APN);
  if (!modem.gprsConnect(GPRS_APN, GPRS_USER, GPRS_PASS))
  {
    Serial.println("GPRS connect failed.");
    return false;
  }

  Serial.println("GSM/GPRS connected.");
  return true;
}

// Called before every network operation so the device recovers automatically if WiFi drops.
void ensureConnectivity()
{
  // Both WiFi attempts are skipped together when suppressed, deliberately: the
  // second one would undo the first's intent by calling WiFi.begin().
  if (!sWifiSuppressed)
  {
    if (WiFi.status() == WL_CONNECTED)
    {
      currentNetwork = NET_WIFI;
      activeClient = wifiHttpClient();
      return;
    }

    if (connectWiFi(5000))
    {
      currentNetwork = NET_WIFI;
      activeClient = wifiHttpClient();
      return;
    }
  }

  if (CELLULAR_ENABLED && (modem.isGprsConnected() || connectGSM(20000)))
  {
    currentNetwork = NET_GSM;

    // NET_GSM means "the modem is registered", not "HTTP works". With
    // GSM_DATA_ENABLED off, activeClient stays null on purpose: backend.cpp
    // then fails fast and queues the report, rather than burning its 10 s
    // timeout writing plaintext into an HTTPS port. Reaching this branch is
    // still valuable - registration is exactly what sendSms() and callStart()
    // need, and on the crash path those are what actually get help moving.
    activeClient = GSM_DATA_ENABLED ? gsmHttpClient() : nullptr;
    return;
  }

  currentNetwork = NET_NONE;
  activeClient = nullptr;
  Serial.println("No connectivity available (WiFi and GSM both failed).");
}

// SMS uses the GSM signaling channel (cellular registration only) - it does not
// need GPRS/data or WiFi to be up, which is exactly why it's the fallback for
// reaching someone when the rider or their phone may be unreachable.
bool modemRespondsNow()
{
  if (!CELLULAR_ENABLED)
  {
    return false;
  }
  return modem.testAT(2000);
}

// Was modemSignalNow(), which returned an AT+CSQ reading. REPLACED 2026-12-14.
//
// It was called from exactly one place - the post-failure diagnosis in
// dev_console.cpp - and it was the worst place in the firmware to send CSQ:
// immediately after a send had already failed, where a 40 s channel block
// turns one fault into two. It also reported a number this module does not
// answer reliably, so "signal now 99/31" was being printed at a module that
// was registered and transmitting.
//
// isNetworkConnected() reads AT+CEREG?, which this module answers instantly
// and correctly, and registration is the thing actually worth knowing.
bool modemRegisteredNow()
{
  if (!CELLULAR_ENABLED || !modem.testAT(2000))
  {
    return false;
  }
  return modem.isNetworkConnected();
}

// Sends one AT command straight down the wire and prints whatever comes back,
// byte for byte. TinyGSM is not involved at any point.
//
// ADDED 2026-12-14, to settle a question that could not be answered from
// outside the firmware. The modem answers this board perfectly during setup()
// - it initialises, reads the SIM and registers - and then reports "not
// responding" to a send minutes later, while the modem-only build talks to the
// same module on the same three wires without even a power cycle.
//
// That leaves exactly two possibilities, and they are fixed in different
// places:
//
//   raw AT answers here, TinyGSM does not -> the fault is the library layer
//                                            or its response parsing
//   raw AT is silent too                  -> the fault is this UART, the pins
//                                            or something starving the ISR
//
// Nothing else in this firmware can tell those apart, and guessing between
// them has already cost a day. It also doubles as the passthrough the bench
// needs: AT+CSCA?, AT+CMGF=1 and the rest, without reflashing to the
// modem-only build and losing the state being investigated.
void modemRawCommand(const String &cmd, uint32_t timeoutMs)
{
  if (!CELLULAR_ENABLED)
  {
    Serial.println("[AT] CELLULAR_ENABLED is false - the port was never opened.");
    return;
  }

  while (SerialGSM.available())
  {
    SerialGSM.read();
  }

  Serial.printf("[AT] >> %s\n", cmd.c_str());
  SerialGSM.print(cmd);
  SerialGSM.print("\r\n");

  const uint32_t deadline = millis() + timeoutMs;
  size_t bytes = 0;
  String line;

  while ((int32_t)(millis() - deadline) < 0)
  {
    while (SerialGSM.available())
    {
      const char c = (char)SerialGSM.read();
      bytes++;
      if (c == '\n' || c == '\r')
      {
        line.trim();
        if (line.length() > 0)
        {
          Serial.printf("[AT] << %s\n", line.c_str());
        }
        line = "";
      }
      else if (line.length() < 160)
      {
        line += c;
      }
    }
    delay(5);
  }

  if (line.length() > 0)
  {
    Serial.printf("[AT] << %s   (no line ending)\n", line.c_str());
  }

  // The byte count is the whole point. Zero means nothing came back at all,
  // which is a different fault from a reply this firmware failed to parse,
  // and the two were indistinguishable before this existed.
  Serial.printf("[AT] %u byte(s) received in %lu ms.\n",
                (unsigned)bytes, (unsigned long)timeoutMs);
  if (bytes == 0)
  {
    Serial.println("[AT] NOTHING came back. TinyGSM is not involved in this probe,");
    Serial.println("[AT] so the fault is below it: this UART, GPIO 26/27, the shared");
    Serial.println("[AT] ground, or something starving the UART interrupt. Note that");
    Serial.println("[AT] the SAME port answered during setup() - so compare against");
    Serial.println("[AT] what has started since: WiFi, and the 10 Hz loop.");
  }
  else
  {
    Serial.println("[AT] The modem IS answering this board. If TinyGSM still reports");
    Serial.println("[AT] it as not responding, the fault is in the library layer or");
    Serial.println("[AT] its parsing - not the wiring and not the supply.");
  }
}

bool sendSms(const String &number, const String &message)
{
  if (!CELLULAR_ENABLED)
  {
    Serial.println("Cellular disabled in config.h - skipping SMS.");
    return false;
  }

  if (number.length() == 0)
  {
    Serial.println("Cannot send SMS: no emergency contact cached yet.");
    return false;
  }

  // A two-second question that can save sixty.
  //
  // Found on the bench 2026-12-07: when the module browns out mid-transmit it
  // stops answering, and TinyGSM then waits its full 60 s for an
  // acknowledgement that is never coming. On the console that is merely
  // tedious. On the CRASH PATH it is sixty seconds of a rider lying in the
  // road while handleCrash() blocks on a modem that is no longer powered -
  // and the fallback SMS is the branch that exists precisely for when the
  // backend could not be reached, so there is nothing else running.
  //
  // testAT costs milliseconds when the modem is healthy. It is only slow when
  // the answer is already bad.
  // Belt and braces: the loop drains continuously now, but the modem can
  // still have spoken in the last 100 ms, and a half-line of URC sitting in
  // front of the reply is enough to make waitResponse() miss the OK.
  modemDrainUrcs();

  // One silence is not proof of a dead modem - it is also exactly what a
  // module stuck in text entry looks like. Try the escape before giving up.
  if (!modem.testAT(2000))
  {
    Serial.println("No answer - sending ESC in case a previous send left the");
    Serial.println("  module in SMS text-entry mode, then asking once more...");
    modemAbortPendingEntry();
  }

  if (!modem.testAT(2000))
  {
    Serial.println("SMS skipped: the modem is not answering a plain AT.");
    Serial.println("  Not waiting 60 s for an acknowledgement that cannot arrive.");
    // REWRITTEN 2026-12-14. This used to end "The module has stopped running -
    // almost always its supply." It was wrong, and expensively so: the module
    // was running the whole time, registered on LTE, answering every command
    // with a numeric "0" that TinyGSM would not accept (see the ATV1 note in
    // modemInit). A day went into measuring a rail that was never at fault
    // because this line asserted a cause the firmware cannot actually observe.
    Serial.println("  This does NOT establish why. The module may be unpowered, or");
    Serial.println("  running perfectly and answering in a form the library cannot");
    Serial.println("  read. Type  AT  on the bench console: it bypasses TinyGSM and");
    Serial.println("  prints the raw bytes, which tells you which of the two it is.");
    setModemState("NO REPLY");
    return false;
  }

  // The RECIPIENT is masked; the message body is not.
  //
  // That is a deliberate split, not an oversight. The body is what you have
  // to be able to read while developing - the wording, the length against
  // the 160-character limit, whether the maps link survived - and masking it
  // would leave no way to check any of that. But it does carry the rider's
  // name and their coordinates, so a log containing one of these lines is
  // not a log to attach to anything public.
  Serial.printf("Sending SMS to %s: %s\n", maskPhone(number).c_str(), message.c_str());

  bool sent = modem.sendSMS(number, message);
  Serial.println(sent ? "SMS sent successfully." : "SMS send failed.");

  return sent;
}

// Dials a number and returns immediately — does NOT block.
// Call callEnd() when done. Audio played between callStart() and callEnd()
// reaches the far end only on a modem with an analog MIC input wired to
// DFPlayer DAC_R - which the A7670SA does not have. See VOICE_CALL_HAS_CODEC.
bool callStart(const String &number)
{
  if (!CELLULAR_ENABLED)
  {
    Serial.println("Cellular disabled in config.h - skipping emergency call.");
    return false;
  }

  // Refused rather than dialled. This modem can place the call perfectly
  // well; it just cannot put the recording into it, so the TOC would answer
  // to silence. A dispatcher hearing nothing learns less than one reading the
  // fallback SMS, and is likelier to write the line off as a wrong number.
  if (!VOICE_CALL_HAS_CODEC)
  {
    Serial.println("Emergency call skipped: this modem has no analog audio "
                   "codec, so the call would carry silence "
                   "(VOICE_CALL_HAS_CODEC in config.h). The fallback SMS "
                   "still carries the details.");
    return false;
  }

  if (!modem.isNetworkConnected())
  {
    Serial.println("Cannot place emergency call: no cellular registration.");
    return false;
  }

  Serial.printf("Dialling %s...\n", maskPhone(number).c_str());
  bool dialled = modem.callNumber(number);

  if (!dialled)
  {
    Serial.println("Emergency call failed to dial.");
    return false;
  }

  Serial.println("Call dialled. Waiting for answer...");
  return true;
}

// Hangs up the active call.
void callEnd()
{
  modem.callHangup();
  Serial.println("Emergency call ended.");
}
