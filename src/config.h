#ifndef CAESIUM_CONFIG_H
#define CAESIUM_CONFIG_H

/*
 * User configuration for Caesium.
 *
 * Time source priority:
 *   1. GPS + PPS            -> served as stratum 1, refid "GPS"
 *   2. Internet NTP (below) -> served as upstream stratum + 1, refid = upstream IPv4
 *   3. Neither              -> LI=3 / stratum 0 (clients ignore us)
 */

// Set to 0 to build a GPS-only server (original Caesium behaviour).
#ifndef FALLBACK_NTP_ENABLED
#define FALLBACK_NTP_ENABLED 1
#endif

// Upstream servers, tried in rotation. Hostnames or dotted IPv4.
// Tips:
//  - Put your router or another LAN time server first if you have one.
//  - Don't mix in leap-smearing servers (time.google.com, time.aws.com):
//    during a leap second they disagree with GPS and everyone else by up to 0.5 s.
#ifndef FALLBACK_NTP_SERVERS
#define FALLBACK_NTP_SERVERS \
  { "0.pool.ntp.org", "1.pool.ntp.org", "time.cloudflare.com", "2.pool.ntp.org" }
#endif

// Poll interval while GPS is NOT providing time (seconds).
#ifndef FALLBACK_POLL_ACTIVE_S
#define FALLBACK_POLL_ACTIVE_S 64
#endif

// Poll interval while GPS is healthy, just to keep the fallback warm so the
// switchover is instant (seconds). 1024 s is the same as a normal NTP client.
#ifndef FALLBACK_POLL_IDLE_S
#define FALLBACK_POLL_IDLE_S 1024
#endif

// A fallback sample older than this is not served (seconds). At ~20-40 ppm of
// crystal drift, one hour of free-running is worst case ~0.1 s of error, and
// we advertise that growth to clients through root dispersion anyway.
#ifndef FALLBACK_MAX_AGE_S
#define FALLBACK_MAX_AGE_S 3600
#endif

// Per-request receive timeout (milliseconds).
#ifndef FALLBACK_TIMEOUT_MS
#define FALLBACK_TIMEOUT_MS 2000
#endif

// Reject a sample whose round-trip delay is this many times worse than the
// best recent one (plus 1 ms of slack). Network queueing makes those samples
// asymmetric and therefore wrong. Three rejections in a row are accepted
// anyway, so a real change in the network path is followed.
#ifndef FALLBACK_DELAY_SPIKE_FACTOR
#define FALLBACK_DELAY_SPIKE_FACTOR 3
#endif

// If GPS is not detected at boot, look for it again this often (seconds),
// so the module can be plugged in later without reflashing.
#ifndef GPS_REDETECT_INTERVAL_S
#define GPS_REDETECT_INTERVAL_S 30
#endif

// ---------------------------------------------------------------------------
// Defaults for settings that can be changed later on the web page
// (http://<board IP>/). Saved settings override these; "Factory reset" on
// the page or `factory-reset` on the USB serial console brings them back.
// ---------------------------------------------------------------------------
#ifndef DEFAULT_HOSTNAME
#define DEFAULT_HOSTNAME "caesium"
#endif

// Set to 0 to ship with the GPS module switched off (no UART probing).
#ifndef DEFAULT_GPS_ENABLED
#define DEFAULT_GPS_ENABLED 1
#endif

#ifndef DEFAULT_MQTT_PORT
#define DEFAULT_MQTT_PORT 1883
#endif
#ifndef DEFAULT_MQTT_TOPIC
#define DEFAULT_MQTT_TOPIC "caesium"
#endif
#ifndef DEFAULT_HA_PREFIX
#define DEFAULT_HA_PREFIX "homeassistant"
#endif

// How often MQTT state is published (seconds).
// "NTP clients" counts distinct clients heard from within this window.
#ifndef NTP_ACTIVE_CLIENT_WINDOW_S
#define NTP_ACTIVE_CLIENT_WINDOW_S 3600
#endif

#ifndef MQTT_PUBLISH_INTERVAL_S
#define MQTT_PUBLISH_INTERVAL_S 30
#endif

// After Ethernet gets an IP address, wait this long before the first MQTT
// connection and the first internet time lookup. Right after link-up the
// network can't carry traffic yet for a few seconds (the switch port and the
// router's ARP are still settling), so the first attempts always failed.
#ifndef NETWORK_SETTLE_S
#define NETWORK_SETTLE_S 8
#endif

#endif // CAESIUM_CONFIG_H
