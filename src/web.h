#ifndef CAESIUM_WEB_H
#define CAESIUM_WEB_H

/**
 * Settings web page on port 80, plus the USB serial console
 * (type `help` at 115200 baud).
 *
 * Runs in its own low-priority task on core 0, so page loads never compete
 * with loop()'s GPS UART service on core 1 and stay below lwIP's tcpip_thread,
 * where NTP replies are timestamped and sent.
 */
void startWebServer();

#endif // CAESIUM_WEB_H
