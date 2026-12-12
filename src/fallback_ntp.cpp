/**
 * Internet NTP fallback — a small SNTP client (RFC 4330 / RFC 5905 on-wire).
 *
 * Runs in its own FreeRTOS task pinned to core 0, away from loop() on core 1,
 * so DNS lookups and blocking socket waits can never starve the PPS/PVT
 * pairing in gps_time.cpp.
 *
 * Each sample gives four timestamps:
 *   h1 = our esp_timer when the request left
 *   T2 = server receive time, T3 = server transmit time (from the reply)
 *   h4 = our esp_timer when the reply arrived
 * Round-trip delay  d = (h4 - h1) - (T3 - T2)
 * Server time at h4   = T3 + d/2   (assumes a symmetric path)
 *
 * We never need a local wall clock: the result is stored as an anchor
 * "UTC second S began at esp_timer value P", the same form the GPS path uses,
 * so ntp.cpp serves it with the same interpolation code.
 */

#include "log.h"
#include "net_ready.h"
#include "fallback_ntp.h"

#include <ETH.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>

#include "config.h"
#include "ntp.h"
#include "settings.h"

static FallbackState fbState = {};
static portMUX_TYPE fbMux = portMUX_INITIALIZER_UNLOCKED;

static bool haveGpsCompare = false;
static int32_t gpsCompareOffsetUs = 0;
static uint32_t gpsCompareDelayUs = 0;

static TaskHandle_t fbTask __attribute__((unused)) = NULL;

#define RETRY_AFTER_FAILURE_S 16
#define BURST_SAMPLES 4
#define DELAY_HISTORY 8
#define MAX_CONSECUTIVE_REJECTS 3

struct Sample {
  int64_t h4;              // esp_timer at reply arrival
  uint64_t serverAtH4;     // NTP 32.32 timestamp of server time at h4
  uint32_t delayUs;        // round trip minus server processing
  uint8_t stratum;         // upstream stratum
  uint8_t li;              // upstream leap indicator
  uint32_t upRootDelayUs;  // upstream root delay
  uint32_t upRootDispUs;   // upstream root dispersion
  uint8_t serverIp[4];     // upstream IPv4, network order
};

static inline uint64_t readNtp64(uint32_t secBE, uint32_t fracBE) {
  return ((uint64_t)ntohl(secBE) << 32) | ntohl(fracBE);
}

static inline uint32_t shortToUs(uint32_t shortBE) {
  return (uint32_t)(((uint64_t)ntohl(shortBE) * 1000000ULL) >> 16);
}

