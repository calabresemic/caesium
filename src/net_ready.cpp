#include <Arduino.h>
#include "config.h"
#include "net_ready.h"

// esp_timer time the IP address was obtained; 0 while there is none
static volatile int64_t upSinceUs = 0;

void markNetworkUp(bool up) {
  upSinceUs = up ? esp_timer_get_time() : 0;
  if (upSinceUs == 0 && up) upSinceUs = 1;
}

bool networkSettled() {
  int64_t since = upSinceUs;
  return since != 0 &&
         esp_timer_get_time() - since >= (int64_t)NETWORK_SETTLE_S * 1000000;
}
