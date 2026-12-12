#include "log.h"

#include <esp_attr.h>
#include <esp_log.h>
#include <esp_system.h>
#include <stdarg.h>

LogTee Log;

// ---------------------------------------------------------------- RAM ring
static char ramBuf[LOG_RAM_SIZE];
static uint32_t ramTotal = 0;      // bytes ever written (offset of the next byte)
static bool atLineStart = true;
static portMUX_TYPE logMux = portMUX_INITIALIZER_UNLOCKED;

// ---------------------------------------------------------------- RTC ring
// RTC_NOINIT memory keeps its contents across software restarts, panics and
// watchdog resets. After power-on it holds garbage, hence the magic number.
#define RTC_LOG_MAGIC 0xCA5E10C5u
struct RtcLog {
  uint32_t magic;
  uint32_t head;  // next write position
  uint32_t len;   // bytes held (<= LOG_RTC_SIZE)
  char data[LOG_RTC_SIZE];
};
static RTC_NOINIT_ATTR RtcLog rtcLog;

static String previousBoot;
static const char *resetReason = "unknown";
static bool resetUnexpected = false;

static inline void ringPut(const char *p, size_t n) {
  // Caller holds logMux.
  for (size_t i = 0; i < n; i++) {
    ramBuf[ramTotal % LOG_RAM_SIZE] = p[i];
    ramTotal++;
    rtcLog.data[rtcLog.head] = p[i];
    rtcLog.head = (rtcLog.head + 1) % LOG_RTC_SIZE;
    if (rtcLog.len < LOG_RTC_SIZE) rtcLog.len++;
  }
}

// Append text to both rings, stamping each new line with the uptime.
// Carriage returns are dropped (the serial port still gets them) and blank
// lines are left unstamped, so every stored line is "[uptime] text" or "".
static void capture(const char *buf, size_t size) {
  char stamp[20];
  uint32_t ms = (uint32_t)(esp_timer_get_time() / 1000);
  int stampLen = snprintf(stamp, sizeof(stamp), "[%6lu.%03lu] ",
                          (unsigned long)(ms / 1000), (unsigned long)(ms % 1000));
  portENTER_CRITICAL(&logMux);
  size_t start = 0;
  for (size_t i = 0; i < size; i++) {
    char c = buf[i];
    if (c == '\r') { // flush what came before, skip the CR
      if (i > start) ringPut(buf + start, i - start);
      start = i + 1;
      continue;
    }
    if (atLineStart && c != '\n') {
      if (i > start) ringPut(buf + start, i - start);
      ringPut(stamp, stampLen);
      start = i;
      atLineStart = false;
    }
    if (c == '\n') atLineStart = true;
  }
  if (size > start) ringPut(buf + start, size - start);
  portEXIT_CRITICAL(&logMux);
}

size_t LogTee::write(const uint8_t *buf, size_t size) {
  Serial.write(buf, size);
  capture((const char *)buf, size);
  return size;
}

// ESP-IDF log hook: keep printing to the UART as before, and capture.
static vprintf_like_t idfVprintf = nullptr;
static int idfLogHook(const char *fmt, va_list args) {
  char line[256];
  va_list copy;
  va_copy(copy, args);
  int n = vsnprintf(line, sizeof(line), fmt, copy);
  va_end(copy);
  if (n > 0) capture(line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
  return idfVprintf ? idfVprintf(fmt, args) : n;
}

static const char *describeReset(esp_reset_reason_t r, bool &unexpected) {
  unexpected = false;
  switch (r) {
  case ESP_RST_POWERON: return "power on";
  case ESP_RST_EXT: return "reset pin";
  case ESP_RST_SW: return "software restart";
  case ESP_RST_PANIC: unexpected = true; return "crash (panic)";
  case ESP_RST_INT_WDT: unexpected = true; return "interrupt watchdog";
  case ESP_RST_TASK_WDT: unexpected = true; return "task watchdog";
  case ESP_RST_WDT: unexpected = true; return "watchdog";
  case ESP_RST_DEEPSLEEP: return "wake from deep sleep";
  case ESP_RST_BROWNOUT: unexpected = true; return "brownout (power dip)";
  case ESP_RST_SDIO: return "SDIO";
  default: return "unknown";
  }
}

void logBegin() {
  esp_reset_reason_t r = esp_reset_reason();
  resetReason = describeReset(r, resetUnexpected);

  // Rescue the previous boot's tail if RTC memory survived.
  if (r != ESP_RST_POWERON && rtcLog.magic == RTC_LOG_MAGIC &&
      rtcLog.head < LOG_RTC_SIZE && rtcLog.len <= LOG_RTC_SIZE) {
    previousBoot.reserve(rtcLog.len + 1);
    uint32_t startPos = (rtcLog.head + LOG_RTC_SIZE - rtcLog.len) % LOG_RTC_SIZE;
    for (uint32_t i = 0; i < rtcLog.len; i++) {
      char c = rtcLog.data[(startPos + i) % LOG_RTC_SIZE];
      if (c == '\0') c = ' ';
      previousBoot += c;
    }
  }
  rtcLog.magic = RTC_LOG_MAGIC;
  rtcLog.head = 0;
  rtcLog.len = 0;

  idfVprintf = esp_log_set_vprintf(idfLogHook);

  Log.printf("[BOOT] Restart reason: %s%s\n", resetReason,
             resetUnexpected ? "  <-- unexpected; see the previous boot's log"
                             : "");
}

void logRead(uint32_t from, String &out, uint32_t &next, uint32_t &first) {
  portENTER_CRITICAL(&logMux);
  uint32_t total = ramTotal;
  uint32_t oldest = total > LOG_RAM_SIZE ? total - LOG_RAM_SIZE : 0;
  portEXIT_CRITICAL(&logMux);
  if (from < oldest || from > total) from = oldest;
  // Copy outside the lock in chunks; re-check that the data wasn't overwritten.
  static char chunk[512];
  uint32_t pos = from;
  while (pos < total) {
    uint32_t n = total - pos < sizeof(chunk) ? total - pos : sizeof(chunk);
    portENTER_CRITICAL(&logMux);
    uint32_t nowOldest = ramTotal > LOG_RAM_SIZE ? ramTotal - LOG_RAM_SIZE : 0;
    if (pos < nowOldest) { // overwritten while we read: skip ahead
      pos = nowOldest;
      portEXIT_CRITICAL(&logMux);
      continue;
    }
    for (uint32_t i = 0; i < n; i++) chunk[i] = ramBuf[(pos + i) % LOG_RAM_SIZE];
    portEXIT_CRITICAL(&logMux);
    out.concat(chunk, n);
    pos += n;
  }
  next = pos;
  first = oldest;
}

const String &logPrevious() { return previousBoot; }
const char *logResetReason() { return resetReason; }
bool logResetUnexpected() { return resetUnexpected; }
