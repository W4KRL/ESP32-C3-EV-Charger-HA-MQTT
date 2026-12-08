/**
 * @file wifiConnection.h
 * @brief Wi-Fi connection, link diagnostics, weak-signal roaming, and OTA interface.
 *
 * @details
 * Declares the functions that establish and maintain the local Wi-Fi
 * connection, record why the link drops, move the station to a stronger AP
 * when it is stuck on a weak one, and initialize ArduinoOTA.
 *
 * @author Karl Berger with Claude
 * @date 2026.12.07
 */

#pragma once

#include <stdint.h>

// Pseudo reason codes for disconnects the firmware itself initiates.
// Real 802.11 / ESP-IDF reason codes are all below 256.
static constexpr uint16_t WIFI_REASON_LIVENESS = 1000; // MQTT liveness watchdog forced a reconnect
static constexpr uint16_t WIFI_REASON_ROAM = 1001;     // weak-signal roam to a stronger AP

void initWifiDiagnostics();               // Register Wi-Fi event handler; call before wifiConnect()
bool wifiConnect();                       // Connect to local Wi-Fi (strongest AP)
void wifiDisconnect(uint16_t why);        // Firmware-initiated disconnect, tagged with a pseudo reason
bool wifiBetterApAvailable(bool busy);    // Weak-signal check; true when a stronger AP should be joined
const char *wifiReasonName(uint16_t code); // "200 BEACON_TIMEOUT", "LIVENESS", "none", ...
const char *resetReasonName();            // Why the chip last booted: "POWERON", "BROWNOUT", ...

// Link diagnostics since boot, published with every reading
extern volatile uint16_t wifiDropReason;  // Reason the last established link was lost
extern volatile uint16_t wifiRetryReason; // Reason the last failed (re)connect attempt failed
extern volatile uint32_t wifiDrops;       // Unplanned link losses (incl. liveness resets)
extern volatile uint32_t wifiRoams;       // Firmware-initiated roams to a stronger AP

void initOTA(); // Establish Over The Air update service
