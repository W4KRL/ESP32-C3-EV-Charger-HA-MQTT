/**
 * @file mqttConnection.cpp
 * @brief MQTT client implementation: broker connection, HA discovery, and telemetry publishing.
 *
 * @details
 * Defines the shared PubSubClient/WiFiClient instances declared in
 * mqttConnection.h, and implements connection management (with LWT-based
 * availability reporting), periodic power-reading publication, and
 * Home Assistant MQTT discovery registration for all sensor entities.
 *
 * @author Karl Berger with Claude
 * @date 2026.12.07
 */

#include "mqttConnection.h" // Self-header
#include "alertFlash.h"     // Bicolor LED status and alert patterns
#include "config.h"         // Credentials and parameters
#include "wifiConnection.h" // Wi-Fi link diagnostics
#include <Arduino.h>        // temperatureRead()
#include <ArduinoJson.h>    // JSON library
#include <WiFi.h>           // Wi-Fi library
#include <esp_timer.h>      // esp_timer_get_time() for uptime


WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);

/**
 * @brief Connect to MQTT broker and register discovery, with bounded retry.
 * @return true if connected and discovery published, false if timed out.
 * @warning Blocking. Caller must decide retry/reboot behavior on failure.
 */
bool mqttConnect() {
  unsigned long startAttempt = millis();

  while (!mqtt.connected()) {
    if (millis() - startAttempt >= MQTT_CONNECT_TIMEOUT_MS) {
      setBicolorLedState(LED_RED_FAST);
      Serial.println("MQTT connect timed out");
      return false;
    }

    Serial.print("MQTT connecting...");
    if (mqtt.connect(MQTT_CLIENT_ID, MQTT_USER, MQTT_PASS,
                     MQTT_TOPIC_STATUS, /*willQoS=*/1, /*willRetain=*/true, "offline")) {
      Serial.println(" connected");
      mqtt.publish(MQTT_TOPIC_STATUS, "online", /*retain=*/true);
      publishDiscovery(); // register sensors with HA on each connection
      setBicolorLedState(LED_GREEN_STEADY);
      return true;
    } else {
      Serial.printf(" failed rc=%d, retry 5s\n", mqtt.state());
      unsigned long retryStart = millis();
      while (millis() - retryStart < 5000) {
        updateBicolorLed(); // sustain flash during retry wait
        delay(100);
      }
    }
  }
  return true; // unreachable, but keeps compiler happy re: all paths returning
} // mqttConnect()

void publishReading() {
  JsonDocument doc;
  doc["vrms"] = serialized(String(reading.vrms, 1));
  doc["irms"] = serialized(String(reading.irms, 3));
  doc["watts"] = serialized(String(reading.realPower, 1));
  doc["va"] = serialized(String(reading.va, 1));
  doc["pf"] = serialized(String(reading.pf, 3));
  doc["rssi"] = WiFi.RSSI();
  doc["bssid"] = WiFi.BSSIDstr();
  doc["fw"] = FW_VERSION;
  // ESP32-C3 internal die temperature (deg C). Read here, once per publish,
  // and never inside the measure() burst, so it cannot disturb ADC sample
  // timing. This is die temperature, not ambient: it runs several degrees
  // above the enclosure air due to Wi-Fi self-heating, and its absolute
  // offset varies chip to chip. Use it for trends/correlation only.
  doc["chip_temp"] = serialized(String(temperatureRead(), 1));
  // Link diagnostics: why the chip last booted, why the link last dropped,
  // why the last reconnect attempt failed, and counts since boot.
  doc["reset"] = resetReasonName();
  doc["drop_rsn"] = String(wifiReasonName(wifiDropReason)); // copy: static buffer is reused
  doc["retry_rsn"] = String(wifiReasonName(wifiRetryReason));
  doc["drops"] = (uint32_t)wifiDrops; // cast: ArduinoJson rejects volatile
  doc["roams"] = (uint32_t)wifiRoams;
  doc["uptime"] = (uint32_t)(esp_timer_get_time() / 1000000ULL); // seconds, no 49-day wrap

  char buf[384];
  serializeJson(doc, buf, sizeof(buf));

  bool ok = mqtt.publish(MQTT_TOPIC_POWER, buf);
  Serial.printf("TX: %s\n", buf);

  if (ok) {
    lastSuccessfulPublish = millis();
  } else {
    Serial.println(F("MQTT publish failed"));
  }
} // publishReading()

