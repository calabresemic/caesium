/**
 * GPS wiring diagnosis: when the module doesn't answer, work out why from
 * what is (or isn't) on the wires, so a board mounted out of reach can be
 * debugged from the Logs page.
 *
 * Step 1: with the UART released, sample both pins as plain inputs for a bit
 *         over a second (the module sends a burst of NMEA every second) and
 *         count edges. This needs no baud rate and also catches swapped wires.
 * Step 2: if the RX pin is toggling, open the UART at each likely baud rate
 *         and look for NMEA ("$G...") or UBX (0xB5 0x62) traffic.
 */
#include <Arduino.h>
#include "gps_diag.h"
#include "log.h"

namespace {

struct LineActivity {
  uint32_t edges;   // level changes seen
  uint32_t highPct; // share of samples reading high
};

struct ByteScan {
  uint32_t bytes, printable, nmea, ubx;
};

enum Verdict {
  V_NONE,
  V_OTHER_BAUD,  // readable at a different baud rate: switching to it
  V_NO_ANSWER,   // module talks, but doesn't answer our commands
  V_SWAPPED,     // traffic on the ESP's TX pin instead of RX
  V_NOISE,       // RX toggles but nothing readable at any baud rate
  V_IDLE_HIGH,   // RX connected to something idle (high) that never sends
  V_SILENT_LOW,  // RX low, no traffic: wire not reaching it / no power
};

const uint32_t kSampleMs = 1200;
const uint32_t kScanMs = 1300;
const uint32_t kActiveEdges = 20;
const int64_t kRepeatUs = 10LL * 60 * 1000000; // re-log a steady verdict every 10 min

char summary[160] = "";
Verdict lastVerdict = V_NONE;
int64_t lastLoggedUs = 0;

// GPIO34-39 have no internal pulls; elsewhere a pull-down keeps an
// undriven wire from picking up noise that would look like traffic.
LineActivity sampleLine(int pin, uint32_t ms) {
  pinMode(pin, pin >= 34 ? INPUT : INPUT_PULLDOWN);
  uint32_t edges = 0, high = 0, total = 0;
  int last = digitalRead(pin);
  uint32_t start = millis(), lastYield = start;
  while (millis() - start < ms) {
    int v = digitalRead(pin);
    total++;
    if (v) high++;
    if (v != last) {
      edges++;
      last = v;
    }
    if (millis() - lastYield >= 100) { // let lower-priority tasks breathe
      vTaskDelay(1);
      lastYield = millis();
    }
  }
  return {edges, total ? (uint32_t)((uint64_t)high * 100 / total) : 0};
}

ByteScan scanBaud(int rxPin, int txPin, uint32_t baud) {
  Serial1.end();
  Serial1.begin(baud, SERIAL_8N1, rxPin, txPin);
  ByteScan s = {0, 0, 0, 0};
  int prev = -1;
  uint32_t start = millis();
  while (millis() - start < kScanMs) {
    while (Serial1.available() > 0) {
      int c = Serial1.read();
      if (c < 0) break;
      s.bytes++;
      if ((c >= 0x20 && c < 0x7f) || c == '\r' || c == '\n') s.printable++;
      if (prev == '$' && c == 'G') s.nmea++;
      if (prev == 0xB5 && c == 0x62) s.ubx++;
      prev = c;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  return s;
}

bool readable(const ByteScan &s) {
  bool nmea = s.nmea >= 2 && s.bytes >= 20 && s.printable * 10 >= s.bytes * 9;
  return nmea || s.ubx >= 2;
}

const char *lineName(const LineActivity &a) {
  if (a.edges >= kActiveEdges) return "data";
  if (a.highPct >= 95) return "idle high";
  if (a.highPct <= 5) return "low";
  return "noisy";
}

} // namespace

const char *gpsDiagSummary() { return summary; }

uint32_t gpsDiagnoseUart(int rxPin, int txPin, uint32_t baud) {
  // Step 1: raw line activity, UART released so neither pin is driven.
  Serial1.end();
  LineActivity rx = sampleLine(rxPin, kSampleMs);
  LineActivity tx = sampleLine(txPin, kSampleMs);

  // Step 2: look for readable traffic on RX.
  uint32_t found = 0;
  uint32_t scanned[4];
  ByteScan scans[4];
  int nScans = 0;
  if (rx.edges >= kActiveEdges) {
    const uint32_t tryBauds[] = {baud, 38400, 9600, 115200};
    for (uint32_t b : tryBauds) {
      bool dup = false;
      for (int i = 0; i < nScans; i++) dup |= scanned[i] == b;
      if (dup) continue;
      scanned[nScans] = b;
      scans[nScans] = scanBaud(rxPin, txPin, b);
      if (readable(scans[nScans++])) {
        found = b;
        break;
      }
    }
  }

  Serial1.end();
  Serial1.begin(found ? found : baud, SERIAL_8N1, rxPin, txPin);

  Verdict v;
  if (found && found != baud) {
    v = V_OTHER_BAUD;
    snprintf(summary, sizeof(summary),
             "Module is sending at %lu baud, not %lu: switching to %lu",
             (unsigned long)found, (unsigned long)baud, (unsigned long)found);
  } else if (found) {
    v = V_NO_ANSWER;
    snprintf(summary, sizeof(summary),
             "Module is sending (heard it at %lu baud) but doesn't answer: "
             "check the ESP TX wire (UEXT pin 3, GPIO%d) to the GPS RX pin",
             (unsigned long)found, txPin);
  } else if (rx.edges < kActiveEdges && tx.edges >= kActiveEdges) {
    v = V_SWAPPED;
    snprintf(summary, sizeof(summary),
             "Data is arriving on GPIO%d, the ESP's TX pin: TX and RX are "
             "swapped. Swap the two data wires", txPin);
  } else if (rx.edges >= kActiveEdges) {
    v = V_NOISE;
    snprintf(summary, sizeof(summary),
             "Signal on GPIO%d but not readable at 9600/38400/115200 baud: "
             "loose wire, missing ground, or not a u-blox UART", rxPin);
  } else if (rx.highPct >= 95) {
    v = V_IDLE_HIGH;
    snprintf(summary, sizeof(summary),
             "GPIO%d is connected (idle high) but nothing is being sent: is "
             "it wired to the GPS TX pin, and is the GPS powered?", rxPin);
  } else {
    v = V_SILENT_LOW;
    snprintf(summary, sizeof(summary),
             "No signal on GPIO%d: the GPS TX wire isn't reaching UEXT pin 4, "
             "or the GPS has no power", rxPin);
  }

  int64_t now = esp_timer_get_time();
  if (v != lastVerdict || now - lastLoggedUs >= kRepeatUs) {
    lastVerdict = v;
    lastLoggedUs = now;
    Log.printf("[GPSDIAG] GPIO%d (ESP RX <- GPS TX): %s, %lu edges, %lu%% high\n",
               rxPin, lineName(rx), (unsigned long)rx.edges,
               (unsigned long)rx.highPct);
    Log.printf("[GPSDIAG] GPIO%d (ESP TX -> GPS RX): %s, %lu edges, %lu%% high\n",
               txPin, lineName(tx), (unsigned long)tx.edges,
               (unsigned long)tx.highPct);
    for (int i = 0; i < nScans; i++) {
      Log.printf("[GPSDIAG] %6lu baud: %lu bytes, %lu%% printable, %lu NMEA "
                 "starts, %lu UBX syncs\n",
                 (unsigned long)scanned[i], (unsigned long)scans[i].bytes,
                 (unsigned long)(scans[i].bytes
                                     ? scans[i].printable * 100 / scans[i].bytes
                                     : 0),
                 (unsigned long)scans[i].nmea, (unsigned long)scans[i].ubx);
    }
    Log.printf("[GPSDIAG] %s\n", summary);
  }
  return found;
}
