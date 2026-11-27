#ifndef CAESIUM_SETTINGS_H
#define CAESIUM_SETTINGS_H

#include <Arduino.h>

/*
 * Runtime settings, stored in NVS flash and edited from the web page.
 * Defaults come from config.h. Settings are loaded once at boot and are
 * read-only afterwards: saving from the web page writes NVS and reboots, so
 * no task ever sees a half-changed value and no locking is needed.
 */

#define SETTINGS_MAX_SERVERS 4

struct Settings {
  // Network
  char hostname[32];
  bool dhcp;
  char ip[16], gateway[16], subnet[16], dns1[16], dns2[16];

  // GPS
  bool gpsEnabled;

  // Internet NTP fallback
  bool fallbackEnabled;
  char ntpServers[SETTINGS_MAX_SERVERS][64]; // empty string = unused slot
  uint16_t pollActiveS;
  uint16_t pollIdleS;
  uint32_t maxAgeS;

  // MQTT
  bool mqttEnabled;
  char mqttHost[64];
  uint16_t mqttPort;
  char mqttUser[64];
  char mqttPass[64];
  char mqttTopic[48];   // base topic, e.g. "caesium"
  bool haDiscovery;
  char haPrefix[32];    // Home Assistant discovery prefix

  // Web admin password: salted SHA-256. All-zero hash = not set yet.
  uint8_t adminSalt[16];
  uint8_t adminHash[32];

  // ---- added in settings version 2 (append new fields below this line) ----
  bool mqttCommands;    // accept "reboot" on <base>/command
};

/** Load from NVS (or defaults). Call once, first thing in setup(). */
void loadSettings();

/** The settings in effect since boot. */
const Settings &settings();

/** Fill `s` with config.h defaults (admin password unset). */
void defaultSettings(Settings &s);

/** Write to NVS. Takes effect after reboot. */
bool saveSettings(const Settings &s);

/** Erase stored settings; defaults apply after reboot. */
void factoryResetSettings();

/** Set `s`'s admin password (new random salt). */
void setAdminPassword(Settings &s, const char *password);

/** True if an admin password has been set. */
bool adminPasswordSet(const Settings &s);

/**
 * Make a newly set admin password effective immediately (only the admin
 * fields change at runtime; everything else still waits for a reboot).
 */
void applyAdminPassword(const Settings &s);

/** Constant-time check of a password against the stored hash. */
bool checkAdminPassword(const Settings &s, const char *password);

#endif // CAESIUM_SETTINGS_H
