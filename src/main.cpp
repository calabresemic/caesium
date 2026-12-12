/*
 * Caesium - GPS-disciplined NTP Time Server
 *
 * This firmware implements a precise time source using:
 * - u-blox M10 GNSS module (SparkFun MAX-M10S) for time reference, via UART
 *   at the M10's default 9600 baud, configured with the SparkFun u-blox
 *   GNSS v3 library (Configuration Interface: VALGET/VALSET).
 * - PPS (Pulse Per Second) interrupt for microsecond accuracy
 * - ESP32-PoE-ISO (Olimex) as the microcontroller
 *
 * Architecture:
 * - PPS ISR: Captures esp_timer_get_time() on rising edge (exact second boundary)
 * - PVT Callback: Fires when GPS sends time data via UART, pairs it with PPS
 * - NTP: lwIP raw UDP callback in tcpip_thread (no socket/task overhead)
 * - Core 1: Main loop drives checkUblox() to process UART and trigger callbacks
 */

#include <ETH.h>

#include "log.h"
#include "gps_diag.h"
#include "gnss_sats.h"
#include "net_ready.h"
#include <SparkFun_u-blox_GNSS_v3.h>
#include "config.h"
#include "fallback_ntp.h"
#include "gps_time.h"
#include "mqtt.h"
#include "ntp.h"
#include "ota.h"
#include "settings.h"
#include "status.h"
#include "web.h"

#ifdef TIMEBASE_PULSE
/*
 * Time-base validation pulse (debug builds only). Fires one *served* second
 * after the PPS the NTP path is interpolating from; scoped against the real
 * PPS on GPIO16, a pulse landing late means Caesium is serving slow by that
 * much. Both pins are in the out1 bank, so one write drives them with no skew.
 * Method, wiring and results: TIMEBASE.md.
 */
#include "soc/gpio_struct.h"

#define TIMEBASE_PIN 33     // primary, 2 pins above the PPS on the EXT header
#define TIMEBASE_PIN_ALT 32 // secondary, directly adjacent to the PPS pin
#define TIMEBASE_BIT ((1UL << (TIMEBASE_PIN - 32)) | (1UL << (TIMEBASE_PIN_ALT - 32)))
#define TIMEBASE_ARM_WINDOW_US 2000 // only busy-wait when this close
#define TIMEBASE_PULSE_WIDTH_US 50

static uint32_t timebasePulseCount = 0;

// Cheap to call every loop() iteration; returns immediately in the common case.
static void emitTimebasePulse() {
  static uint32_t lastPulseSec = 0;

  TimeState s;
  getTimeStateAtomic(s);
  if (!s.valid || s.epochSec == lastPulseSec) {
    return;
  }

  // One served second after the reference PPS, using the same calibrated
  // interval that hwTimeToNtp() uses. If the crystal calibration is wrong,
  // this pulse is wrong by exactly the same amount the served time is.
  int64_t target = s.ppsTimeMicros + (int64_t)s.usPerPps;
  int64_t delta = target - esp_timer_get_time();
  if (delta <= 0 || delta > TIMEBASE_ARM_WINDOW_US) {
    return; // too early to arm, or already missed it this second
  }

  lastPulseSec = s.epochSec;
  while (esp_timer_get_time() < target) {
    // Busy-wait, sub-microsecond. Bounded by TIMEBASE_ARM_WINDOW_US.
  }
  GPIO.out1_w1ts.val = TIMEBASE_BIT;
  delayMicroseconds(TIMEBASE_PULSE_WIDTH_US);
  GPIO.out1_w1tc.val = TIMEBASE_BIT;
  timebasePulseCount++;
}
#endif // TIMEBASE_PULSE

// GPS module instance
SFE_UBLOX_GNSS_SERIAL myGNSS;

// UART pins for GNSS module (ESP32-PoE-ISO Serial1)
// TX1=GPIO4 (ESP32 TX -> GNSS RX), RX1=GPIO36 (GNSS TX -> ESP32 RX)
#define GPS_TX_PIN 4
#define GPS_RX_PIN 36
#define GPS_BAUD 9600 // u-blox M10 factory default

// Ethernet connection state
static bool ntpServerStarted = false;

// True once the GPS module has answered and been configured
static bool gpsPresent = false;

bool gpsModuleDetected() { return gpsPresent; }

