#ifndef CAESIUM_STATUS_H
#define CAESIUM_STATUS_H

#include <Arduino.h>
#include "gnss_sats.h"

/** One consistent snapshot of what the server is doing, for web and MQTT. */
struct DeviceStatus {
  char source[16];        // "gps", "internet" or "unsynchronized"
  uint8_t stratum;        // stratum served (0 = unsynchronized)

  bool gpsEnabled;        // setting
  bool gpsDetected;       // module answered on the UART
  const char *gpsDiag;    // wiring diagnosis when not detected ("" if none)
  bool gpsLocked;         // PPS + time paired and fresh (serving GPS time)
  uint8_t gpsFix;         // u-blox fix type from the last PVT
  uint8_t gpsSats;        // satellites used
  bool crystalCalibrated;
  int32_t crystalPpm;     // board crystal error measured against PPS

  bool fallbackEnabled;   // setting
  bool fallbackValid;     // a fresh internet sample is available
  char upstreamName[64];  // configured name of the server it came from
  char upstreamIp[16];
  uint8_t upstreamStratum;
  uint32_t upstreamDelayUs;
  uint32_t sampleAgeS;

  bool mqttEnabled;
  bool mqttConnected;

  char ip[16];
  char mac[18];
  uint32_t uptimeS;
  uint32_t ntpResponses;
  uint32_t ntpClients;    // distinct clients in the last hour
  uint32_t freeHeap;

  // Satellites per constellation (from NAV-SAT), when the GPS is detected
  bool constellationsFresh;
  ConstellationInfo constellations[GNSS_COUNT];
  char gnssUsed[96];      // e.g. "GPS 7, Galileo 6, BeiDou 5"
  const char *resetReason; // why the board last restarted
};

void getDeviceStatus(DeviceStatus &st);

/** Flat JSON object; also the MQTT state payload. */
// includeSatellites: per-constellation detail (web page and status.json;
// left out of the MQTT state, where it changes every report)
String deviceStatusJson(const DeviceStatus &st, bool includeSatellites = true);

/** Human label for a u-blox fix type. */
const char *gpsFixName(uint8_t fixType);

// Provided elsewhere:
bool gpsModuleDetected(); // main.cpp
bool mqttIsConnected();   // mqtt.cpp

#endif // CAESIUM_STATUS_H
