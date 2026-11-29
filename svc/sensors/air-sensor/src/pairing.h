#pragma once

#include <stdbool.h>
#include "esp_err.h"

typedef struct {
    bool paired;
    char ssid[33];
    char pass[65];
    char broker[64]; // host[:port], e.g. "10.42.0.1:1883"
} gateway_config_t;

// Returns the stable sensor ID derived from the factory Wi-Fi MAC (e.g. "air-0f2c").
const char *pairing_get_sensor_id(void);

// Loads / saves the admitted state and gateway AP/MQTT config in NVS.
void pairing_load_config(gateway_config_t *out);
esp_err_t pairing_save_config(const gateway_config_t *cfg);

// Starts BLE advertising + GATT server matching svc/gateway/app/pairing_ble.py.
// Safe to call again after ble_pairing_stop().
esp_err_t ble_pairing_start(void);

// Stops BLE advertising, disconnects any peer, and powers down the BT stack.
void ble_pairing_stop(void);

// True while BLE pairing mode is running.
bool ble_pairing_is_active(void);

// True while a BLE central (gateway) is connected.
bool ble_pairing_is_connected(void);

// True once the gateway has written "1" to the admit characteristic.
bool ble_pairing_is_admitted(void);
