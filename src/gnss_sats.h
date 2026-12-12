#ifndef GNSS_SATS_H
#define GNSS_SATS_H

#include <stdint.h>
#include <SparkFun_u-blox_GNSS_v3.h>

// The constellations a u-blox M10 can track.
enum GnssConstellation {
  GNSS_GPS,
  GNSS_GALILEO,
  GNSS_BEIDOU,
  GNSS_GLONASS,
  GNSS_QZSS,
  GNSS_SBAS,
  GNSS_COUNT
};

struct ConstellationInfo {
  const char *name;
  bool enabled; // turned on in the module's configuration
  uint8_t used; // satellites used in the fix
  uint8_t heard; // satellites with a signal (C/N0 > 0)
  uint8_t cno;  // average signal strength of the used satellites, dB-Hz
};

/** NAV-SAT report every this many navigation epochs (seconds at 1 Hz). */
#define GNSS_SAT_REPORT_EPOCHS 10

/** Read which constellations are enabled (VALGET), then turn on periodic
 *  UBX-NAV-SAT reports. Call once the module has answered. */
void setupGnssSats(SFE_UBLOX_GNSS_SERIAL &gnss);

/** NAV-SAT callback for the SparkFun library. Runs on the loop() task. */
void satCallback(UBX_NAV_SAT_data_t *sat);

/** Copy the latest per-constellation counts. Returns false if no NAV-SAT
 *  report has arrived in the last 30 s; `enabled` is filled in regardless. */
bool getConstellations(ConstellationInfo out[GNSS_COUNT]);

/** One-line summary of the satellites used, e.g. "GPS 7, Galileo 6,
 *  BeiDou 5". Empty if there is no recent report. */
void gnssUsedSummary(char *out, size_t len);

#endif // GNSS_SATS_H
