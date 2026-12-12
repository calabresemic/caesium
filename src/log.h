#ifndef CAESIUM_LOG_H
#define CAESIUM_LOG_H

#include <Arduino.h>

/**
 * Log output that goes to the USB serial port *and* a RAM buffer the web page
 * can show. Use it exactly like Serial: Log.printf(...), Log.println(...).
 *
 * - Current boot: the last LOG_RAM_SIZE bytes, each line stamped with uptime.
 * - Previous boot: the last LOG_RTC_SIZE bytes before the latest restart are
 *   kept in RTC memory, which survives software restarts, crashes and
 *   watchdog resets (not power loss), together with the restart reason.
 * - ESP-IDF's own log messages (e.g. Ethernet driver errors) are captured too.
 */
#ifndef LOG_RAM_SIZE
#define LOG_RAM_SIZE 8192
#endif
#ifndef LOG_RTC_SIZE
#define LOG_RTC_SIZE 3072
#endif

class LogTee : public Print {
public:
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t *buf, size_t size) override;
  using Print::write;
};

extern LogTee Log;

/** Call right after Serial.begin(): rescues the previous boot's log, records
 *  the restart reason, and hooks ESP-IDF logging. */
void logBegin();

/**
 * Read the current boot's log from byte offset `from` (offsets count every
 * byte ever logged since boot). Appends to `out`, sets `next` to the offset to
 * ask for next time and `first` to the oldest offset still held (so a gap
 * means the buffer wrapped in between).
 */
void logRead(uint32_t from, String &out, uint32_t &next, uint32_t &first);

/** The tail of the previous boot's log ("" if none survived). */
const String &logPrevious();

/** Why the board last restarted, e.g. "software restart", "crash (panic)". */
const char *logResetReason();

/** True if the last restart looks unplanned (crash, watchdog, brownout). */
bool logResetUnexpected();

#endif // CAESIUM_LOG_H
