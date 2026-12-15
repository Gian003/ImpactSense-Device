// Modem-only bring-up console.
//
// WHAT THIS IS. A build in which the A7670SA is the ONLY thing that exists.
// No MPU6050, no GPS, no DFPlayer, no microphone, no WiFi, no backend, no
// crash detection - none of it is even compiled, let alone initialised. The
// ESP32 does two jobs: it runs one health sweep against the modem, then gets
// out of the way and becomes a wire between the USB monitor and the modem's
// UART so you can type AT commands at it directly.
//
// WHY A SEPARATE BUILD RATHER THAN FLAGS. The main firmware has no per-module
// enable flags, and adding seven of them to answer one question would leave
// seven new ways for the real build to be misconfigured later. More to the
// point, half the things that make "is the modem working?" hard to answer are
// the other modules: a DFPlayer pulling the rail down at init, an I2C scan
// that blocks, a WiFi connect that eats fifteen seconds before the modem is
// ever addressed. Compiling them out removes the question entirely.
//
//   pio run -e modem -t upload       build and flash this
//   pio device monitor -e modem      then watch
//   pio run -e esp32dev -t upload    put the real firmware back
//
// WIRING FOR THIS TEST - read before powering anything:
//
//   * The modem's U (VCC) and G come from the MT3608 at 5.10 V, fed from the
//     cell. NOTHING from the MT3608 touches the ESP32 header. The ESP32 is on
//     USB. They share only GND, which is mandatory.
//   * The LTE antenna is on the socket marked LTE. Not GPS, not BT. Never
//     power the module with no antenna on LTE.
//   * The 1000 uF sits across the modem's own U and G, leads short.
//   * modem T -> ESP32 GPIO 26, modem R -> ESP32 GPIO 27. They cross.
//
// The BK-7670's PWRKEY is shorted to GND through R104, so the board starts by
// itself as soon as VCC is live. There is nothing to pulse.

#include <Arduino.h>

#include "config.h"

static HardwareSerial Modem(1);

// 115200 is the BK-7670's documented default and is tried first. The rest are
// here because a modem answering at a rate the port is not opened at looks
// exactly like a dead modem, and that has cost this project a day before.
static const uint32_t BAUD_CANDIDATES[] = {115200, 9600, 57600, 38400, 19200, 4800};

static uint32_t activeBaud = 0;
static String lastReply;

// What the sweep learned, for the verdict at the end.
static bool sawModem = false;
static bool sawSim = false;
static bool sawSignal = false;
static bool sawRegistration = false;
static bool sawGnss = false;
static int lastRssi = 99;

// *ATREADY: 1 is the module announcing "I have finished booting". Exactly one
// of them at the start of a sweep is normal. More than one means the module
// rebooted part-way through, and every reading taken after that point is from
// a module that was still coming up - which is how a healthy SIM reports
// "SIM busy" and a working antenna reports signal 99. A reboot loop has to be
// said out loud, because every other line in the sweep becomes a lie.
static int atReadyCount = 0;

/** True once a bare numeric result code (ATV0) has been seen. */
static bool sawNumericCodes = false;

// ---------------------------------------------------------------------------
// plumbing
// ---------------------------------------------------------------------------

static void echoLine(const String &line)
{
  if (line.length() == 0)
  {
    return;
  }
  Serial.print("    ");
  Serial.println(line);
}

/** Sends one command and collects the reply until OK/ERROR or timeout. */
static String ask(const char *cmd, uint32_t timeoutMs = 3000)
{
  while (Modem.available())
  {
    Modem.read();
  }

  Serial.print("  > ");
  Serial.println(cmd);
  Modem.print(cmd);
  Modem.print("\r\n");

  String reply;
  String line;
  const uint32_t deadline = millis() + timeoutMs;

  while ((int32_t)(millis() - deadline) < 0)
  {
    while (Modem.available())
    {
      const char c = (char)Modem.read();
      if (c == '\n' || c == '\r')
      {
        line.trim();
        if (line.length() > 0)
        {
          echoLine(line);
          if (line.startsWith("*ATREADY"))
          {
            atReadyCount++;
          }
          reply += line;
          reply += '\n';
          // Numeric result codes (ATV0) count as terminators too.
          //
          // ADDED 2026-12-14, after the sweep printed "NO ANSWER AT ANY RATE"
          // and "This is power or wiring" at a module that had plainly
          // replied: the log showed a bare "0" come back to every AT at
          // 115200 and silence at every other rate. "0" IS the answer - it
          // is the numeric form of OK, which is what the module sends once
          // something has put it in ATV0. Because "0" matched none of the
          // verbose terminators below, ask() sat out its whole timeout and
          // findBaud() then declared the modem dead.
          //
          // 0 = OK, 4 = ERROR. Both are whole lines on their own.
          if (line == "OK" || line == "0" ||
              line.startsWith("ERROR") || line == "4" ||
              line.startsWith("+CME ERROR") || line.startsWith("+CMS ERROR"))
          {
            if (line == "0" || line == "4")
            {
              Serial.println("    ^ that is a NUMERIC result code: the module is in");
              Serial.println("      ATV0 mode, where 0 means OK and 4 means ERROR.");
              Serial.println("      It is answering fine. Send ATV1 to get words back.");
              sawNumericCodes = true;
            }
            lastReply = reply;
            return reply;
          }
        }
        line = "";
      }
      else
      {
        line += c;
      }
    }
    delay(5);
  }

  if (reply.length() == 0)
  {
    Serial.println("    (no reply)");
  }
  lastReply = reply;
  return reply;
}

