/**
 * @file wifiConnection.cpp
 * @brief Wi-Fi connection, link diagnostics, weak-signal roaming, and OTA implementation.
 *
 * @details
 * Connects to the configured local Wi-Fi network in station mode and
 * blocks until association completes. Records the 802.11 reason code each
 * time the link drops (or a reconnect attempt fails) so the cause of an
 * outage is published to Home Assistant once the link returns.
 *
 * The ESP32 station never roams on its own: once associated it stays on that
 * AP until the link fails, even if a much stronger AP is available.
 * wifiBetterApAvailable() covers that case: after the RSSI has stayed below
 * ROAM_RSSI_DBM for ROAM_WEAK_MS, it scans and reports whether another AP on
 * the same SSID is at least ROAM_MIN_GAIN_DB stronger. The caller then does
 * the reconnect, which picks the strongest AP.
 *
 * Initializes ArduinoOTA with a hostname and password. OTA status is sent to
 * serial during updates.
 *
 * @author Karl Berger with Claude
 * @date 2026.12.07
 */

#include "wifiConnection.h" // Self header
#include "alertFlash.h"     // Mode indications
#include "config.h"         // Credentials and roaming parameters
#include <ArduinoOTA.h>     // OTA library
#include <WiFi.h>           // Wi-Fi library
#include <esp_system.h>     // esp_reset_reason()
#include <esp_wifi.h>       // For esp_wifi_get_config/set_config (AP scan/sort settings)

// ─── Link diagnostics ───────────────────────────────────────────────────────
// Written from the Wi-Fi event task, read from loop(); 16/32-bit aligned
// stores are atomic on the ESP32-C3, so volatile is sufficient here.
volatile uint16_t wifiDropReason = 0;
volatile uint16_t wifiRetryReason = 0;
volatile uint32_t wifiDrops = 0;
volatile uint32_t wifiRoams = 0;

static volatile bool linkUp = false;             // true between GOT_IP and the next disconnect
static volatile uint16_t pendingIntentional = 0; // pseudo reason for a firmware-initiated disconnect

/**
 * @brief Wi-Fi event handler: classify every station disconnect.
 *
 * A disconnect while the link was up is a "drop" (what took the link down).
 * A disconnect while not up is a failed (re)connect attempt (why it could
 * not get back on). Firmware-initiated disconnects are tagged with the
 * pseudo reason set by wifiDisconnect() instead of the generic ASSOC_LEAVE.
 */
static void onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  switch (event) {
  case ARDUINO_EVENT_WIFI_STA_GOT_IP:
    linkUp = true;
    break;

  case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
    uint16_t reason = info.wifi_sta_disconnected.reason;
    if (linkUp) {
      linkUp = false;
      uint16_t why = pendingIntentional;
      pendingIntentional = 0;
      if (why == WIFI_REASON_ROAM) {
        wifiRoams++; // planned move, not a failure
      } else {
        wifiDrops++;
      }
      wifiDropReason = why ? why : reason;
    } else {
      wifiRetryReason = reason;
    }
    break;
  }

  default:
    break;
  }
} // onWifiEvent()

void initWifiDiagnostics() {
  WiFi.onEvent(onWifiEvent);
} // initWifiDiagnostics()

/**
 * @brief Firmware-initiated disconnect, recorded with a pseudo reason code.
 * @param why WIFI_REASON_LIVENESS or WIFI_REASON_ROAM.
 */
void wifiDisconnect(uint16_t why) {
  // Tag only a live link; if it is already down, a stale tag would
  // mislabel the next genuine drop.
  pendingIntentional = linkUp ? why : 0;
  WiFi.disconnect();
} // wifiDisconnect()

/**
 * @brief Name a Wi-Fi disconnect reason code (ESP-IDF wifi_err_reason_t) or pseudo code.
 * @return Pointer to a static buffer, e.g. "200 BEACON_TIMEOUT". Valid until the next call.
 */
