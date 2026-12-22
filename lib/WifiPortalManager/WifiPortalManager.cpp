#include "WifiPortalManager.h"
#include <Arduino.h>
#include <ESP8266WiFi.h>

static const char* wifi_status_name(uint8_t status) {
    switch (status) {
        case WL_IDLE_STATUS: return "IDLE";
        case WL_NO_SSID_AVAIL: return "SSID_NOT_FOUND";
        case WL_SCAN_COMPLETED: return "SCAN_COMPLETED";
        case WL_CONNECTED: return "CONNECTED";
        case WL_CONNECT_FAILED: return "CONNECT_FAILED";
        case WL_CONNECTION_LOST: return "CONNECTION_LOST";
        case WL_DISCONNECTED: return "DISCONNECTED";
        default: return "UNKNOWN";
    }
}

bool wifi_has_credentials() {
    return WiFi.SSID().length() > 0;
}

WifiResult wifi_connect(int max_attempts, int attempt_timeout_s, int delay_between_s,
                        void (*led_tick)(uint32_t)) {
    Serial.printf("[WiFi] Saved SSID: %s\n", WiFi.SSID().c_str());
    WiFi.mode(WIFI_STA);

    for (int attempt = 1; attempt <= max_attempts; attempt++) {
        Serial.printf("[WiFi] Attempt %d/%d connecting...\n", attempt, max_attempts);
        WiFi.begin();  // no args — uses saved credentials
        unsigned long deadline = millis() + (unsigned long)attempt_timeout_s * 1000;
        while (millis() < deadline) {
            if (led_tick) led_tick(millis());
            if (WiFi.status() == WL_CONNECTED) {
                Serial.printf("[WiFi] Attempt %d/%d connected\n", attempt, max_attempts);
                return WIFI_OK;
            }
            delay(100);
            yield();
        }
        uint8_t status = WiFi.status();
        Serial.printf("[WiFi] Attempt %d/%d failed, status=%d (%s)\n",
                      attempt, max_attempts, status, wifi_status_name(status));
        if (attempt < max_attempts) {
            unsigned long gap_end = millis() + (unsigned long)delay_between_s * 1000;
            while (millis() < gap_end) {
                if (led_tick) led_tick(millis());
                delay(100);
                yield();
            }
        }
    }
    Serial.println("[WiFi] All attempts exhausted — connection failed");
    return WIFI_FAILED;
}

WifiResult wifi_open_portal(WiFiManager& mgr, const char* ap_name, int timeout_s,
                             void (*led_tick)(uint32_t),
                             bool use_auto_connect) {
    mgr.setConfigPortalBlocking(false);
    mgr.setConfigPortalTimeout(timeout_s);
    if (use_auto_connect) {
        mgr.autoConnect(ap_name);
    } else {
        mgr.startConfigPortal(ap_name);
    }
    Serial.printf("[WiFi] Portal started: %s (timeout %ds)\n", ap_name, timeout_s);

    while (mgr.getConfigPortalActive()) {
        mgr.process();
        led_tick(millis());
        yield();
    }

    if (WiFi.status() == WL_CONNECTED) {
        Serial.println("[WiFi] Portal: saved and connected");
        return PORTAL_SAVED;
    }
    Serial.println("[WiFi] Portal: timed out");
    return PORTAL_TIMEOUT;
}