/** Walks the candidate rates until one answers AT. 0 = none did. */
static uint32_t findBaud()
{
  for (size_t i = 0; i < sizeof(BAUD_CANDIDATES) / sizeof(BAUD_CANDIDATES[0]); i++)
  {
    const uint32_t baud = BAUD_CANDIDATES[i];
    Serial.print("  trying ");
    Serial.print(baud);
    Serial.println(" baud...");

    Modem.end();
    delay(60);
    Modem.begin(baud, SERIAL_8N1, GSM_RX_PIN, GSM_TX_PIN);
    delay(250);

    for (int attempt = 0; attempt < 3; attempt++)
    {
      const String reply = ask("AT", 900);
      if (reply.indexOf("OK") >= 0 || reply == "0\n")
      {
        return baud;
      }
    }
  }
  return 0;
}

/** Pulls the first integer that follows `key` out of the last reply. */
static int valueAfter(const String &text, const char *key, int occurrence = 0)
{
  int at = text.indexOf(key);
  if (at < 0)
  {
    return -1;
  }
  at += strlen(key);

  for (int skipped = 0; skipped < occurrence; skipped++)
  {
    at = text.indexOf(',', at);
    if (at < 0)
    {
      return -1;
    }
    at++;
  }

  while (at < (int)text.length() && (text[at] == ' ' || text[at] == ','))
  {
    at++;
  }

  int value = 0;
  bool any = false;
  while (at < (int)text.length() && isdigit((unsigned char)text[at]))
  {
    value = value * 10 + (text[at] - '0');
    any = true;
    at++;
  }
  return any ? value : -1;
}

static void heading(const char *text)
{
  Serial.println();
  Serial.print("== ");
  Serial.println(text);
}

// ---------------------------------------------------------------------------
// the sweep
// ---------------------------------------------------------------------------

static void checkIdentity()
{
  heading("1. Is anything there?");
  activeBaud = findBaud();

  if (activeBaud == 0)
  {
    Serial.println();
    Serial.println("  NO ANSWER AT ANY RATE.");
    Serial.println("  Before suspecting the module, check in this order:");
    Serial.println("    a. Is 5.10 V actually present across the modem's U and G,");
    Serial.println("       measured AT THE MODULE, with the cell in?");
    Serial.println("    b. Is the green NETLIGHT doing anything at all? Dark means");
    Serial.println("       no power reached it. Blinking means it is alive and this");
    Serial.println("       is a wiring or UART fault, not a dead board.");
    Serial.println("    c. T and R cross. modem T -> GPIO 26, modem R -> GPIO 27.");
    Serial.println("       Swapped is the single most common cause.");
    Serial.println("    d. Is GND shared between the modem and the ESP32?");
    return;
  }

  sawModem = true;
  Serial.print("  ANSWERED at ");
  Serial.print(activeBaud);
  Serial.println(" baud.");
  if (activeBaud != GSM_BAUD)
  {
    Serial.print("  NOTE: config.h GSM_BAUD is ");
    Serial.print(GSM_BAUD);
    Serial.println(" - change it to the rate above, or the real firmware");
    Serial.println("  will see this same modem as dead.");
  }

  // Put the module back into verbose result codes before anything else runs.
  //
  // ADDED 2026-12-14. Found in ATV0 on the bench: it was answering every
  // command with a bare "0" instead of "OK". Nothing in this firmware or in
  // TinyGSM sends ATV0 - TinyGSM's initImpl() sends only ATE0 - so the module
  // was holding that state at runtime, and an ESP32 reset cannot clear it
  // because R104 straps PWRKEY low and the module never reboots with us.
  //
  // It matters far more than it looks. TinyGSM's waitResponse() matches the
  // literal string "OK", so in ATV0 EVERY command it sends times out against
  // a module that is answering perfectly - testAT included. That is enough on
  // its own to make the real firmware report a healthy registered modem as
  // not responding.
  //
  // ATV1 is harmless when the module is already verbose, so it is sent
  // unconditionally rather than only when sawNumericCodes is set.
  if (sawNumericCodes)
  {
    Serial.println();
    Serial.println("  The module was in ATV0 (numeric result codes). Sending ATV1");
    Serial.println("  to put the words back - TinyGSM matches on the text \"OK\" and");
    Serial.println("  cannot talk to a module in ATV0 at all.");
  }
  ask("ATV1");

  ask("ATI");
  ask("AT+CGMM");
  ask("AT+CGMR");
  ask("AT+CGSN");
}

