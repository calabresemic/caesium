#include "log.h"
#include "net_ready.h"
#include "mqtt.h"

#include <ETH.h>
#include <NetworkClient.h>
#include <PubSubClient.h>

#include "config.h"
#include "settings.h"
#include "status.h"

static NetworkClient net;
static PubSubClient mqtt(net);
static volatile bool isConnected = false;

bool mqttIsConnected() { return isConnected; }

static String deviceId;     // "caesium_<mac>"
static String availTopic;
static String stateTopic;
static String commandTopic;
static volatile bool rebootRequested = false;

// Only "reboot" is understood. Commands arrive on <base>/command.
static void onMessage(char *topic, uint8_t *payload, unsigned int length) {
  if (commandTopic != topic) {
    return;
  }
  if (length == 6 && memcmp(payload, "reboot", 6) == 0) {
    Log.println(F("[MQTT] Reboot requested over MQTT"));
    rebootRequested = true; // acted on in the task loop, not in the callback
  } else if (length > 0) {
    Log.println(F("[MQTT] Ignoring unknown command"));
  }
}

struct Entity {
  const char *component;    // "sensor" or "binary_sensor"
  const char *key;          // unique suffix
  const char *name;
  const char *valueTemplate;
  const char *extra;        // extra JSON members, starting with ',' (or "")
};

// Keys missing from the state JSON (e.g. upstream while it has no sample)
// render as "None", which Home Assistant shows as "unknown".
static const Entity ENTITIES[] = {
    {"sensor", "source", "Time source", "{{ value_json.source }}",
     ",\"icon\":\"mdi:clock-check-outline\""},
    {"sensor", "stratum", "Stratum", "{{ value_json.stratum }}",
     ",\"state_class\":\"measurement\",\"icon\":\"mdi:layers-triple\""},
    {"binary_sensor", "synced", "Synchronized",
     "{{ 'ON' if value_json.stratum > 0 else 'OFF' }}",
     ",\"device_class\":\"running\""},
    {"binary_sensor", "gps_locked", "GPS locked",
     "{{ 'ON' if value_json.gps_locked else 'OFF' }}",
     ",\"icon\":\"mdi:crosshairs-gps\""},
    {"sensor", "gps_satellites", "Satellites used",
     "{{ value_json.gps_satellites }}",
     ",\"state_class\":\"measurement\",\"icon\":\"mdi:satellite-variant\""},
    {"sensor", "gps_fix", "GPS fix", "{{ value_json.gps_fix }}",
     ",\"icon\":\"mdi:map-marker-radius\""},
    {"sensor", "upstream", "Upstream server",
     "{{ value_json.upstream | default(None) }}",
     ",\"icon\":\"mdi:server-network\""},
    {"sensor", "upstream_delay", "Upstream round trip",
     "{{ value_json.upstream_delay_ms | default(None) }}",
     ",\"unit_of_measurement\":\"ms\",\"device_class\":\"duration\","
     "\"state_class\":\"measurement\""},
    {"sensor", "crystal_ppm", "Crystal error",
     "{{ value_json.crystal_ppm | default(None) }}",
     ",\"unit_of_measurement\":\"ppm\",\"state_class\":\"measurement\","
     "\"entity_category\":\"diagnostic\",\"icon\":\"mdi:sine-wave\""},
    {"sensor", "ntp_clients", "NTP clients", "{{ value_json.ntp_clients }}",
     ",\"state_class\":\"measurement\",\"icon\":\"mdi:devices\""},
    {"sensor", "uptime", "Uptime", "{{ value_json.uptime_s }}",
     ",\"unit_of_measurement\":\"s\",\"device_class\":\"duration\","
     "\"entity_category\":\"diagnostic\""},
    {"sensor", "ip", "IP address", "{{ value_json.ip }}",
     ",\"entity_category\":\"diagnostic\",\"icon\":\"mdi:ip-network\""},
};

static void jsonEscapeInto(String &out, const char *s) {
  for (; *s; s++) {
    if (*s == '"' || *s == '\\') out += '\\';
    out += *s;
  }
}

static void publishRestartButton(const String &dev) {
  const Settings &cfg = settings();
  String topic =
      String(cfg.haPrefix) + F("/button/") + deviceId + F("/restart/config");
  String p;
  p.reserve(512);
  p += F("{\"name\":\"Restart\",\"unique_id\":\"");
  p += deviceId;
  p += F("_restart\",\"command_topic\":\"");
  jsonEscapeInto(p, commandTopic.c_str());
  p += F("\",\"payload_press\":\"reboot\",\"retain\":false,"
         "\"availability_topic\":\"");
  jsonEscapeInto(p, availTopic.c_str());
  p += F("\",\"device_class\":\"restart\",\"entity_category\":\"config\"");
  p += dev;
  p += '}';
  mqtt.publish(topic.c_str(), p.c_str(), true);
}

static void removeRestartButton() {
  const Settings &cfg = settings();
  String topic =
      String(cfg.haPrefix) + F("/button/") + deviceId + F("/restart/config");
  mqtt.publish(topic.c_str(), "", true); // empty retained config = remove
}

