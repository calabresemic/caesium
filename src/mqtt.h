#ifndef CAESIUM_MQTT_H
#define CAESIUM_MQTT_H

/**
 * MQTT status publisher (client only; it subscribes to nothing).
 *
 *   <base>/availability  "online" / "offline" (retained, offline is the LWT)
 *   <base>/state         status JSON every MQTT_PUBLISH_INTERVAL_S (retained)
 *
 * With Home Assistant discovery on, retained config messages under
 * <prefix>/sensor/... and <prefix>/binary_sensor/... make the board appear as
 * a device with its sensors, no YAML needed.
 *
 * Runs in its own low-priority task on core 0. Does nothing unless MQTT is
 * enabled in settings.
 */
void startMqtt();

#endif // CAESIUM_MQTT_H