static void checkSim()
{
  heading("2. Is the SIM seen?");

  // "+CME ERROR: SIM busy" is not a missing SIM - it is the module saying it
  // has not finished reading the card yet, which is normal for the first few
  // seconds after boot. The old code took it as the else branch and printed
  // "NO SIM" over a perfectly good card, then sent the reader off to reseat
  // hardware that was never the problem. Ask again instead.
  String pin = ask("AT+CPIN?", 6000);
  for (int tries = 0; tries < 5 && pin.indexOf("SIM busy") >= 0; tries++)
  {
    Serial.println("    SIM busy - still initialising, asking again in 2 s...");
    delay(2000);
    pin = ask("AT+CPIN?", 6000);
  }

  if (pin.indexOf("READY") >= 0)
  {
    sawSim = true;
    Serial.println("  SIM READY.");
    ask("AT+CICCID", 4000);
    ask("AT+CNUM", 4000);
  }
  else if (pin.indexOf("SIM PIN") >= 0)
  {
    Serial.println("  SIM IS PIN-LOCKED. Disable the PIN on a phone first.");
  }
  else if (pin.indexOf("SIM busy") >= 0)
  {
    Serial.println("  SIM STILL BUSY after five tries. That is not a missing card:");
    Serial.println("  it is a module that keeps restarting before it can read one.");
    Serial.println("  Check the supply and the antenna socket before the SIM.");
  }
  else
  {
    Serial.println("  NO SIM. Check it is a nano SIM, seated in SIM1, and the");
    Serial.println("  right way up - the holder takes it upside down happily and");
    Serial.println("  then reports this exact error forever.");
  }
}

static void watchNetwork(uint32_t seconds)
{
  heading("3. Antenna and network");
  Serial.print("  Watching for up to ");
  Serial.print(seconds);
  Serial.println(" s. A cold module can take 30-60 s to find a cell.");

  const uint32_t deadline = millis() + seconds * 1000UL;

  while ((int32_t)(millis() - deadline) < 0)
  {
    // AT+CSQ IS NOT ASKED IN THIS LOOP ANY MORE. REMOVED 2026-12-14.
    //
    // Two sweeps in a row, on a module registered on Globe LTE the whole
    // time, went exactly like this:
    //
    //     > AT+CSQ      (no reply)        > AT+CEREG?   (no reply)
    //     > AT+CSQ      (no reply)        > AT+CEREG?   (no reply)
    //     > AT+CSQ      (no reply)        > AT+CEREG?   (no reply)
    //     > AT+CSQ      +CME ERROR: AT command timeout
    //     > AT+CEREG?   +CEREG: 0,1   <- answered instantly, the first time it
    //                                    was asked after CSQ finally cleared
    //
    // A stuck CSQ blocks the entire AT channel. Not one of those CEREGs was a
    // module failing to answer - it was a module that could not get a word in
    // while CSQ sat in front of it. Asking CSQ FIRST, every four seconds, was
    // manufacturing the silence this section then reported, and spending ~40 s
    // of bench time per sweep to do it.
    //
    // Nothing is lost. CSQ cannot say anything CEREG does not: a module cannot
    // attach to a cell it cannot hear, so registration already proves there is
    // usable signal, and AT+CPSI? gives the real figures with band and cell.
    // MODEM_A7670SA.md has said "AT+CSQ is unreliable on this family, use
    // AT+CPSI?" since the module swap.
    //
    // It is asked once at the END of this section, labelled, so the reading is
    // on record - never as the thing the loop waits on.
    const String ereg = ask("AT+CEREG?", 2500);
    const int stat = valueAfter(ereg, "+CEREG:", 1);
    switch (stat)
    {
    case 1:
      Serial.println("    LTE: REGISTERED (home network).");
      sawRegistration = true;
      sawSignal = true; // attaching to a cell is proof it can hear one
      break;
    case 5:
      Serial.println("    LTE: REGISTERED (roaming).");
      sawRegistration = true;
      sawSignal = true;
      break;
    case 2:
      Serial.println("    LTE: searching...");
      break;
    case 3:
      Serial.println("    LTE: REGISTRATION DENIED. The network refused this SIM.");
      break;
    case 0:
      Serial.println("    LTE: not searching. Check the SIM has LTE data enabled.");
      break;
    default:
      break;
    }

    if (sawRegistration)
    {
      break;
    }

    Serial.println();
    delay(4000);
  }

  ask("AT+COPS?", 8000);
  ask("AT+CPSI?", 4000);

  // CSQ last, and once. On this module it either answers or it jams the
  // channel for ~40 s; asked here, a jam costs the sweep nothing, because
  // every reading that matters has already been taken.
  Serial.println("  CSQ last, for the record only - it is unreliable on this");
  Serial.println("  family and nothing above depended on it:");
  {
    const String csqReply = ask("AT+CSQ", 10000);
    const int rssi = valueAfter(csqReply, "+CSQ:");
    lastRssi = rssi;
    if (rssi >= 0 && rssi != 99)
    {
      Serial.printf("    signal %d/31 (about %d dBm).\n", rssi, -113 + 2 * rssi);
      sawSignal = true;
    }
    else if (sawRegistration)
    {
      Serial.println("    No usable CSQ - and it does not matter. The module is");
      Serial.println("    REGISTERED, which it could not be if it heard no tower.");
      Serial.println("    AT+CPSI? above is the reading to trust.");
    }
  }
}

