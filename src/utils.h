#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <math.h>

#ifndef NATIVE_TEST
#include <Arduino.h>
#endif

inline void format_device_name(uint32_t chip_id, char* buf, size_t len) {
    snprintf(buf, len, "esp-%06x", chip_id);
}

inline void build_topic(const char* root, const char* device,
                        const char* sub, char* buf, size_t len) {
    snprintf(buf, len, "%s/%s/%s", root, device, sub);
}

inline void format_float_1dp(float val, char* buf, size_t len) {
    snprintf(buf, len, "%.1f", val);
}

inline void format_float_2dp(float val, char* buf, size_t len) {
    snprintf(buf, len, "%.2f", val);
}

inline void build_telemetry_topic(const char* root, const char* device,
                                  const char* sub, char* buf, size_t len) {
    snprintf(buf, len, "%s/%s/telemetry/%s", root, device, sub);
}

// returns "BAT_CRIT", "BAT_LOW", or nullptr (no battery issue)
inline const char* battery_status_str(float battery_v, float low_v, float critical_v) {
    if (battery_v <= critical_v) return "BAT_CRIT";
    if (battery_v <= low_v)      return "BAT_LOW";
    return nullptr;
}

inline bool parse_int_value(const char* text, int min_value, int max_value, int& out) {
    if (!text || text[0] == '\0') return false;
    char* end = nullptr;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') return false;
    if (value < min_value || value > max_value) return false;
    out = (int)value;
    return true;
}

inline bool parse_float_value(const char* text, float min_value, float max_value, float& out) {
    if (!text || text[0] == '\0') return false;
    char* end = nullptr;
    errno = 0;
    float value = strtof(text, &end);
    if (errno != 0 || end == text || *end != '\0') return false;
    if (!isfinite(value) || value < min_value || value > max_value) return false;
    out = value;
    return true;
}

inline int battery_sleep_s(float battery_v, float low_v, float critical_v,
                           int normal_s, int low_s, int critical_s) {
    if (battery_v <= critical_v) return critical_s;
    if (battery_v <= low_v) return low_s;
    return normal_s;
}
