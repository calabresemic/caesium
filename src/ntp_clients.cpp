#include "ntp_clients.h"

#include <algorithm>

static NtpClientEntry table[NTP_CLIENT_SLOTS];
static size_t used = 0;
static uint32_t evictions = 0;
static portMUX_TYPE clientsMux = portMUX_INITIALIZER_UNLOCKED;

void recordNtpClient(uint32_t ip, uint8_t version, bool synced) {
  int64_t now = esp_timer_get_time();
  portENTER_CRITICAL(&clientsMux);
  size_t slot = used;
  size_t oldest = 0;
  for (size_t i = 0; i < used; i++) {
    if (table[i].ip == ip) {
      slot = i;
      break;
    }
    if (table[i].lastUs < table[oldest].lastUs) oldest = i;
  }
  if (slot == used) { // new client
    if (used < NTP_CLIENT_SLOTS) {
      used++;
    } else {
      slot = oldest;
      evictions++;
    }
    table[slot].ip = ip;
    table[slot].requests = 0;
    table[slot].firstUs = now;
  }
  table[slot].requests++;
  table[slot].lastUs = now;
  table[slot].version = version;
  table[slot].synced = synced;
  portEXIT_CRITICAL(&clientsMux);
}

size_t getNtpClients(NtpClientEntry *out, size_t max) {
  portENTER_CRITICAL(&clientsMux);
  size_t n = used < max ? used : max;
  memcpy(out, table, n * sizeof(NtpClientEntry));
  portEXIT_CRITICAL(&clientsMux);
  std::sort(out, out + n, [](const NtpClientEntry &a, const NtpClientEntry &b) {
    return a.lastUs > b.lastUs;
  });
  return n;
}

uint32_t getNtpClientEvictions() { return evictions; }

size_t countActiveNtpClients(uint32_t withinS) {
  int64_t cutoff = esp_timer_get_time() - (int64_t)withinS * 1000000LL;
  size_t n = 0;
  portENTER_CRITICAL(&clientsMux);
  for (size_t i = 0; i < used; i++) {
    if (table[i].lastUs >= cutoff) n++;
  }
  portEXIT_CRITICAL(&clientsMux);
  return n;
}

void clearNtpClients() {
  portENTER_CRITICAL(&clientsMux);
  used = 0;
  evictions = 0;
  portEXIT_CRITICAL(&clientsMux);
}
