#ifndef GPS_DIAG_H
#define GPS_DIAG_H

#include <stdint.h>

/**
 * Called when the GPS module didn't answer. Listens to the two UART wires
 * and logs a plain-language verdict: nothing on the wire, TX/RX swapped,
 * wrong baud rate, or the module talking but not hearing us. The verdict is
 * logged when it changes (and every 10 minutes while it stays the same).
 *
 * Leaves Serial1 running on rxPin/txPin at the returned baud rate, or at
 * `baud` if nothing readable was heard.
 *
 * @return baud rate at which valid NMEA or UBX was heard on rxPin, or 0.
 */
uint32_t gpsDiagnoseUart(int rxPin, int txPin, uint32_t baud);

/** Short summary of the last diagnosis ("" until one has run). */
const char *gpsDiagSummary();

#endif // GPS_DIAG_H
