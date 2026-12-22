#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <WiFiManager.h>
#include <PubSubClient.h>
#include <DHT.h>
#include "ConfigManager.h"
#include "WifiPortalManager.h"
#include "MqttClient.h"
#include "LedIndicator.h"
#include "DhtSensor.h"
#include "utils.h"

#define DHT_PIN                   14
#define DHT_TYPE                  DHT11
#define DHT_POWER_PIN             5     // D1 = GPIO5, feeds DHT11 VCC
#define DHT_WARMUP_MS             5000UL
#define NUM_READS                 3
#define BATTERY_ADC_SCALE         (4.384f / 1023.0f)
#define BATTERY_CALIBRATION_OFFSET_V (-0.10f)
#define NO_BATTERY_MAX_V          1.0f
#define USB_INTERVAL_S            30
#define SLEEP_MAGIC               0xDEADBEEF
#define SLEEP_MAX_S               4294
#define WIFI_MAX_ATTEMPTS         3
#define WIFI_ATTEMPT_TIMEOUT_S    10
#define WIFI_RETRY_DELAY_S        2
#define MQTT_MAX_ATTEMPTS         3
#define MQTT_ATTEMPT_TIMEOUT_S    5
#define ERROR_LED_DURATION_MS     60000

DHT dht(DHT_PIN, DHT_TYPE);
PubSubClient mqtt_client;

static Config* portal_cfg_ptr = nullptr;
static WiFiManagerParameter* portal_params[10] = {nullptr};
static bool portal_save_fired = false;
static bool usb_only = false;
static unsigned long dht_powered_at = 0;

static void dht_power_on() {
    pinMode(DHT_POWER_PIN, OUTPUT);
    digitalWrite(DHT_POWER_PIN, HIGH);
    dht.begin();
    dht_powered_at = millis();
}

static void dht_power_off() {
    pinMode(DHT_POWER_PIN, OUTPUT);
    digitalWrite(DHT_POWER_PIN, LOW);
    // Hold data low too, or its pull-up would back-power the sensor
    pinMode(DHT_PIN, OUTPUT);
    digitalWrite(DHT_PIN, LOW);
}

static float read_battery_v() {
    return (float)analogRead(A0) * BATTERY_ADC_SCALE
         + BATTERY_CALIBRATION_OFFSET_V;
}

static void sleep_chained(int total_s) {
    if (total_s <= 0) total_s = 1;
    dht_power_off();

    // No battery to conserve: stay awake, then restart for a fresh cycle
    if (usb_only) {
        Serial.printf("[Power] USB only - staying awake, next cycle in %ds\n",
                      USB_INTERVAL_S);
        led_off();
        delay(USB_INTERVAL_S * 1000UL);
        ESP.restart();
    }

    uint32_t rtc[2];
    uint32_t chunk = ((uint32_t)total_s > SLEEP_MAX_S)
                   ? SLEEP_MAX_S : (uint32_t)total_s;
    uint32_t remaining = (uint32_t)total_s - chunk;

    rtc[0] = (remaining > 0) ? SLEEP_MAGIC : 0;
    rtc[1] = remaining;
    ESP.rtcUserMemoryWrite(0, rtc, sizeof(rtc));

    Serial.printf("[Sleep] Sleeping %us (%us remaining after)\n",
                  chunk, remaining);
    led_off();
    ESP.deepSleep((uint64_t)chunk * 1000000ULL);
}

static void enter_error_sleep(const Config& cfg, const char* phase) {
    Serial.printf("[%s] All attempts failed - error LED 60s\n", phase);
    led_error_blocking(ERROR_LED_DURATION_MS);
    Serial.println("[Sleep] Entering deep sleep");
    sleep_chained(cfg.sleep_normal_s);
}

