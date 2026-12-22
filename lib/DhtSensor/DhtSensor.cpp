#include "DhtSensor.h"
#include <Arduino.h>
#include <math.h>

bool dht_read_average(DHT& dht, int num_reads, float& temp_out, float& hum_out,
                      void (*led_tick)(uint32_t)) {
    float temp_sum = 0.0f;
    float hum_sum = 0.0f;
    int valid_count = 0;

    for (int i = 0; i < num_reads; i++) {
        float t = dht.readTemperature();
        float h = dht.readHumidity();
        if (!isnan(t) && !isnan(h)) {
            temp_sum += t;
            hum_sum += h;
            valid_count++;
            Serial.printf("[DHT] Read %d/%d: %.1fC %.1f%%\n", i + 1, num_reads, t, h);
        } else {
            Serial.printf("[DHT] Read %d/%d: failed (NaN)\n", i + 1, num_reads);
        }
        if (i < num_reads - 1) {
            // The DHT library returns the cached result within 2s of a read
            unsigned long gap_end = millis() + 2000UL;
            while (millis() < gap_end) {
                if (led_tick) led_tick(millis());
                delay(10);
                yield();
            }
        }
    }

    if (valid_count == 0) return false;

    temp_out = temp_sum / valid_count;
    hum_out = hum_sum / valid_count;
    Serial.printf("[DHT] Average: %.1fC %.1f%%\n", temp_out, hum_out);
    return true;
}