static bool resolve(const char *host, sockaddr_in &out) {
  struct addrinfo hints = {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_DGRAM;
  struct addrinfo *res = NULL;
  if (getaddrinfo(host, "123", &hints, &res) != 0 || res == NULL) {
    return false;
  }
  memcpy(&out, res->ai_addr, sizeof(sockaddr_in));
  freeaddrinfo(res);
  return true;
}

/**
 * Send one request and wait for its reply. Returns true with a filled-in
 * Sample only if the reply passes the RFC 5905 sanity checks.
 */
static bool querySample(const sockaddr_in &server, const char *name,
                        Sample &s, bool &kissed) {
  kissed = false;
  int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock < 0) {
    return false;
  }
  struct timeval tv;
  tv.tv_sec = FALLBACK_TIMEOUT_MS / 1000;
  tv.tv_usec = (FALLBACK_TIMEOUT_MS % 1000) * 1000;
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  // Random transmit timestamp as a nonce: the reply must echo it in its
  // origin field, which rejects stale, duplicated and spoofed replies.
  NtpPacket req;
  memset(&req, 0, sizeof(req));
  req.li_vn_mode = makeNtpFlags(NTP_LI_NONE, 4, NTP_MODE_CLIENT);
  uint32_t nonceS = esp_random();
  uint32_t nonceF = esp_random();
  req.txTimestamp_s = nonceS;
  req.txTimestamp_f = nonceF;

  int64_t h1 = esp_timer_get_time();
  if (sendto(sock, &req, sizeof(req), 0, (const sockaddr *)&server,
             sizeof(server)) != sizeof(req)) {
    close(sock);
    return false;
  }

  NtpPacket rep;
  bool ok = false;
  int64_t h4 = 0;
  for (;;) {
    sockaddr_in from;
    socklen_t fromLen = sizeof(from);
    int n = recvfrom(sock, &rep, sizeof(rep), 0, (sockaddr *)&from, &fromLen);
    h4 = esp_timer_get_time();
    if (n < 0) {
      break; // timeout or error
    }
    if (n < NTP_PACKET_SIZE ||
        from.sin_addr.s_addr != server.sin_addr.s_addr ||
        from.sin_port != server.sin_port) {
      continue; // not our reply
    }
    if (rep.origTimestamp_s != nonceS || rep.origTimestamp_f != nonceF) {
      continue; // stale or bogus
    }
    ok = true;
    break;
  }
  close(sock);
  if (!ok) {
    return false;
  }

  uint8_t li = rep.li_vn_mode >> 6;
  uint8_t mode = getNtpMode(rep.li_vn_mode);
  if (mode != NTP_MODE_SERVER) {
    return false;
  }
  if (rep.stratum == 0) {
    // Kiss-o'-Death (RFC 5905 §7.4): refid holds a 4-char code (RATE, DENY...)
    Log.printf("[FALLBACK] %s sent kiss code %.4s, skipping it\n", name,
                  (const char *)rep.refId);
    kissed = true; // RATE/DENY/RSTR all mean "stop asking me"
    return false;
  }
  if (li == NTP_LI_ALARM || rep.stratum >= 16) {
    return false; // upstream is itself unsynchronized
  }
  if (rep.txTimestamp_s == 0 && rep.txTimestamp_f == 0) {
    return false;
  }

  // Loop check (RFC 5905 §8): if the upstream is getting its time from us,
  // using it as a fallback would just be us listening to our own echo.
  IPAddress me = ETH.localIP();
  if (rep.stratum > 1 && rep.refId[0] == me[0] && rep.refId[1] == me[1] &&
      rep.refId[2] == me[2] && rep.refId[3] == me[3]) {
    Log.printf("[FALLBACK] %s syncs from us (timing loop), skipping it\n",
                  name);
    return false;
  }

  uint64_t t2 = readNtp64(rep.rxTimestamp_s, rep.rxTimestamp_f);
  uint64_t t3 = readNtp64(rep.txTimestamp_s, rep.txTimestamp_f);
  int64_t procNtp = (int64_t)(t3 - t2);
  if (procNtp < 0 || procNtp > (1LL << 32)) {
    return false; // server claims it sent before it received, or took >1 s
  }
  int64_t procUs = (procNtp * 1000000LL) >> 32;
  int64_t delayUs = (h4 - h1) - procUs;
  if (delayUs < 0) {
    delayUs = 0;
  }

  s.h4 = h4;
  s.serverAtH4 = t3 + (((uint64_t)(delayUs / 2) << 32) / 1000000ULL);
  s.delayUs = (uint32_t)delayUs;
  s.stratum = rep.stratum;
  s.li = li;
  s.upRootDelayUs = shortToUs(rep.rootDelay);
  s.upRootDispUs = shortToUs(rep.rootDispersion);
  memcpy(s.serverIp, &server.sin_addr.s_addr, 4);
  return true;
}