// Ethernet event handler
void onEthEvent(arduino_event_id_t event) {
  switch (event) {
  case ARDUINO_EVENT_ETH_START:
    Log.println(F("[ETH] Started"));
    ETH.setHostname(settings().hostname);
    break;

  case ARDUINO_EVENT_ETH_CONNECTED:
    Log.println(F("[ETH] Link up"));
    break;

  case ARDUINO_EVENT_ETH_GOT_IP:
    Log.printf("[ETH] Got IP: %s (MAC: %s, %dMbps %s)\n",
                  ETH.localIP().toString().c_str(), ETH.macAddress().c_str(),
                  ETH.linkSpeed(),
                  ETH.fullDuplex() ? "Full Duplex" : "Half Duplex");
    markNetworkUp(true);
    Log.printf("[NET] Letting the network settle for %d s before MQTT and "
               "internet time\n", NETWORK_SETTLE_S);
    if (!ntpServerStarted) {
      initNtpServer();
      ntpServerStarted = true;
    }
    startFallbackNtp();
    startWebServer();
    startMqtt();
    Log.printf("[WEB] Settings page: http://%s/\n",
                  ETH.localIP().toString().c_str());
    break;

  case ARDUINO_EVENT_ETH_LOST_IP:
    markNetworkUp(false);
    Log.println(F("[ETH] Lost IP address"));
    break;

  case ARDUINO_EVENT_ETH_DISCONNECTED:
    markNetworkUp(false);
    Log.println(F("[ETH] Disconnected"));
    break;

  case ARDUINO_EVENT_ETH_STOP:
    Log.println(F("[ETH] Stopped"));
    break;

  default:
    break;
  }
}

// Configure the GPS TimePulse (PPS) output
void configureTimePulse() {
  // Configuration Interface (VALSET) keys; the M10 has no UBX-CFG-TP5.
  Log.println(F("[GPS] Configuring TimePulse (PPS)..."));
  bool ok = myGNSS.newCfgValset(VAL_LAYER_RAM_BBR);
  ok &= myGNSS.addCfgValset(UBLOX_CFG_TP_TP1_ENA, 1);           // enable TIMEPULSE
  ok &= myGNSS.addCfgValset(UBLOX_CFG_TP_PULSE_DEF, 0);         // values are periods
  ok &= myGNSS.addCfgValset(UBLOX_CFG_TP_PULSE_LENGTH_DEF, 1);  // lengths, not ratios
  // Before GNSS lock: 0 us pulse length = no pulse at all
  ok &= myGNSS.addCfgValset(UBLOX_CFG_TP_PERIOD_TP1, 1000000);
  ok &= myGNSS.addCfgValset(UBLOX_CFG_TP_LEN_TP1, 0);
  // After GNSS lock: 1 Hz, 100 ms pulse
  ok &= myGNSS.addCfgValset(UBLOX_CFG_TP_PERIOD_LOCK_TP1, 1000000);
  ok &= myGNSS.addCfgValset(UBLOX_CFG_TP_LEN_LOCK_TP1, 100000);
  ok &= myGNSS.addCfgValset(UBLOX_CFG_TP_SYNC_GNSS_TP1, 1);     // sync to GNSS when available
  ok &= myGNSS.addCfgValset(UBLOX_CFG_TP_USE_LOCKED_TP1, 1);    // use the locked set when locked
  ok &= myGNSS.addCfgValset(UBLOX_CFG_TP_ALIGN_TO_TOW_TP1, 1);  // align to top of second
  ok &= myGNSS.addCfgValset(UBLOX_CFG_TP_POL_TP1, 1);           // rising edge at top of second
  ok &= myGNSS.addCfgValset(UBLOX_CFG_TP_TIMEGRID_TP1, 0);      // UTC time grid
  ok &= myGNSS.sendCfgValset();
  if (ok) {
    Log.println(
        F("[GPS] PPS configured: 1Hz after lock, rising edge aligned to ToS"));
  } else {
    Log.println(F("[GPS] ERROR: Failed to set TimePulse parameters"));
  }
}

