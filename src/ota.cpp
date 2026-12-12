#include "log.h"
#include "ota.h"

#include <ETH.h>
#include <esp_ota_ops.h>

#if __has_include("build_info.h")
#include "build_info.h"
#else
#define BUILD_TIME_UTC __DATE__ " " __TIME__
#define BUILD_GIT_VERSION "unknown"
#endif

// Tell the Arduino core not to confirm a freshly updated image at boot;
// otaHealthTask() does it once the firmware has proven itself.
extern "C" bool verifyRollbackLater() { return true; }

static volatile bool pendingVerify = false;

bool otaPendingVerify() { return pendingVerify; }

// (esp_app_get_description()'s date/time come from the prebuilt framework
// libraries, not from this firmware, so they never change between builds.)
String firmwareBuildTime() {
  return String(BUILD_TIME_UTC) + F(" (") + BUILD_GIT_VERSION + ')';
}

const char *firmwareSlot() {
  const esp_partition_t *p = esp_ota_get_running_partition();
  return p ? p->label : "?";
}

const char *checkFirmwareHeader(const uint8_t *buf, size_t len) {
  // esp_image_header_t (24 bytes) + first segment header (8 bytes), then
  // esp_app_desc_t, which starts with a magic word. Bootloader and merged
  // ("full") images have the same first byte but no app descriptor there.
  if (len < 48) {
    return "That file is too small to be firmware.";
  }
  // A full (merged) image starts with 4 KB of 0xFF padding before the
  // bootloader at 0x1000, so the first upload chunk is all 0xFF.
  bool allFF = true;
  for (size_t i = 0; i < len && allFF; i++) allFF = buf[i] == 0xFF;
  if (allFF) {
    return "That looks like the full image (with bootloader), which is for "
           "USB flashing only. Upload caesium-app-only.bin instead.";
  }
  if (buf[0] != 0xE9) {
    return "That isn't an ESP32 firmware file. Upload caesium-app-only.bin "
           "(or .pio/build/esp32-poe-iso/firmware.bin).";
  }
  uint16_t chipId = buf[12] | (buf[13] << 8);
  if (chipId != 0x0000) { // ESP_CHIP_ID_ESP32
    return "That firmware is for a different ESP32 model.";
  }
  uint32_t magic = buf[32] | (buf[33] << 8) | (buf[34] << 16) |
                   ((uint32_t)buf[35] << 24);
  if (magic != 0xABCD5432) { // ESP_APP_DESC_MAGIC_WORD
    return "That looks like the full image (with bootloader), which is for "
           "USB flashing only. Upload caesium-app-only.bin instead.";
  }
  return nullptr;
}

static void otaHealthTask(void *) {
  const esp_partition_t *running = esp_ota_get_running_partition();
  esp_ota_img_states_t state;
  if (esp_ota_get_state_partition(running, &state) != ESP_OK ||
      state != ESP_OTA_IMG_PENDING_VERIFY) {
    vTaskDelete(NULL); // flashed over USB, or already confirmed
    return;
  }
  pendingVerify = true;
  Log.printf("[OTA] New firmware on probation: confirming after %d s with "
                "the network up\n",
                OTA_CONFIRM_AFTER_S);
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(1000));
    int64_t up = esp_timer_get_time() / 1000000LL;
    if (up >= OTA_CONFIRM_AFTER_S && ETH.hasIP()) {
      esp_ota_mark_app_valid_cancel_rollback();
      pendingVerify = false;
      Log.println(F("[OTA] Firmware confirmed"));
      vTaskDelete(NULL);
      return;
    }
    if (up >= OTA_NETWORK_DEADLINE_S) {
      Log.println(F("[OTA] No network since the update; rolling back to "
                       "the previous firmware"));
      delay(200);
      esp_ota_mark_app_invalid_rollback_and_reboot();
    }
  }
}

void startOtaHealthCheck() {
  xTaskCreatePinnedToCore(otaHealthTask, "ota_health", 3072, NULL, 1, NULL, 0);
}
