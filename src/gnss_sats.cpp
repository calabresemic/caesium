/**
 * Which constellations the M10 is using, from UBX-NAV-SAT.
 *
 * NAV-SAT lists every satellite the receiver knows about, with its
 * constellation, signal strength and whether it is used in the fix. We ask
 * for it every GNSS_SAT_REPORT_EPOCHS seconds: at 9600 baud a report with
 * ~30 satellites takes ~0.4 s of UART time, so once a second would crowd the
 * NAV-PVT that timing depends on. UBX sends NAV-PVT (01 07) before NAV-SAT
 * (01 35) within an epoch, so the timing message is never delayed by it.
 */
#include <Arduino.h>
#include "gnss_sats.h"
#include "log.h"

namespace {

const char *const NAMES[GNSS_COUNT] = {"GPS",     "Galileo", "BeiDou",
                                       "GLONASS", "QZSS",    "SBAS"};
const uint32_t ENABLE_KEYS[GNSS_COUNT] = {
    UBLOX_CFG_SIGNAL_GPS_ENA, UBLOX_CFG_SIGNAL_GAL_ENA,
    UBLOX_CFG_SIGNAL_BDS_ENA, UBLOX_CFG_SIGNAL_GLO_ENA,
    UBLOX_CFG_SIGNAL_QZSS_ENA, UBLOX_CFG_SIGNAL_SBAS_ENA};

const int64_t kStaleUs = 30LL * 1000000;
const int64_t kLogEveryUs = 10LL * 60 * 1000000; // re-log an unchanged mix

portMUX_TYPE satMux = portMUX_INITIALIZER_UNLOCKED;
ConstellationInfo latest[GNSS_COUNT];
bool enabledFlags[GNSS_COUNT];
int64_t latestAtUs = 0;

// u-blox gnssId -> our index (-1 = not an M10 constellation)
int indexFor(uint8_t gnssId) {
  switch (gnssId) {
  case 0: return GNSS_GPS;
  case 1: return GNSS_SBAS;
  case 2: return GNSS_GALILEO;
  case 3: return GNSS_BEIDOU;
  case 5: return GNSS_QZSS;
  case 6: return GNSS_GLONASS;
  default: return -1;
  }
}

void summarize(const ConstellationInfo info[GNSS_COUNT], char *out,
               size_t len) {
  size_t n = 0;
  out[0] = '\0';
  for (int i = 0; i < GNSS_COUNT && n < len; i++) {
    if (!info[i].used) continue;
    n += snprintf(out + n, len - n, "%s%s %u", n ? ", " : "", info[i].name,
                  info[i].used);
  }
}

} // namespace

void setupGnssSats(SFE_UBLOX_GNSS_SERIAL &gnss) {
  char on[96] = "", off[96] = "";
  size_t nOn = 0, nOff = 0;
  for (int i = 0; i < GNSS_COUNT; i++) {
    uint8_t v = 0;
    bool ok = gnss.getVal8(ENABLE_KEYS[i], &v);
    bool en = ok && v;
    portENTER_CRITICAL(&satMux);
    enabledFlags[i] = en;
    portEXIT_CRITICAL(&satMux);
    if (!ok) {
      nOff += snprintf(off + nOff, sizeof(off) - nOff, "%s%s (unreadable)",
                       nOff ? ", " : "", NAMES[i]);
    } else if (en) {
      nOn += snprintf(on + nOn, sizeof(on) - nOn, "%s%s", nOn ? ", " : "",
                      NAMES[i]);
    } else {
      nOff += snprintf(off + nOff, sizeof(off) - nOff, "%s%s",
                       nOff ? ", " : "", NAMES[i]);
    }
  }
  Log.printf("[GNSS] Constellations enabled: %s%s%s\n", nOn ? on : "none",
             nOff ? "; off: " : "", off);

  if (gnss.setAutoNAVSATcallbackPtr(&satCallback) &&
      gnss.setAutoNAVSATrate(GNSS_SAT_REPORT_EPOCHS, false)) {
    Log.printf("[GNSS] Satellite report every %d s\n", GNSS_SAT_REPORT_EPOCHS);
  } else {
    Log.println(F("[GNSS] WARNING: could not turn on satellite reports"));
  }
}

void satCallback(UBX_NAV_SAT_data_t *sat) {
  ConstellationInfo info[GNSS_COUNT];
  uint32_t cnoSum[GNSS_COUNT] = {0};
  portENTER_CRITICAL(&satMux);
  for (int i = 0; i < GNSS_COUNT; i++) {
    info[i] = {NAMES[i], enabledFlags[i], 0, 0, 0};
  }
  portEXIT_CRITICAL(&satMux);

  uint8_t n = sat->header.numSvs;
  if (n > UBX_NAV_SAT_MAX_BLOCKS) n = UBX_NAV_SAT_MAX_BLOCKS;
  for (uint8_t k = 0; k < n; k++) {
    const UBX_NAV_SAT_block_t &b = sat->blocks[k];
    int i = indexFor(b.gnssId);
    if (i < 0) continue;
    if (b.cno > 0 && info[i].heard < 255) info[i].heard++;
    if (b.flags.bits.svUsed && info[i].used < 255) {
      info[i].used++;
      cnoSum[i] += b.cno;
    }
  }
  for (int i = 0; i < GNSS_COUNT; i++) {
    if (info[i].used) info[i].cno = (uint8_t)(cnoSum[i] / info[i].used);
  }

  int64_t now = esp_timer_get_time();
  portENTER_CRITICAL(&satMux);
  memcpy(latest, info, sizeof(latest));
  latestAtUs = now;
  portEXIT_CRITICAL(&satMux);

  // Log the mix when it changes (at most once a minute) or every 10 minutes
  static char lastLogged[96] = "";
  static int64_t lastLogUs = 0;
  char mix[96];
  summarize(info, mix, sizeof(mix));
  bool changed = strcmp(mix, lastLogged) != 0;
  if ((changed && (lastLogUs == 0 || now - lastLogUs >= 60LL * 1000000)) ||
      now - lastLogUs >= kLogEveryUs) {
    strncpy(lastLogged, mix, sizeof(lastLogged) - 1);
    lastLogUs = now;
    unsigned total = 0, heard = 0;
    for (int i = 0; i < GNSS_COUNT; i++) {
      total += info[i].used;
      heard += info[i].heard;
    }
    Log.printf("[GNSS] Using %u of %u satellites heard: %s\n", total, heard,
               total ? mix : "none yet");
  }
}

bool getConstellations(ConstellationInfo out[GNSS_COUNT]) {
  int64_t at;
  portENTER_CRITICAL(&satMux);
  memcpy(out, latest, sizeof(latest));
  at = latestAtUs;
  for (int i = 0; i < GNSS_COUNT; i++) {
    out[i].name = NAMES[i];
    out[i].enabled = enabledFlags[i];
  }
  portEXIT_CRITICAL(&satMux);
  bool fresh = at != 0 && esp_timer_get_time() - at <= kStaleUs;
  if (!fresh) {
    for (int i = 0; i < GNSS_COUNT; i++) {
      out[i].used = out[i].heard = out[i].cno = 0;
    }
  }
  return fresh;
}

void gnssUsedSummary(char *out, size_t len) {
  ConstellationInfo info[GNSS_COUNT];
  getConstellations(info);
  summarize(info, out, len);
}
