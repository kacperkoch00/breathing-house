#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "pairing.h"

// Initializes TCP/IP stack, Wi-Fi STA driver, and synchronization primitives.
void mqtt_pub_init(void);

// Connects (if needed) to the gateway's private Wi-Fi AP and Mosquitto broker,
// then publishes one reading to `home/sensors/air` (QoS 1).
// `include_co2` is false for a temperature/humidity-only sample; co2 is omitted
// from the JSON rather than sent as 0.
// When `keep_connected` is false (battery mode), tears down MQTT + Wi-Fi after
// receiving PUBACK so the chip can return to light sleep.
esp_err_t mqtt_pub_publish(const gateway_config_t *cfg, const char *sensor_id,
                           int temp_c, int rh, uint16_t eco2, bool include_co2,
                           bool keep_connected);

// Immediately aborts any in-flight connect/publish, disconnects MQTT, and stops
// Wi-Fi so BLE pairing has exclusive use of the 2.4 GHz radio.
void mqtt_pub_stop(void);
