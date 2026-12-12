#include "status.h"

#include <ETH.h>

#include "fallback_ntp.h"
#include "log.h"
#include "gps_diag.h"
#include "gnss_sats.h"
#include "gps_time.h"
#include "config.h"
#include "ntp.h"
#include "ntp_clients.h"
#include "settings.h"

const char *gpsFixName(uint8_t fixType) {
  switch (fixType) {
  case 0: return "no fix";
  case 1: return "dead reckoning";
  case 2: return "2D";
  case 3: return "3D";
  case 4: return "GNSS + dead reckoning";
  case 5: return "time only";
  default: return "unknown";
  }
}

static void copyStr(char *dst, size_t n, const char *src) {
  strncpy(dst, src ? src : "", n - 1);
  dst[n - 1] = '\0';
}

void getDeviceStatus(DeviceStatus &st) {
  memset(&st, 0, sizeof(st));
  const Settings &cfg = settings();
  int64_t now = esp_timer_get_time();

  st.gpsEnabled = cfg.gpsEnabled;
  st.gpsDetected = gpsModuleDetected();
  st.gpsDiag = st.gpsDetected ? "" : gpsDiagSummary();
  st.gpsLocked = isTimeValid();
  int64_t lastPvt;
  getGpsReceiverInfo(st.gpsFix, st.gpsSats, lastPvt);
  if (lastPvt == 0 || now - lastPvt > 5000000LL) {
    st.gpsFix = 0; // no recent receiver report
    st.gpsSats = 0;
  }
  if (st.gpsDetected) {
    st.constellationsFresh = getConstellations(st.constellations);
    gnssUsedSummary(st.gnssUsed, sizeof(st.gnssUsed));
  }
  uint32_t cal = getCrystalCalibration();
  st.crystalCalibrated = cal != 0;
  st.crystalPpm = cal ? (int32_t)cal - 1000000 : 0;

  st.fallbackEnabled = cfg.fallbackEnabled;
  FallbackState fb;
  st.fallbackValid = getFallbackStateAtomic(fb);
  if (st.fallbackValid) {
    copyStr(st.upstreamName, sizeof(st.upstreamName),
            fb.serverSlot < SETTINGS_MAX_SERVERS ? cfg.ntpServers[fb.serverSlot]
                                                 : "");
    snprintf(st.upstreamIp, sizeof(st.upstreamIp), "%u.%u.%u.%u", fb.refId[0],
             fb.refId[1], fb.refId[2], fb.refId[3]);
    st.upstreamStratum = fb.stratum - 1;
    st.upstreamDelayUs = fb.pathDelayUs;
    st.sampleAgeS = (uint32_t)((now - fb.syncedAtUs) / 1000000LL);
  }

  if (st.gpsLocked) {
    copyStr(st.source, sizeof(st.source), "gps");
    st.stratum = 1;
  } else if (st.fallbackValid) {
    copyStr(st.source, sizeof(st.source), "internet");
    st.stratum = fb.stratum;
  } else {
    copyStr(st.source, sizeof(st.source), "unsynchronized");
    st.stratum = 0;
  }

  st.mqttEnabled = cfg.mqttEnabled;
  st.mqttConnected = mqttIsConnected();

  copyStr(st.ip, sizeof(st.ip), ETH.localIP().toString().c_str());
  copyStr(st.mac, sizeof(st.mac), ETH.macAddress().c_str());
  st.uptimeS = (uint32_t)(now / 1000000LL);
  st.ntpResponses = getNtpResponseCount();
  st.ntpClients = countActiveNtpClients(NTP_ACTIVE_CLIENT_WINDOW_S);
  st.freeHeap = ESP.getFreeHeap();
  st.resetReason = logResetReason();
}

static void jsonStr(String &out, const char *key, const char *val) {
  out += '"';
  out += key;
  out += "\":\"";
  for (const char *p = val; *p; p++) {
    char c = *p;
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if ((uint8_t)c < 0x20) {
      char buf[8];
      snprintf(buf, sizeof(buf), "\\u%04x", c);
      out += buf;
    } else {
      out += c;
    }
  }
  out += "\",";
}

static void jsonNum(String &out, const char *key, long long val) {
  out += '"';
  out += key;
  out += "\":";
  out += String((long)val);
  out += ',';
}

static void jsonBool(String &out, const char *key, bool val) {
  out += '"';
  out += key;
  out += "\":";
  out += val ? "true" : "false";
  out += ',';
}

String deviceStatusJson(const DeviceStatus &st, bool includeSatellites) {
  String o;
  o.reserve(1200);
  o += '{';
  jsonStr(o, "source", st.source);
  jsonNum(o, "stratum", st.stratum);
  jsonBool(o, "gps_enabled", st.gpsEnabled);
  jsonBool(o, "gps_detected", st.gpsDetected);
  jsonBool(o, "gps_locked", st.gpsLocked);
  jsonStr(o, "gps_fix", gpsFixName(st.gpsFix));
  jsonNum(o, "gps_satellites", st.gpsSats);
  if (st.gpsDetected && includeSatellites) {
    jsonStr(o, "gnss_used", st.gnssUsed);
    o += "\"constellations\":[";
    for (int i = 0; i < GNSS_COUNT; i++) {
      const ConstellationInfo &c = st.constellations[i];
      o += '{';
      jsonStr(o, "name", c.name);
      jsonBool(o, "enabled", c.enabled);
      if (st.constellationsFresh) {
        jsonNum(o, "used", c.used);
        jsonNum(o, "heard", c.heard);
        jsonNum(o, "cno", c.cno);
      }
      o.setCharAt(o.length() - 1, '}');
      o += ',';
    }
    o.setCharAt(o.length() - 1, ']');
    o += ',';
  }
  if (st.crystalCalibrated) {
    jsonNum(o, "crystal_ppm", st.crystalPpm);
  }
  jsonBool(o, "fallback_enabled", st.fallbackEnabled);
  jsonBool(o, "fallback_valid", st.fallbackValid);
  if (st.fallbackValid) {
    jsonStr(o, "upstream", st.upstreamName);
    jsonStr(o, "upstream_ip", st.upstreamIp);
    jsonNum(o, "upstream_stratum", st.upstreamStratum);
    o += "\"upstream_delay_ms\":";
    o += String(st.upstreamDelayUs / 1000.0, 2);
    o += ',';
    jsonNum(o, "sample_age_s", st.sampleAgeS);
  }
  jsonBool(o, "mqtt_enabled", st.mqttEnabled);
  jsonBool(o, "mqtt_connected", st.mqttConnected);
  jsonStr(o, "ip", st.ip);
  jsonStr(o, "mac", st.mac);
  jsonStr(o, "reset_reason", st.resetReason);
  jsonStr(o, "gps_diag", st.gpsDiag);
  jsonNum(o, "uptime_s", st.uptimeS);
  jsonNum(o, "ntp_responses", st.ntpResponses);
  jsonNum(o, "ntp_clients", st.ntpClients);
  jsonNum(o, "free_heap", st.freeHeap);
  o.setCharAt(o.length() - 1, '}');
  return o;
}