static void checkGnss()
{
  heading("4. Does this module have its own GNSS?");
  Serial.println("  (Answers the open question in MODEM_A7670SA.md Part 7.)");

  const String on = ask("AT+CGNSSPWR=1", 6000);
  if (on.indexOf("OK") < 0)
  {
    Serial.println("  No GNSS on this variant. The NEO-6M stays. Nothing is wrong.");
    return;
  }

  sawGnss = true;
  Serial.println("  GNSS powered. Giving it 20 s for a first fix - indoors it");
  Serial.println("  will almost certainly report empty fields, which only means");
  Serial.println("  no sky, not no receiver.");
  delay(20000);
  ask("AT+CGPSINFO", 6000);
  ask("AT+CGNSSPWR=0", 4000);
}

static void verdict()
{
  heading("VERDICT");

  // When nothing answered, every later check is UNKNOWN, not NO. Printing
  // "has its own GNSS: NO" after a silent sweep is not a result - it is a
  // fabricated one, and this build had already printed exactly that over a
  // module that was independently known to HAVE a GNSS receiver. A line the
  // sweep could not test says so.
  const char *unknown = "--   (not reached)";

  Serial.print("  modem answers AT .......... ");
  Serial.println(sawModem ? "YES" : "NO");
  Serial.print("  SIM detected .............. ");
  Serial.println(!sawModem ? unknown : (sawSim ? "YES" : "NO"));
  Serial.print("  hears a tower ............. ");
  Serial.println(!sawModem ? unknown : (sawSignal ? "YES" : "NO  (signal 99)"));
  Serial.print("  registered on a network ... ");
  Serial.println(!sawModem ? unknown : (sawRegistration ? "YES" : "NO"));
  Serial.print("  has its own GNSS .......... ");
  Serial.println(!sawModem ? unknown : (sawGnss ? "YES" : "NO"));

  Serial.print("  stayed up throughout ...... ");
  // Same trap: atReadyCount is 0 when the port is silent, which is not the
  // same as a module that stayed up. It only means nothing was heard.
  Serial.println(!sawModem ? unknown : (atReadyCount > 1 ? "NO  (rebooted)" : "YES"));

  Serial.println();
  if (atReadyCount > 1)
  {
    Serial.printf("  THE MODULE REBOOTED %d TIMES DURING THIS SWEEP.\n", atReadyCount - 1);
    Serial.println("  Read nothing else above as a result: a module that keeps");
    Serial.println("  restarting reports a good SIM as \"SIM busy\" and a good");
    Serial.println("  antenna as signal 99, because it never stays up long enough");
    Serial.println("  to finish either job. Fix this first, then re-run RETEST.");
    Serial.println();
    Serial.println("  In order of likelihood:");
    Serial.println("  1. ANTENNA ON THE WRONG u.FL SOCKET. The board has three:");
    Serial.println("     LTE, GPS and BT. On GPS, the LTE transmitter is driving");
    Serial.println("     an open circuit, and the reflected power both deafens the");
    Serial.println("     module and spikes its current. Move it to LTE.");
    Serial.println("  2. NO BULK CAPACITOR. The 1000uF belongs across the modem's");
    Serial.println("     OWN U and G pads. Searching for a cell is the heaviest");
    Serial.println("     thing it does, and without the cap the rail sags below");
    Serial.println("     the 5.0 V it needs and it browns out.");
    Serial.println("  3. THE SUPPLY CANNOT HOLD 2 A. Try a wall charger rather");
    Serial.println("     than a power bank - a bank can also cut out on low load.");
    return;
  }

  if (sawRegistration)
  {
    Serial.println("  The modem works. CELLULAR_ENABLED is already true, so just");
    Serial.println("  flash the real firmware:  pio run -t upload");
    Serial.println("  Then SMS CONFIRM on that console is the end-to-end test.");
  }
  else if (sawSignal)
  {
    Serial.println("  The radio works and the antenna works; registration is the");
    Serial.println("  remaining step. Usually the SIM: not activated, no data");
    Serial.println("  plan, or the wrong SIM_CARRIER / APN.");
  }
  else if (sawModem)
  {
    Serial.println("  The module is alive but deaf. That is an antenna problem");
    Serial.println("  far more often than a module problem. Check the pigtail is");
    Serial.println("  on LTE and not GPS, and that it is seated square.");
  }
  else
  {
    Serial.println("  Nothing answered. This is power or wiring. See the list");
    Serial.println("  printed above - do not conclude the module is dead yet.");
  }
}