// Detect and configure the GPS module. Returns false if it doesn't answer.
static bool setupGps() {
  Log.println(F("[INIT] Connecting to GPS module..."));
  if (!myGNSS.begin(Serial1)) {
    return false;
  }
  Log.println(F("[INIT] GPS module connected via UART"));

  // Configure UART port for UBX protocol only (disable NMEA for efficiency)
  myGNSS.setUART1Output(COM_TYPE_UBX);

  // Set navigation rate to 1Hz (one PVT message per PPS pulse)
  myGNSS.setNavigationFrequency(1);

  // Register PVT callback — the library calls this when a complete,
  // checksum-verified UBX-NAV-PVT packet has been assembled from UART
  if (myGNSS.setAutoPVTcallbackPtr(&pvtCallback)) {
    Log.println(F("[INIT] PVT callback registered"));
  } else {
    Log.println(F("[INIT] WARNING: setAutoPVTcallbackPtr failed!"));
  }

  // Configure PPS output on GPS module
  configureTimePulse();

  // Which constellations are on, and periodic satellite reports
  setupGnssSats(myGNSS);

  gpsPresent = true;
  return true;
}

// setupGps(), and if the module doesn't answer, work out why from the wires
// (logged as [GPSDIAG] and shown on the status page).
static bool findGps() {
  if (setupGps()) return true;
  gpsDiagnoseUart(GPS_RX_PIN, GPS_TX_PIN, GPS_BAUD);
  return false;
}

void setup() {
  delay(500); // Wait for hardware to stabilize

  Serial.begin(115200);
  logBegin(); // before anything is logged: keeps the previous boot's log
  Log.println(F("\n\n========================================"));
  Log.println(F("       Caesium GPS Time Server"));
  Log.println(F("========================================\n"));

  loadSettings();
  const Settings &cfg = settings();
  startOtaHealthCheck();

  if (!cfg.gpsEnabled) {
    Log.println(F("[INIT] GPS turned off in settings; serving internet "
                     "time only"));
    if (!cfg.fallbackEnabled) {
      Log.println(F("[INIT] WARNING: internet fallback is off too, so "
                       "there is no time source. Fix this on the web page."));
    }
  } else {
    // Initialize GPS via UART (Serial1)
    Log.println(F("[INIT] Starting GNSS UART..."));
    Serial1.setRxBufferSize(1024); // room for a NAV-SAT report between loop() passes
    Serial1.begin(GPS_BAUD, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);

    // Initialize PPS interrupt (harmless if no module is attached yet)
    initGpsTime(PPS_PIN);

    if (!findGps()) {
      Log.printf("[INIT] WARNING: GPS module not detected.%s Will look "
                    "for it again every %d s.\n",
                    cfg.fallbackEnabled ? " Serving internet time." : "",
                    GPS_REDETECT_INTERVAL_S);
    }
  }

#ifdef TIMEBASE_PULSE
  pinMode(TIMEBASE_PIN, OUTPUT);
  digitalWrite(TIMEBASE_PIN, LOW);
  pinMode(TIMEBASE_PIN_ALT, OUTPUT);
  digitalWrite(TIMEBASE_PIN_ALT, LOW);
  Log.printf("[INIT] Time-base validation pulse enabled on GPIO%d and GPIO%d\n",
                TIMEBASE_PIN, TIMEBASE_PIN_ALT);
#endif

  // Initialize Ethernet (NTP server starts when we get an IP)
  Log.println(F("[INIT] Starting Ethernet..."));
  Network.onEvent(onEthEvent);
  ETH.begin();

  if (!cfg.dhcp) {
    IPAddress ip, gw, mask, dns1, dns2;
    ip.fromString(cfg.ip);
    gw.fromString(cfg.gateway);
    mask.fromString(cfg.subnet);
    if (!dns1.fromString(cfg.dns1)) dns1 = gw;
    dns2.fromString(cfg.dns2); // stays 0.0.0.0 if blank
    if (ETH.config(ip, gw, mask, dns1, dns2)) {
      Log.printf("[INIT] Static IP %s, gateway %s\n", cfg.ip, cfg.gateway);
    } else {
      Log.println(F("[INIT] ERROR: static IP config rejected, using DHCP"));
    }
  }

  Log.println(F("[INIT] Setup complete\n"));
}