/** Store an accepted sample as the new fallback anchor. */
static void publishSample(const Sample &s, uint8_t slot) {
  uint32_t usPerPps = getCrystalCalibration();
  if (usPerPps == 0) {
    usPerPps = 1000000; // no GPS calibration yet: assume a nominal crystal
  }

  uint32_t ntpSec = (uint32_t)(s.serverAtH4 >> 32);
  uint32_t fracUs = (uint32_t)(((s.serverAtH4 & 0xFFFFFFFFULL) * 1000000ULL) >> 32);

  FallbackState next = {};
  next.time.epochSec = ntpSec - NTP_UNIX_OFFSET;
  // Timer value at which this UTC second began, in crystal ticks.
  next.time.ppsTimeMicros =
      s.h4 - (int64_t)(((uint64_t)fracUs * usPerPps) / 1000000ULL);
  next.time.usPerPps = usPerPps;
  next.time.leapIndicator = s.li;
  next.time.valid = true;
  next.syncedAtUs = s.h4;
  next.stratum = s.stratum + 1;
  memcpy(next.refId, s.serverIp, 4);
  next.rootDelayUs = s.upRootDelayUs + s.delayUs;
  next.rootDispUs = s.upRootDispUs + s.delayUs / 2;
  next.pathDelayUs = s.delayUs;
  next.serverSlot = slot;

  portENTER_CRITICAL(&fbMux);
  fbState = next;
  portEXIT_CRITICAL(&fbMux);

  // If GPS is also up, record how far apart the two sources are.
  TimeState gps;
  getTimeStateAtomic(gps);
  if (gps.valid && gps.usPerPps != 0) {
    int64_t elapsed = s.h4 - gps.ppsTimeMicros;
    int64_t gpsUs = (int64_t)gps.epochSec * 1000000LL +
                    (elapsed * 1000000LL) / (int64_t)gps.usPerPps;
    int64_t netUs = (int64_t)next.time.epochSec * 1000000LL + fracUs;
    gpsCompareOffsetUs = (int32_t)(netUs - gpsUs);
    gpsCompareDelayUs = s.delayUs;
    haveGpsCompare = true;
  }
}