const char *wifiReasonName(uint16_t code) {
  const char *name;
  switch (code) {
  case 0: return "none";
  case WIFI_REASON_LIVENESS: return "LIVENESS";
  case WIFI_REASON_ROAM: return "ROAM";
  case 1: name = "UNSPECIFIED"; break;
  case 2: name = "AUTH_EXPIRE"; break;
  case 3: name = "AUTH_LEAVE"; break;
  case 4: name = "ASSOC_EXPIRE"; break;
  case 5: name = "ASSOC_TOOMANY"; break;
  case 6: name = "NOT_AUTHED"; break;
  case 7: name = "NOT_ASSOCED"; break;
  case 8: name = "ASSOC_LEAVE"; break;
  case 9: name = "ASSOC_NOT_AUTHED"; break;
  case 15: name = "4WAY_HANDSHAKE_TIMEOUT"; break;
  case 16: name = "GROUP_KEY_UPDATE_TIMEOUT"; break;
  case 23: name = "802_1X_AUTH_FAILED"; break;
  case 200: name = "BEACON_TIMEOUT"; break;
  case 201: name = "NO_AP_FOUND"; break;
  case 202: name = "AUTH_FAIL"; break;
  case 203: name = "ASSOC_FAIL"; break;
  case 204: name = "HANDSHAKE_TIMEOUT"; break;
  case 205: name = "CONNECTION_FAIL"; break;
  case 206: name = "AP_TSF_RESET"; break;
  case 207: name = "ROAMING"; break;
  default: name = nullptr; break;
  }
  static char buf[32];
  if (name)
    snprintf(buf, sizeof(buf), "%u %s", (unsigned)code, name);
  else
    snprintf(buf, sizeof(buf), "%u", (unsigned)code);
  return buf;
} // wifiReasonName()

/**
 * @brief Name the reason for the most recent chip reset.
 * POWERON = power was removed (e.g. supply dropout); BROWNOUT = supply sagged.
 */
const char *resetReasonName() {
  switch (esp_reset_reason()) {
  case ESP_RST_POWERON: return "POWERON";
  case ESP_RST_EXT: return "EXTERNAL";
  case ESP_RST_SW: return "SOFTWARE";
  case ESP_RST_PANIC: return "PANIC";
  case ESP_RST_INT_WDT: return "INT_WDT";
  case ESP_RST_TASK_WDT: return "TASK_WDT";
  case ESP_RST_WDT: return "WDT";
  case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
  case ESP_RST_BROWNOUT: return "BROWNOUT";
  case ESP_RST_SDIO: return "SDIO";
  default: return "UNKNOWN";
  }
} // resetReasonName()

/**
 * @brief Connect to WiFi with a full channel scan on every connection.
 * @return true if connected, false if timed out.
 * @warning Blocking. Caller must decide retry/reboot behavior on failure.
 */
bool wifiConnect() {
  setBicolorLedState(LED_GREEN_FAST); // fast green = attempting to connect

  // DHCP hostname shown in the router's client list. Must be set before
  // WiFi.mode() starts the station interface, or the default
  // "esp32c3-XXXXXX" name is sent. Reuses OTA_HOSTNAME so the router name,
  // mDNS name, and OTA name all match. Hyphens, not underscores: DHCP
  // hostnames allow only letters, digits, and hyphens (RFC 1123).
  WiFi.setHostname(OTA_HOSTNAME);

  WiFi.mode(WIFI_STA);  // set station mode (client, not AP or dual mode)
  WiFi.setSleep(false); // keep the radio active to maintain a stable network connection
                        // (disables WiFi modem-sleep power saving, which can cause
                        // choppy/laggy connections on ESP32)

  // Set SSID/password without connecting yet, so our scan/sort override
  // below isn't clobbered by WiFi.begin()'s own internal config write
  WiFi.begin(WIFI_SSID, WIFI_PASS, 0, nullptr, /*connect=*/false);

  // Force a full-channel scan and RSSI-based AP selection so OneMesh
  // picks the strongest AP sharing the SSID, not just the first to answer
  wifi_config_t conf;                               // Low-level ESP-IDF config struct
  esp_wifi_get_config(WIFI_IF_STA, &conf);          // Read back what WiFi.begin() just wrote
  conf.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;     // Scan every channel instead of stopping at first match
  conf.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL; // Rank candidates by RSSI, strongest first
  esp_wifi_set_config(WIFI_IF_STA, &conf);          // Write the modified config back

  esp_wifi_connect(); // now actually connect, with our scan/sort settings intact
  Serial.print("WiFi connecting");

  unsigned long startAttempt = millis(); // mark the start of the connection attempt
  while (WiFi.status() != WL_CONNECTED) {
    // Bail out if we've been trying too long
    if (millis() - startAttempt >= WIFI_CONNECT_TIMEOUT_MS) {
      setBicolorLedState(LED_RED_FAST); // fast red = connection failure
      Serial.printf("\nWiFi connect timed out, last reason: %s\n", wifiReasonName(wifiRetryReason));
      return false;
    }
    updateBicolorLed(); // keep flash alive during blocking wait
    delay(500);         // brief pause between status checks
    Serial.print(".");  // simple progress indicator on Serial Monitor
  }

  // WL_CONNECTED reached — print the assigned IP, AP, and signal
  Serial.printf("\nConnected — IP: %s  BSSID: %s  RSSI: %d dBm\n",
                WiFi.localIP().toString().c_str(), WiFi.BSSIDstr().c_str(), WiFi.RSSI());
  return true;
} // wifiConnect()

