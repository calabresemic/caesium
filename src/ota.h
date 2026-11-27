#ifndef CAESIUM_OTA_H
#define CAESIUM_OTA_H

#include <Arduino.h>

/*
 * Firmware updates from the web page, with automatic rollback.
 *
 * The bootloader boots a newly uploaded image once in "pending verify" state.
 * This firmware confirms itself only after OTA_CONFIRM_AFTER_S seconds of
 * running with the network up. If it crashes or resets before that, the
 * bootloader goes back to the previous image on the next boot; if the
 * network never comes up within OTA_NETWORK_DEADLINE_S, it rolls back itself.
 */
#ifndef OTA_CONFIRM_AFTER_S
#define OTA_CONFIRM_AFTER_S 60
#endif
#ifndef OTA_NETWORK_DEADLINE_S
#define OTA_NETWORK_DEADLINE_S 300
#endif

/** Start the rollback health check. Call early in setup(). */
void startOtaHealthCheck();

/** True while this image is still on probation after an update. */
bool otaPendingVerify();

/** e.g. "2026-11-27 22:20 UTC (a2773f4-dirty)" */
String firmwareBuildTime();

/** Partition label this image runs from ("app0" / "app1"). */
const char *firmwareSlot();

/**
 * Check the first bytes of an uploaded file. Returns nullptr if it looks like
 * an ESP32 application image, otherwise a message for the user.
 */
const char *checkFirmwareHeader(const uint8_t *buf, size_t len);

#endif // CAESIUM_OTA_H