__attribute__((unused)) static void fallbackTask(void *) {
  // Non-empty server slots from settings, keeping their slot numbers.
  const Settings &cfg = settings();
  const char *servers[SETTINGS_MAX_SERVERS];
  uint8_t slots[SETTINGS_MAX_SERVERS];
  size_t nServers = 0;
  for (uint8_t i = 0; i < SETTINGS_MAX_SERVERS; i++) {
    if (cfg.ntpServers[i][0] != '\0') {
      servers[nServers] = cfg.ntpServers[i];
      slots[nServers] = i;
      nServers++;
    }
  }
  if (nServers == 0) {
    Log.println(F("[FALLBACK] No upstream servers configured, fallback off"));
    fbTask = NULL;
    vTaskDelete(NULL);
    return;
  }
  size_t serverIdx = 0;

  bool everSynced = false;
  int64_t lastSuccessUs = 0;
  int64_t lastAttemptUs = 0;

  uint32_t delayHistory[DELAY_HISTORY];
  size_t delayCount = 0, delayPos = 0;
  int consecutiveRejects = 0;

  Log.printf("[FALLBACK] Internet NTP fallback running (%u servers)\n",
                (unsigned)nServers);

  for (;;) {
    int64_t now = esp_timer_get_time();
    bool gpsGood = isTimeValid();
    FallbackState fs;
    bool fallbackUsable = getFallbackStateAtomic(fs);

    int64_t interval =
        (int64_t)(gpsGood ? cfg.pollIdleS : cfg.pollActiveS) * 1000000LL;
    int64_t due = 0;
    if (lastAttemptUs != 0) {
      int64_t byInterval = everSynced ? lastSuccessUs + interval : 0;
      int64_t byRetry = lastAttemptUs + RETRY_AFTER_FAILURE_S * 1000000LL;
      due = byInterval > byRetry ? byInterval : byRetry;
    }
    if (now < due) {
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (!ETH.hasIP() || !networkSettled()) {
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    lastAttemptUs = now;

    const char *name = servers[serverIdx];
    sockaddr_in addr;
    if (!resolve(name, addr)) {
      Log.printf("[FALLBACK] DNS lookup failed for %s\n", name);
      serverIdx = (serverIdx + 1) % nServers;
      continue;
    }

    // Cold start (or stale): take a short burst and keep the best sample,
    // like ntpd/chrony "iburst". Otherwise one polite query per interval.
    int wanted = fallbackUsable ? 1 : BURST_SAMPLES;
    Sample best;
    bool haveBest = false;
    for (int i = 0; i < wanted; i++) {
      Sample s;
      bool kissed;
      if (querySample(addr, name, s, kissed) &&
          (!haveBest || s.delayUs < best.delayUs)) {
        best = s;
        haveBest = true;
      }
      if (kissed) {
        break; // don't finish the burst against a server telling us to stop
      }
      if (i + 1 < wanted) {
        vTaskDelay(pdMS_TO_TICKS(2000));
      }
    }

    if (!haveBest) {
      Log.printf("[FALLBACK] No valid reply from %s\n", name);
      serverIdx = (serverIdx + 1) % nServers;
      continue;
    }

    // Delay spike filter: queueing on the path makes it asymmetric, and the
    // offset error is up to half the extra delay. Skip obvious outliers.
    uint32_t minDelay = UINT32_MAX;
    for (size_t i = 0; i < delayCount; i++) {
      if (delayHistory[i] < minDelay) minDelay = delayHistory[i];
    }
    bool spike = delayCount > 0 &&
                 best.delayUs > minDelay * FALLBACK_DELAY_SPIKE_FACTOR + 1000;
    if (spike && fallbackUsable && consecutiveRejects < MAX_CONSECUTIVE_REJECTS) {
      consecutiveRejects++;
      Log.printf("[FALLBACK] %s: delay %lu us is a spike (best %lu us), "
                    "ignoring sample\n",
                    name, (unsigned long)best.delayUs, (unsigned long)minDelay);
      continue;
    }
    consecutiveRejects = 0;

    delayHistory[delayPos] = best.delayUs;
    delayPos = (delayPos + 1) % DELAY_HISTORY;
    if (delayCount < DELAY_HISTORY) delayCount++;

    publishSample(best, slots[serverIdx]);
    everSynced = true;
    lastSuccessUs = best.h4;

    Log.printf("[FALLBACK] Synced from %s (%u.%u.%u.%u) stratum %u, "
                  "delay %lu us%s\n",
                  name, best.serverIp[0], best.serverIp[1], best.serverIp[2],
                  best.serverIp[3], best.stratum, (unsigned long)best.delayUs,
                  gpsGood ? " [standby, GPS is primary]" : " [SERVING]");
    if (gpsGood && haveGpsCompare) {
      Log.printf("[FALLBACK] Internet vs GPS: %+ld us\n",
                    (long)gpsCompareOffsetUs);
    }
  }
}

void startFallbackNtp() {
#if FALLBACK_NTP_ENABLED
  if (fbTask != NULL || !settings().fallbackEnabled) {
    return;
  }
  // Core 0, low priority: never competes with loop()'s UART service on core 1,
  // and stays below lwIP's tcpip_thread so it can't delay NTP replies.
  xTaskCreatePinnedToCore(fallbackTask, "ntp_fallback", 4096, NULL, 2, &fbTask,
                          0);
#endif
}

bool getFallbackStateAtomic(FallbackState &out) {
  portENTER_CRITICAL(&fbMux);
  out = fbState;
  portEXIT_CRITICAL(&fbMux);

  if (!out.time.valid) {
    return false;
  }
  int64_t age = esp_timer_get_time() - out.syncedAtUs;
  if (age < 0 || age > (int64_t)settings().maxAgeS * 1000000LL) {
    out.time.valid = false;
    return false;
  }
  return true;
}

bool getLastGpsComparison(int32_t &offsetUs, uint32_t &delayUs) {
  if (!haveGpsCompare) {
    return false;
  }
  offsetUs = gpsCompareOffsetUs;
  delayUs = gpsCompareDelayUs;
  return true;
}