static void publishDiscovery() {
  const Settings &cfg = settings();
  String dev;
  dev.reserve(256);
  dev += F(",\"device\":{\"identifiers\":[\"");
  dev += deviceId;
  dev += F("\"],\"name\":\"");
  jsonEscapeInto(dev, cfg.hostname);
  dev += F("\",\"manufacturer\":\"Caesium\",\"model\":\"ESP32-PoE-ISO NTP "
           "server\",\"configuration_url\":\"http://");
  dev += ETH.localIP().toString();
  dev += F("/\"}");

  for (const Entity &e : ENTITIES) {
    String topic = String(cfg.haPrefix) + '/' + e.component + '/' + deviceId +
                   '/' + e.key + F("/config");
    String p;
    p.reserve(640);
    p += F("{\"name\":\"");
    p += e.name;
    p += F("\",\"unique_id\":\"");
    p += deviceId;
    p += '_';
    p += e.key;
    p += F("\",\"state_topic\":\"");
    jsonEscapeInto(p, stateTopic.c_str());
    p += F("\",\"availability_topic\":\"");
    jsonEscapeInto(p, availTopic.c_str());
    p += F("\",\"value_template\":\"");
    jsonEscapeInto(p, e.valueTemplate);
    p += '"';
    p += e.extra;
    p += dev;
    p += '}';
    if (!mqtt.publish(topic.c_str(), p.c_str(), true)) {
      Log.printf("[MQTT] Discovery publish failed for %s (%u bytes)\n",
                    e.key, (unsigned)p.length());
    }
    mqtt.loop();
  }
  // Entities from earlier firmware: an empty retained config removes them
  // from Home Assistant instead of leaving them "unavailable".
  static const char *const RETIRED[] = {"sensor/%s/ntp_responses/config",
                                        "sensor/%s/gnss_used/config"};
  for (const char *fmt : RETIRED) {
    char t[128];
    snprintf(t, sizeof(t), fmt, deviceId.c_str());
    mqtt.publish((String(cfg.haPrefix) + '/' + t).c_str(), "", true);
  }

  if (cfg.mqttCommands) {
    publishRestartButton(dev);
  } else {
    removeRestartButton();
  }
  Log.println(F("[MQTT] Home Assistant discovery published"));
}

static void publishState() {
  DeviceStatus st;
  getDeviceStatus(st);
  String json = deviceStatusJson(st, false); // no per-constellation detail: it churns
  mqtt.publish(stateTopic.c_str(), json.c_str(), true);
}

static void mqttTask(void *) {
  const Settings &cfg = settings();

  String mac = ETH.macAddress();
  mac.replace(":", "");
  mac.toLowerCase();
  deviceId = String("caesium_") + mac;
  availTopic = String(cfg.mqttTopic) + F("/availability");
  stateTopic = String(cfg.mqttTopic) + F("/state");
  commandTopic = String(cfg.mqttTopic) + F("/command");
  String clientId = String("caesium-") + mac;

  mqtt.setServer(cfg.mqttHost, cfg.mqttPort);
  mqtt.setBufferSize(2048);
  mqtt.setKeepAlive(30);
  mqtt.setSocketTimeout(5);
  mqtt.setCallback(onMessage);

  uint32_t backoffS = 5;
  int64_t nextAttempt = 0, lastPublish = 0;
  Log.printf("[MQTT] Publishing to %s:%u under %s/\n", cfg.mqttHost,
                cfg.mqttPort, cfg.mqttTopic);

  for (;;) {
    int64_t now = esp_timer_get_time();
    if (!ETH.hasIP() || !networkSettled()) {
      isConnected = false;
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (!mqtt.connected()) {
      isConnected = false;
      if (now >= nextAttempt) {
        const char *user = cfg.mqttUser[0] ? cfg.mqttUser : nullptr;
        const char *pass = cfg.mqttPass[0] ? cfg.mqttPass : nullptr;
        if (mqtt.connect(clientId.c_str(), user, pass, availTopic.c_str(), 0,
                         true, "offline")) {
          Log.printf("[MQTT] Connected to %s:%u\n", cfg.mqttHost,
                        cfg.mqttPort);
          isConnected = true;
          backoffS = 5;
          mqtt.publish(availTopic.c_str(), "online", true);
          if (cfg.mqttCommands) {
            // Clear any retained command *before* subscribing, so a stray
            // retained "reboot" can't put the board into a reboot loop.
            mqtt.publish(commandTopic.c_str(), "", true);
            mqtt.subscribe(commandTopic.c_str());
          }
          if (cfg.haDiscovery) {
            publishDiscovery();
          }
          publishState();
          lastPublish = esp_timer_get_time();
        } else {
          // PubSubClient state(): -2 network, 4 bad credentials, 5 not authorized
          Log.printf("[MQTT] Connect to %s:%u failed (state %d), retry in "
                        "%lu s\n",
                        cfg.mqttHost, cfg.mqttPort, mqtt.state(),
                        (unsigned long)backoffS);
          nextAttempt = now + (int64_t)backoffS * 1000000LL;
          backoffS = backoffS * 2 > 300 ? 300 : backoffS * 2;
        }
      }
    } else {
      isConnected = true;
      mqtt.loop();
      if (rebootRequested) {
        // Say goodbye properly so Home Assistant shows "unavailable" at once
        // instead of waiting for the broker's keepalive timeout.
        mqtt.publish(availTopic.c_str(), "offline", true);
        mqtt.loop();
        mqtt.disconnect();
        vTaskDelay(pdMS_TO_TICKS(300));
        ESP.restart();
      }
      if (now - lastPublish >= (int64_t)MQTT_PUBLISH_INTERVAL_S * 1000000LL) {
        publishState();
        lastPublish = now;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

void startMqtt() {
  static bool started = false;
  if (started || !settings().mqttEnabled || settings().mqttHost[0] == '\0') {
    return;
  }
  started = true;
  // Core 0, priority 1 (same as the web page): never competes with the GPS
  // loop on core 1 or with NTP replies in lwIP's tcpip_thread.
  xTaskCreatePinnedToCore(mqttTask, "mqtt", 6144, NULL, 1, NULL, 0);
}
