#include "settings.h"

#include <Preferences.h>
#include <mbedtls/sha256.h>

#include "config.h"

#define SETTINGS_NAMESPACE "caesium"
#define SETTINGS_KEY "cfg"
#define SETTINGS_MAGIC 0xCE5105u
#define SETTINGS_VERSION 1

struct StoredSettings {
  uint32_t magic;
  uint16_t version;
  uint16_t size;
  Settings s;
};

static Settings current;

static void copyStr(char *dst, size_t n, const char *src) {
  strncpy(dst, src ? src : "", n - 1);
  dst[n - 1] = '\0';
}

void defaultSettings(Settings &s) {
  memset(&s, 0, sizeof(s));
  copyStr(s.hostname, sizeof(s.hostname), DEFAULT_HOSTNAME);
  s.dhcp = true;
  s.gpsEnabled = DEFAULT_GPS_ENABLED;

  s.fallbackEnabled = FALLBACK_NTP_ENABLED;
  static const char *servers[] = FALLBACK_NTP_SERVERS;
  for (size_t i = 0; i < sizeof(servers) / sizeof(servers[0]) &&
                     i < SETTINGS_MAX_SERVERS;
       i++) {
    copyStr(s.ntpServers[i], sizeof(s.ntpServers[i]), servers[i]);
  }
  s.pollActiveS = FALLBACK_POLL_ACTIVE_S;
  s.pollIdleS = FALLBACK_POLL_IDLE_S;
  s.maxAgeS = FALLBACK_MAX_AGE_S;

  s.mqttEnabled = false;
  s.mqttPort = DEFAULT_MQTT_PORT;
  copyStr(s.mqttTopic, sizeof(s.mqttTopic), DEFAULT_MQTT_TOPIC);
  s.haDiscovery = true;
  copyStr(s.haPrefix, sizeof(s.haPrefix), DEFAULT_HA_PREFIX);
}

static void hashPassword(const uint8_t salt[16], const char *password,
                         uint8_t out[32]) {
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  mbedtls_sha256_starts(&ctx, 0);
  mbedtls_sha256_update(&ctx, salt, 16);
  mbedtls_sha256_update(&ctx, (const uint8_t *)password, strlen(password));
  mbedtls_sha256_finish(&ctx, out);
  mbedtls_sha256_free(&ctx);
}

void setAdminPassword(Settings &s, const char *password) {
  esp_fill_random(s.adminSalt, sizeof(s.adminSalt));
  hashPassword(s.adminSalt, password, s.adminHash);
}

bool adminPasswordSet(const Settings &s) {
  for (uint8_t b : s.adminHash) {
    if (b) return true;
  }
  return false;
}

bool checkAdminPassword(const Settings &s, const char *password) {
  if (!adminPasswordSet(s)) {
    return false;
  }
  uint8_t h[32];
  hashPassword(s.adminSalt, password, h);
  uint8_t diff = 0;
  for (int i = 0; i < 32; i++) {
    diff |= h[i] ^ s.adminHash[i];
  }
  return diff == 0;
}

void loadSettings() {
  defaultSettings(current);
  Preferences p;
  if (!p.begin(SETTINGS_NAMESPACE, true)) {
    Serial.println(F("[SETTINGS] No saved settings, using defaults"));
    return;
  }
  StoredSettings st;
  size_t n = p.getBytes(SETTINGS_KEY, &st, sizeof(st));
  p.end();
  if (n == sizeof(st) && st.magic == SETTINGS_MAGIC &&
      st.version == SETTINGS_VERSION && st.size == sizeof(Settings)) {
    current = st.s;
    // Belt and braces: never trust stored strings to be terminated.
    current.hostname[sizeof(current.hostname) - 1] = '\0';
    Serial.println(F("[SETTINGS] Loaded saved settings"));
  } else {
    Serial.println(F("[SETTINGS] No valid saved settings, using defaults"));
  }
}

const Settings &settings() { return current; }

void applyAdminPassword(const Settings &s) {
  memcpy(current.adminSalt, s.adminSalt, sizeof(current.adminSalt));
  memcpy(current.adminHash, s.adminHash, sizeof(current.adminHash));
}

bool saveSettings(const Settings &s) {
  StoredSettings st;
  st.magic = SETTINGS_MAGIC;
  st.version = SETTINGS_VERSION;
  st.size = sizeof(Settings);
  st.s = s;
  Preferences p;
  if (!p.begin(SETTINGS_NAMESPACE, false)) {
    return false;
  }
  bool ok = p.putBytes(SETTINGS_KEY, &st, sizeof(st)) == sizeof(st);
  p.end();
  return ok;
}

void factoryResetSettings() {
  Preferences p;
  if (p.begin(SETTINGS_NAMESPACE, false)) {
    p.clear();
    p.end();
  }
}
