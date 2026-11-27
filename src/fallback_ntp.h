#ifndef FALLBACK_NTP_H
#define FALLBACK_NTP_H

#include <Arduino.h>

#include "gps_time.h"

/**
 * Internet NTP fallback.
 *
 * A small SNTP client in its own FreeRTOS task polls upstream servers and
 * keeps an anchor: "at esp_timer value H, UTC was U". It is stored in the same
 * shape as the GPS TimeState (epoch second + the timer value at that second),
 * so the NTP server interpolates it with exactly the same code path.
 *
 * Accuracy is whatever the internet path gives you (typically 1-10 ms), which
 * is why it is only used when GPS is unavailable and is advertised to clients
 * honestly: stratum = upstream + 1, root delay/dispersion carried through.
 */
struct FallbackState {
  TimeState time;          // anchor, same semantics as the GPS TimeState
  int64_t syncedAtUs;      // esp_timer value when the sample was taken
  uint8_t stratum;         // stratum we serve as (upstream + 1)
  uint8_t refId[4];        // upstream IPv4 address (RFC 5905 refid)
  uint32_t rootDelayUs;    // upstream root delay + our round trip
  uint32_t rootDispUs;     // upstream root dispersion + our half round trip
  uint32_t pathDelayUs;    // our round trip to the upstream
  uint8_t serverSlot;      // which settings().ntpServers[] entry it came from
};

/**
 * Start the client task. Safe to call more than once; only the first call
 * does anything. Call once the network has an IP address.
 */
void startFallbackNtp();

/**
 * Copy the current fallback state. Returns false (and leaves time.valid
 * false) if there is no usable sample: never synced, or older than
 * FALLBACK_MAX_AGE_S.
 */
bool getFallbackStateAtomic(FallbackState &out);

/**
 * Offset of internet time minus GPS time from the most recent sample taken
 * while both were available, in microseconds. Returns false if none yet.
 * Useful as a sanity check that the two sources agree.
 */
bool getLastGpsComparison(int32_t &offsetUs, uint32_t &delayUs);

#endif // FALLBACK_NTP_H