static bool validate_and_parse_portal_values(Config& cfg) {
    Config candidate = cfg;
    int mqtt_port = 0;
    int sleep_normal_s = 0;
    int sleep_low_s = 0;
    int sleep_critical_s = 0;
    float battery_low_v = 0.0f;
    float battery_critical_v = 0.0f;

    if (!parse_int_value(portal_params[1]->getValue(), 1, 65535, mqtt_port) ||
        !parse_int_value(portal_params[5]->getValue(), 1, 86400, sleep_normal_s) ||
        !parse_int_value(portal_params[6]->getValue(), 1, 86400, sleep_low_s) ||
        !parse_int_value(portal_params[7]->getValue(), 1, 604800, sleep_critical_s) ||
        !parse_float_value(portal_params[8]->getValue(), 2.0f, 5.0f, battery_low_v) ||
        !parse_float_value(portal_params[9]->getValue(), 2.0f, 5.0f, battery_critical_v)) {
        Serial.println("[Portal] ERROR: Invalid numeric parameter");
        return false;
    }

    strlcpy(candidate.mqtt_server, portal_params[0]->getValue(),
            sizeof(candidate.mqtt_server));
    strlcpy(candidate.mqtt_username, portal_params[2]->getValue(),
            sizeof(candidate.mqtt_username));
    strlcpy(candidate.mqtt_password, portal_params[3]->getValue(),
            sizeof(candidate.mqtt_password));
    strlcpy(candidate.mqtt_topic_root, portal_params[4]->getValue(),
            sizeof(candidate.mqtt_topic_root));

    if (candidate.mqtt_topic_root[0] == '\0') {
        Serial.println("[Portal] ERROR: MQTT topic root cannot be empty");
        return false;
    }
    if (battery_critical_v >= battery_low_v) {
        Serial.println("[Portal] ERROR: Battery critical voltage must be below low voltage");
        return false;
    }

    candidate.mqtt_port = mqtt_port;
    candidate.sleep_normal_s = sleep_normal_s;
    candidate.sleep_low_battery_s = sleep_low_s;
    candidate.sleep_critical_battery_s = sleep_critical_s;
    candidate.battery_low_v = battery_low_v;
    candidate.battery_critical_v = battery_critical_v;
    candidate.wifi_reset = false;

    if (!config_save(candidate)) {
        Serial.println("[Portal] ERROR: Config could not be saved");
        return false;
    }

    cfg = candidate;
    return true;
}

static void open_portal_and_reboot(WiFiManager& wm, Config& cfg,
                                   const char* ap_name, int timeout_s,
                                   bool use_auto_connect) {
    char port_buf[8];
    char sleep_normal_buf[8];
    char sleep_low_buf[8];
    char sleep_critical_buf[8];
    char battery_low_buf[8];
    char battery_critical_buf[8];

    snprintf(port_buf, sizeof(port_buf), "%d", cfg.mqtt_port);
    snprintf(sleep_normal_buf, sizeof(sleep_normal_buf), "%d", cfg.sleep_normal_s);
    snprintf(sleep_low_buf, sizeof(sleep_low_buf), "%d", cfg.sleep_low_battery_s);
    snprintf(sleep_critical_buf, sizeof(sleep_critical_buf),
             "%d", cfg.sleep_critical_battery_s);
    snprintf(battery_low_buf, sizeof(battery_low_buf), "%.1f", cfg.battery_low_v);
    snprintf(battery_critical_buf, sizeof(battery_critical_buf),
             "%.1f", cfg.battery_critical_v);

    WiFiManagerParameter p_server("server", "MQTT Server",
                                  cfg.mqtt_server, 64);
    WiFiManagerParameter p_port("port", "MQTT Port", port_buf, 8);
    WiFiManagerParameter p_username("username", "MQTT Username",
                                    cfg.mqtt_username, 64);
    WiFiManagerParameter p_password("password", "MQTT Password",
                                    cfg.mqtt_password, 64,
                                    "type=\"password\"");
    WiFiManagerParameter p_topic("topic_root", "MQTT Topic Root",
                                 cfg.mqtt_topic_root, 64);
    WiFiManagerParameter p_sleep_normal("sleep_normal", "Sleep Normal (s)",
                                        sleep_normal_buf, 8);
    WiFiManagerParameter p_sleep_low("sleep_low", "Sleep Low Battery (s)",
                                     sleep_low_buf, 8);
    WiFiManagerParameter p_sleep_critical("sleep_critical",
                                          "Sleep Critical Battery (s)",
                                          sleep_critical_buf, 8);
    WiFiManagerParameter p_battery_low("battery_low", "Battery Low Voltage",
                                       battery_low_buf, 8);
    WiFiManagerParameter p_battery_critical("battery_critical",
                                            "Battery Critical Voltage",
                                            battery_critical_buf, 8);

    wm.addParameter(&p_server);
    wm.addParameter(&p_port);
    wm.addParameter(&p_username);
    wm.addParameter(&p_password);
    wm.addParameter(&p_topic);
    wm.addParameter(&p_sleep_normal);
    wm.addParameter(&p_sleep_low);
    wm.addParameter(&p_sleep_critical);
    wm.addParameter(&p_battery_low);
    wm.addParameter(&p_battery_critical);

    portal_cfg_ptr = &cfg;
    portal_params[0] = &p_server;
    portal_params[1] = &p_port;
    portal_params[2] = &p_username;
    portal_params[3] = &p_password;
    portal_params[4] = &p_topic;
    portal_params[5] = &p_sleep_normal;
    portal_params[6] = &p_sleep_low;
    portal_params[7] = &p_sleep_critical;
    portal_params[8] = &p_battery_low;
    portal_params[9] = &p_battery_critical;
    portal_save_fired = false;

    wm.setSaveConfigCallback([]() {
        Serial.println("[Portal] Save callback fired");
        portal_save_fired = validate_and_parse_portal_values(*portal_cfg_ptr);
    });

    Serial.printf("[Portal] AP: %s (timeout %ds)\n", ap_name, timeout_s);
    wifi_open_portal(wm, ap_name, timeout_s,
                     led_update_portal,
                     use_auto_connect);

    led_off();
    if (portal_save_fired) {
        Serial.println("[Portal] Saved - rebooting");
        delay(200);
        ESP.restart();
    } else {
        Serial.println("[Portal] Timed out - sleeping 300s");
        sleep_chained(300);
    }
}