static void runSweep()
{
  checkIdentity();
  if (!sawModem)
  {
    verdict();
    return;
  }
  checkSim();
  watchNetwork(90);
  checkGnss();
  verdict();
}

// ---------------------------------------------------------------------------

static void banner()
{
  Serial.println();
  Serial.println("=====================================================");
  Serial.println(" ImpactSense - MODEM ONLY");
  Serial.println("=====================================================");
  Serial.println(" Nothing else is compiled into this build. No sensors,");
  Serial.println(" no audio, no WiFi, no backend. If something misbehaves");
  Serial.println(" here, it is the modem, its supply, or its wiring.");
  Serial.println();
  Serial.print(" UART1   modem T -> GPIO ");
  Serial.print(GSM_RX_PIN);
  Serial.print(" , modem R -> GPIO ");
  Serial.println(GSM_TX_PIN);
  Serial.print(" Expect  ");
  Serial.print(GSM_BAUD);
  Serial.println(" baud (config.h GSM_BAUD)");
  Serial.println();
  Serial.println(" Antenna on LTE. 5.10 V at the modem's U and G, from the");
  Serial.println(" MT3608, NOT from the ESP32 header. Shared GND.");
  Serial.println("=====================================================");
}

void setup()
{
  Serial.begin(115200);
  delay(1200);

  banner();

  Serial.println();
  Serial.println("Giving the module 3 s to finish its own boot...");
  delay(3000);

  runSweep();

  Serial.println();
  Serial.println("-----------------------------------------------------");
  Serial.println(" PASSTHROUGH. Type AT commands; they go straight to the");
  Serial.println(" modem and its replies come straight back.");
  Serial.println();
  Serial.println("   AT              is it alive");
  Serial.println("   AT+CSQ          signal, 99 is a FAIL");
  Serial.println("   AT+CEREG?       LTE registration, want ,1 or ,5");
  Serial.println("   AT+COPS=?       full network scan, takes up to 2 min");
  Serial.println("   AT+CPSI?        band and cell actually in use");
  Serial.println();
  Serial.println(" Local commands (not sent to the modem):");
  Serial.println("   RETEST          run the whole sweep again");
  Serial.println("-----------------------------------------------------");
}

void loop()
{
  static String typed;

  while (Serial.available())
  {
    const char c = (char)Serial.read();
    if (c == '\n' || c == '\r')
    {
      typed.trim();
      if (typed.equalsIgnoreCase("RETEST"))
      {
        sawModem = sawSim = sawSignal = sawRegistration = sawGnss = false;
        runSweep();
      }
      else if (typed.length() > 0)
      {
        Modem.print(typed);
        Modem.print("\r\n");
      }
      typed = "";
    }
    else
    {
      typed += c;
    }
  }

  while (Modem.available())
  {
    Serial.write(Modem.read());
  }
}