void publishDiscovery() {
  struct SensorDef {
    const char *name;
    const char *id;
    const char *unit;
    const char *deviceClass;
    const char *icon;
    const char *category;
    const char *stateClass;
    bool forceUpdate;
  };

  // clang-format off
static const SensorDef sensors[] = {
  { "AC Voltage",       "vrms",  "V",   "voltage",         nullptr,                    nullptr,       "measurement", true  },
  { "AC Current",       "irms",  "A",   "current",         nullptr,                    nullptr,       "measurement", true  },
  { "Real Power",       "watts", "W",   "power",           nullptr,                    nullptr,       "measurement", false },
  { "Apparent Power",   "va",    "VA",  nullptr,           "mdi:sine-wave",            nullptr,       "measurement", false },
  { "Power Factor",     "pf",    "",    "power_factor",    nullptr,                    nullptr,       "measurement", false },
  { "RSSI",              "rssi", "dBm", "signal_strength", nullptr,                    "diagnostic",  "measurement", false },
  { "WiFi BSSID",       "bssid", "",    nullptr,           "mdi:access-point-network", "diagnostic",   nullptr,      false },
  { "Firmware",         "fw",    "",    nullptr,           "mdi:chip",                 "diagnostic",   nullptr,      false },
  { "Chip Temperature", "chip_temp", "°C", "temperature",  nullptr,                    "diagnostic",  "measurement", false },
  { "Reset Reason",     "reset", "",    nullptr,           "mdi:restart",              "diagnostic",   nullptr,      false },
  { "WiFi Drop Reason", "drop_rsn", "", nullptr,           "mdi:wifi-alert",           "diagnostic",   nullptr,      false },
  { "WiFi Retry Reason","retry_rsn", "",nullptr,           "mdi:wifi-refresh",         "diagnostic",   nullptr,      false },
  { "WiFi Drops",       "drops", "",    nullptr,           "mdi:counter",              "diagnostic",  "measurement", false },
  { "WiFi Roams",       "roams", "",    nullptr,           "mdi:swap-horizontal",      "diagnostic",  "measurement", false },
  { "Uptime",           "uptime", "s",  "duration",        nullptr,                    "diagnostic",   nullptr,      false },
};
  // clang-format on

  Serial.printf("Buffer size: %d, Max packet: %d\n", mqtt.getBufferSize(), MQTT_MAX_PACKET_SIZE); // ← add this line here, before the loop

  for (const auto &s : sensors) {
    char topic[128];
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/%s/config", MQTT_CLIENT_ID, s.id);

    JsonDocument doc;
    doc["name"] = s.name;
    doc["unique_id"] = String(MQTT_CLIENT_ID) + "_" + s.id;
    doc["state_topic"] = MQTT_TOPIC_POWER;
    doc["value_template"] = String("{{ value_json.") + s.id + " }}";
    doc["unit_of_measurement"] = s.unit;
    if (s.deviceClass)
      doc["device_class"] = s.deviceClass;
    if (s.icon)
      doc["icon"] = s.icon;
    if (s.category)
      doc["entity_category"] = s.category;
    if (s.stateClass)
      doc["state_class"] = s.stateClass;
    if (s.forceUpdate)
      doc["force_update"] = true;
    if (strcmp(s.id, "uptime") == 0)
      doc["suggested_display_precision"] = 0; // whole seconds
    doc["availability_topic"] = MQTT_TOPIC_STATUS;
    doc["payload_available"] = "online";
    doc["payload_not_available"] = "offline";

    JsonObject device = doc["device"].to<JsonObject>();
    device["identifiers"][0] = MQTT_CLIENT_ID;
    device["name"] = "AC Power Monitor";
    device["model"] = "ESP32-C3";
    device["manufacturer"] = "W4KRL";

    char buf[512];
    size_t len = serializeJson(doc, buf, sizeof(buf));
    bool ok = mqtt.publish(topic, buf, /*retain=*/true);
    Serial.printf("Discovery: %s len=%d %s\n", topic, len, ok ? "OK" : "FAILED"); // ← replaces the old Serial.printf("Discovery: %s\n", topic);
  }
} // publishDiscovery()