// Report which source is being served, once a minute.
static void logSourceStatus() {
  static int64_t lastLog = 0;
  int64_t now = esp_timer_get_time();
  if (now - lastLog < 60000000LL) {
    return;
  }
  lastLog = now;

  if (isTimeValid()) {
    return; // the GPS path already logs; nothing to add
  }
  FallbackState fb;
  if (getFallbackStateAtomic(fb)) {
    Log.printf("[STATUS] GPS %s; serving internet time as stratum %u "
                  "(from %u.%u.%u.%u, sample %lld s old)\n",
                  !settings().gpsEnabled ? "off"
                  : gpsPresent           ? "not locked"
                                         : "not detected",
                  fb.stratum,
                  fb.refId[0], fb.refId[1], fb.refId[2], fb.refId[3],
                  (long long)((now - fb.syncedAtUs) / 1000000LL));
  } else {
    Log.printf("[STATUS] GPS %s and no internet time yet; clients will "
                  "see us as unsynchronized\n",
                  !settings().gpsEnabled ? "off"
                  : gpsPresent           ? "not locked"
                                         : "not detected");
  }
}

void loop() {
  logSourceStatus();

  if (!gpsPresent) {
    if (!settings().gpsEnabled) {
      vTaskDelay(pdMS_TO_TICKS(100)); // GPS off: nothing for loop() to do
      return;
    }
    // No module yet: look for it now and then, otherwise just idle.
    // The fallback task and NTP server run independently of loop().
    static int64_t lastProbe = 0;
    int64_t now = esp_timer_get_time();
    if (now - lastProbe >= (int64_t)GPS_REDETECT_INTERVAL_S * 1000000LL) {
      lastProbe = now;
      if (findGps()) {
        Log.println(F("[GPS] Module detected, switching to GPS when locked"));
      }
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    return;
  }

  beginUartCycle(); // must precede checkUblox(); see gps_time.h

  // Drive the SparkFun library: read UART bytes and assemble packets,
  // then fire any pending callbacks (e.g. pvtCallback).
  myGNSS.checkUblox();
  myGNSS.checkCallbacks();

  if (ppsTriggered) {
    ppsTriggered = false;

    if (!isTimeValid()) {
      Log.printf("[PPS] #%lu | Waiting for time sync...\n", ppsCount);
    } else {
      // Log crystal calibration every 60 seconds
      static uint32_t lastCalibLog = 0;
      if (ppsCount - lastCalibLog >= 60) {
        lastCalibLog = ppsCount;
        uint32_t cal = getCrystalCalibration();
        if (cal != 0) {
          int32_t driftPpm = (int32_t)cal - 1000000;
          Log.printf("[DRIFT] Crystal: %lu us/pps (%+ld ppm)\n",
                        (unsigned long)cal, (long)driftPpm);
          uint32_t dropped = getDroppedPairingCount();
          if (dropped > 0) {
            Log.printf("[PAIRING] %lu publishes dropped (starved across a "
                          "second boundary)\n",
                          (unsigned long)dropped);
          }
#ifdef TIMEBASE_PULSE
          Log.printf("[TIMEBASE] %lu pulses emitted on GPIO%d+%d\n",
                        (unsigned long)timebasePulseCount, TIMEBASE_PIN,
                        TIMEBASE_PIN_ALT);
#endif
        }
      }
    }
  }

  // After a successful PPS+PVT sync, the UART is idle for ~900ms.
  // This is the safe window for additional UART polls that would
  // otherwise block checkUblox().
  if (consumeSyncEvent()) {
    static uint32_t lastLeapPoll = 0;
    if (ppsCount - lastLeapPoll >= 3600) {
      lastLeapPoll = ppsCount;
      int32_t timeToEvent;
      uint8_t li = myGNSS.getLeapIndicator(timeToEvent);
      if (li <= 2) {
        setLeapIndicator(li);
        if (li > 0) {
          Log.printf("[LEAP] Warning: leap second %s in %ld seconds\n",
                        li == 1 ? "insert" : "delete", (long)timeToEvent);
        }
      }
    }
  }

#ifdef TIMEBASE_PULSE
  emitTimebasePulse();
#endif

#ifdef STARVE_TEST
  /*
   * Deliberately starve loop() across a second boundary to exercise the
   * PPS/PVT pairing guards. Never ship this. Stalling 1050ms every ~6s walks
   * the resume phase forward 50ms each time, sweeping the narrow window
   * instead of waiting to hit it by luck.
   */
  static uint32_t lastStarveAt = 0;
  if (ppsCount - lastStarveAt >= 6) {
    lastStarveAt = ppsCount;
    delay(1050);
  }
#endif

  // Yield briefly so other FreeRTOS tasks can run
  vTaskDelay(1);
}
