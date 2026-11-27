#ifndef NTP_CLIENTS_H
#define NTP_CLIENTS_H

#include <Arduino.h>

/**
 * Table of recent NTP clients, for the web page.
 *
 * Updated from the NTP receive callback in lwIP's tcpip_thread *after* the
 * reply has been sent, so it never delays a timestamp. Fixed size: when it
 * is full, the client heard from longest ago is replaced.
 */
#define NTP_CLIENT_SLOTS 64

struct NtpClientEntry {
  uint32_t ip;        // IPv4, network byte order
  uint32_t requests;  // requests answered since first seen
  int64_t firstUs;    // esp_timer when first seen
  int64_t lastUs;     // esp_timer of the latest request
  uint8_t version;    // NTP version in the latest request
  bool synced;        // whether we were synchronized when we last answered
};

/** Record one answered request. Cheap; safe to call from tcpip_thread. */
void recordNtpClient(uint32_t ip, uint8_t version, bool synced);

/** Copy the table, most recently seen first. Returns the number copied. */
size_t getNtpClients(NtpClientEntry *out, size_t max);

/** Clients dropped to make room since boot (or since the last clear). */
uint32_t getNtpClientEvictions();

/** Distinct clients heard from in the last `withinS` seconds. */
size_t countActiveNtpClients(uint32_t withinS);

/** Empty the table. */
void clearNtpClients();

#endif // NTP_CLIENTS_H