void setup() {
    Serial.begin(115200);
    Serial.println("\n[Boot] EnvironmentalSensorV3 starting");
    led_init();

    {
        uint32_t rtc[2];
        ESP.rtcUserMemoryRead(0, rtc, sizeof(rtc));
        rst_info* reset_info = ESP.getResetInfoPtr();
        bool deep_sleep_wakeup =
            reset_info && reset_info->reason == REASON_DEEP_SLEEP_AWAKE;

        Serial.printf("[Boot] Reset reason: %d (%s)\n",
                      reset_info ? reset_info->reason : -1,
                      ESP.getResetReason().c_str());

        if (deep_sleep_wakeup &&
            rtc[0] == SLEEP_MAGIC &&
            rtc[1] > 0) {
            uint32_t remaining = rtc[1];
            uint32_t chunk = (remaining > SLEEP_MAX_S)
                           ? SLEEP_MAX_S : remaining;
            remaining -= chunk;
            rtc[0] = (remaining > 0) ? SLEEP_MAGIC : 0;
            rtc[1] = remaining;
            ESP.rtcUserMemoryWrite(0, rtc, sizeof(rtc));
            Serial.printf("[Sleep] Chained: sleeping %us more (%us remaining after)\n",
                          chunk, remaining);
            led_off();
            ESP.deepSleep((uint64_t)chunk * 1000000ULL);
            return;
        }

        rtc[0] = 0;
        rtc[1] = 0;
        ESP.rtcUserMemoryWrite(0, rtc, sizeof(rtc));
    }

    // Powered here so the warm-up overlaps the WiFi connection
    dht_power_on();

    usb_only = read_battery_v() < NO_BATTERY_MAX_V;
    if (usb_only) {
        Serial.println("[Power] No battery detected - deep sleep disabled");
    }

    char device_name[16];
    format_device_name(ESP.getChipId(), device_name, sizeof(device_name));
    Serial.print("[Boot] Device: ");
    Serial.println(device_name);

    char ap_name[24];
    snprintf(ap_name, sizeof(ap_name), "EnvSensor-%06x", ESP.getChipId());

    Config cfg;
    WiFiManager wm;
    if (!config_load(cfg)) {
        Serial.println("[Config] Load failed - opening portal");
        config_apply_defaults(cfg);
        open_portal_and_reboot(wm, cfg, ap_name, 300, false);
        return;
    }

    if (cfg.wifi_reset) {
        Serial.println("[Config] wifi.reset=true - clearing credentials");
        cfg.wifi_reset = false;
        if (!config_save(cfg)) {
            Serial.println("[Config] WARNING: Could not persist wifi.reset=false");
            enter_error_sleep(cfg, "Config");
            return;
        }
        WiFi.disconnect(true);
        delay(200);
        open_portal_and_reboot(wm, cfg, ap_name, 300, false);
        return;
    }

    if (!wifi_has_credentials()) {
        Serial.println("[WiFi] No saved credentials - opening portal");
        open_portal_and_reboot(wm, cfg, ap_name, 600, true);
        return;
    }

    Serial.println("[WiFi] Connecting with saved credentials...");
    WifiResult wifi_result = wifi_connect(WIFI_MAX_ATTEMPTS,
                                          WIFI_ATTEMPT_TIMEOUT_S,
                                          WIFI_RETRY_DELAY_S,
                                          led_update_wifi);
    if (wifi_result != WIFI_OK) {
        enter_error_sleep(cfg, "WiFi");
        return;
    }
    Serial.print("[WiFi] Connected, IP: ");
    Serial.println(WiFi.localIP().toString().c_str());

    Serial.println("[DHT] Reading sensor");
    float temp = 0.0f;
    float hum = 0.0f;
    while (millis() - dht_powered_at < DHT_WARMUP_MS) {
        led_update_sensor(millis());
        delay(10);
    }
    bool sensor_ok = dht_read_average(dht, NUM_READS, temp, hum,
                                      led_update_sensor);
    dht_power_off();

    float battery_v = read_battery_v();
    Serial.printf("[Batt] voltage=%.2fV\n", battery_v);

    char topic_status[128];
    char topic_temp[128];
    char topic_hum[128];
    char topic_volt[128];
    build_topic(cfg.mqtt_topic_root, device_name, "status",
                topic_status, sizeof(topic_status));
    build_telemetry_topic(cfg.mqtt_topic_root, device_name, "temperature",
                          topic_temp, sizeof(topic_temp));
    build_telemetry_topic(cfg.mqtt_topic_root, device_name, "humidity",
                          topic_hum, sizeof(topic_hum));
    build_telemetry_topic(cfg.mqtt_topic_root, device_name, "voltage",
                          topic_volt, sizeof(topic_volt));

    Serial.println("[MQTT] Connecting...");
    bool mqtt_ok = mqtt_connect(mqtt_client,
                                cfg.mqtt_server,
                                cfg.mqtt_port,
                                device_name,
                                cfg.mqtt_username,
                                cfg.mqtt_password,
                                topic_status,
                                MQTT_MAX_ATTEMPTS,
                                MQTT_ATTEMPT_TIMEOUT_S,
                                led_update_mqtt);
    if (!mqtt_ok) {
        enter_error_sleep(cfg, "MQTT");
        return;
    }

    const char* battery_status =
        usb_only ? nullptr
                 : battery_status_str(battery_v,
                                      cfg.battery_low_v,
                                      cfg.battery_critical_v);
    const char* status_str =
        battery_status ? battery_status : (sensor_ok ? "OK" : "NOK");

    bool publish_failed = false;
    if (!mqtt_publish_status(mqtt_client, topic_status, status_str)) {
        Serial.printf("[MQTT] FAILED status publish: %s\n", topic_status);
        publish_failed = true;
    } else {
        Serial.printf("[MQTT] Published status: %s -> %s\n",
                      topic_status, status_str);
    }

    led_update_mqtt(millis());
    if (sensor_ok) {
        char temp_buf[16];
        char hum_buf[16];
        format_float_1dp(temp, temp_buf, sizeof(temp_buf));
        format_float_1dp(hum, hum_buf, sizeof(hum_buf));

        if (!mqtt_publish_measurement(mqtt_client, topic_temp, temp_buf)) {
            Serial.printf("[MQTT] FAILED temperature publish: %s\n", topic_temp);
            publish_failed = true;
        } else {
            Serial.printf("[MQTT] Published temperature: %s -> %s\n",
                          topic_temp, temp_buf);
        }
        led_update_mqtt(millis());

        if (!mqtt_publish_measurement(mqtt_client, topic_hum, hum_buf)) {
            Serial.printf("[MQTT] FAILED humidity publish: %s\n", topic_hum);
            publish_failed = true;
        } else {
            Serial.printf("[MQTT] Published humidity: %s -> %s\n",
                          topic_hum, hum_buf);
        }
    }

    char voltage_buf[16];
    format_float_2dp(battery_v, voltage_buf, sizeof(voltage_buf));
    led_update_mqtt(millis());
    if (!mqtt_publish_measurement(mqtt_client, topic_volt, voltage_buf)) {
        Serial.printf("[MQTT] FAILED voltage publish: %s\n", topic_volt);
        publish_failed = true;
    } else {
        Serial.printf("[MQTT] Published voltage: %s -> %s\n",
                      topic_volt, voltage_buf);
    }

    mqtt_flush_and_disconnect(mqtt_client);
    Serial.println("[MQTT] Disconnected");

    if (publish_failed) {
        enter_error_sleep(cfg, "MQTT");
        return;
    }

    int sleep_s = battery_sleep_s(battery_v,
                                  cfg.battery_low_v,
                                  cfg.battery_critical_v,
                                  cfg.sleep_normal_s,
                                  cfg.sleep_low_battery_s,
                                  cfg.sleep_critical_battery_s);
    if (!usb_only) {
        Serial.printf("[Sleep] battery=%.2fV -> sleep %ds\n", battery_v, sleep_s);
    }
    sleep_chained(sleep_s);
}

void loop() {
}