/**
 * @brief Weak-signal roam check. Call every loop() pass; it self-throttles.
 *
 * @param busy true while charging; the scan and reconnect are deferred
 *        (the weak-signal timer keeps running) so a reading is never lost
 *        mid-charge.
 * @return true when the RSSI has stayed below ROAM_RSSI_DBM for ROAM_WEAK_MS
 *         and a scan found another AP on the same SSID at least
 *         ROAM_MIN_GAIN_DB stronger. The caller should then reconnect.
 *
 * @note The scan blocks for roughly 13 channels x ROAM_SCAN_MS_PER_CH
 *       (~1.6 s); it runs at most once per ROAM_COOLDOWN_MS.
 */
bool wifiBetterApAvailable(bool busy) {
  static bool weak = false;
  static unsigned long weakSince = 0;
  static unsigned long lastSampleMs = 0;
  static unsigned long lastScanMs = 0;
  static bool scanned = false;

  if (WiFi.status() != WL_CONNECTED) {
    weak = false; // fresh link gets a fresh weak-signal timer
    return false;
  }
  if (millis() - lastSampleMs < ROAM_SAMPLE_MS)
    return false;
  lastSampleMs = millis();

  int rssi = WiFi.RSSI();
  if (rssi > ROAM_RSSI_DBM) {
    weak = false;
    return false;
  }
  if (!weak) {
    weak = true;
    weakSince = millis();
    return false;
  }
  if (millis() - weakSince < ROAM_WEAK_MS || busy)
    return false;
  if (scanned && millis() - lastScanMs < ROAM_COOLDOWN_MS)
    return false;

  scanned = true;
  lastScanMs = millis();

  String current = WiFi.BSSIDstr();
  int n = WiFi.scanNetworks(/*async=*/false, /*hidden=*/false, /*passive=*/false, ROAM_SCAN_MS_PER_CH);
  int best = -127;
  String bestBssid;
  for (int i = 0; i < n; i++) {
    if (WiFi.SSID(i) == WIFI_SSID && WiFi.BSSIDstr(i) != current && WiFi.RSSI(i) > best) {
      best = WiFi.RSSI(i);
      bestBssid = WiFi.BSSIDstr(i);
    }
  }
  WiFi.scanDelete();

  if (n > 0 && best >= rssi + ROAM_MIN_GAIN_DB) {
    Serial.printf("Roam: on %s at %d dBm, %s available at %d dBm\n", current.c_str(), rssi,
                  bestBssid.c_str(), best);
    weak = false;
    return true;
  }
  Serial.printf("Roam check: on %s at %d dBm, nothing >= %d dB better\n", current.c_str(), rssi,
                ROAM_MIN_GAIN_DB);
  return false;
} // wifiBetterApAvailable()

void initOTA() {
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);

  ArduinoOTA.onStart([]() {
    Serial.println("OTA start");
  });
  ArduinoOTA.onEnd([]() {
    Serial.println("\nOTA complete");
  });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    Serial.printf("OTA %u%%\r", progress / (total / 100));
  });
  ArduinoOTA.onError([](ota_error_t error) {
    Serial.printf("OTA error [%u]\n", error);
  });

  ArduinoOTA.begin();
  Serial.println("OTA ready");
} // initOTA()
