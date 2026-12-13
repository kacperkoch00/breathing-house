#include <stdbool.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/usb_serial_jtag.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_strip.h"
#include "mqtt_pub.h"
#include "nvs_flash.h"
#include "pairing.h"

static const char *TAG = "air-sensor";

/* ---- Pins --------------------------------------------------------------- */

#define LED_GPIO     10
#define DHT_GPIO     4
#define BUTTON_GPIO  5
#define I2C_SDA_GPIO 6
#define I2C_SCL_GPIO 7

/* ---- ENS160 registers & constants --------------------------------------- */

#define ENS160_I2C_ADDR          0x53
#define ENS160_I2C_SPEED_HZ      100000
#define ENS160_EXPECTED_PART_ID  0x0160

#define ENS160_REG_PART_ID       0x00
#define ENS160_REG_OPMODE        0x10
#define ENS160_REG_TEMP_IN       0x13
#define ENS160_REG_RH_IN         0x15
#define ENS160_REG_STATUS        0x20
#define ENS160_REG_AQI           0x21
#define ENS160_REG_TVOC          0x22
#define ENS160_REG_ECO2          0x24

#define ENS160_OPMODE_DEEP_SLEEP 0x00
#define ENS160_OPMODE_STANDARD   0x02

#define ENS160_STATUS_NEWDAT     (1u << 1)

enum {
    ENS160_VALIDITY_NORMAL          = 0,
    ENS160_VALIDITY_WARMUP          = 1,
    ENS160_VALIDITY_INITIAL_STARTUP = 2,
    ENS160_VALIDITY_INVALID         = 3,
};

/* ---- Sampling, pairing & power timings ---------------------------------- */

#define USB_BOOT_GRACE_MS      5000
#define USB_SAMPLE_MS          2000
#define BATTERY_TEMP_MS        (5 * 60 * 1000)
#define BATTERY_AIR_MS         (60 * 60 * 1000)
#define WARMUP_POLL_MS         (10 * 1000)
#define WARMUP_TIMEOUT_MS      (5 * 60 * 1000)
#define PAIRING_DURATION_MS    (60 * 1000)
#define PAIRING_BLINK_HALF_MS  500
#define PAIRING_LED_BLUE       32

/* ---- Handles & state ---------------------------------------------------- */

static led_strip_handle_t led_strip;
static i2c_master_dev_handle_t ens160;
static esp_pm_lock_handle_t dht_cpu_lock;
static esp_pm_lock_handle_t boot_no_sleep_lock;
static esp_pm_lock_handle_t pairing_no_sleep_lock;
static portMUX_TYPE dht_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t pairing_task_handle;
static volatile bool config_reload_needed = true;

/* ---- NVS (needed by Wi-Fi/BLE RF calibration and gateway config) -------- */

static void nvs_setup(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

/* ---- Onboard RGB LED ---------------------------------------------------- */

static void led_setup(void)
{
    led_strip_config_t strip_config = {
        .strip_gpio_num = LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_RGB,
    };
    led_strip_rmt_config_t rmt_config = {
        .resolution_hz = 10 * 1000 * 1000,
        .flags.with_dma = false,
    };
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip));
    ESP_ERROR_CHECK(led_strip_clear(led_strip));
}

static void led_set_blue(bool on)
{
    if (on) {
        led_strip_set_pixel(led_strip, 0, 0, 0, PAIRING_LED_BLUE);
        led_strip_refresh(led_strip);
    } else {
        led_strip_clear(led_strip);
    }
}

/* ---- Power management --------------------------------------------------- */

static void pm_setup(void)
{
    esp_pm_config_t pm_config = {
        .max_freq_mhz = 80,
        .min_freq_mhz = 40,
        .light_sleep_enable = true,
    };
    ESP_ERROR_CHECK(esp_pm_configure(&pm_config));
    ESP_ERROR_CHECK(esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "dht11", &dht_cpu_lock));
    ESP_ERROR_CHECK(esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "usb-boot", &boot_no_sleep_lock));
    ESP_ERROR_CHECK(esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "ble-pair", &pairing_no_sleep_lock));

    // Light sleep powers down the USB-Serial/JTAG PHY. Hold this lock for the
    // first USB_BOOT_GRACE_MS so the host has time to enumerate; after that,
    // CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION keeps sleep disabled while USB is active.
    ESP_ERROR_CHECK(esp_pm_lock_acquire(boot_no_sleep_lock));
}

/* ---- Pairing button on GPIO5 (active low) ------------------------------- */

static void IRAM_ATTR button_isr(void *arg)
{
    BaseType_t wake = pdFALSE;
    vTaskNotifyGiveFromISR(pairing_task_handle, &wake);
    if (wake == pdTRUE) {
        portYIELD_FROM_ISR(wake);
    }
}

// Sleeps for `ms` in small steps so pairing can stop promptly once admitted.
static bool wait_or_admitted(int ms)
{
    for (int waited = 0; waited < ms; waited += 100) {
        if (ble_pairing_is_admitted()) {
            return true;
        }
        int step = (ms - waited < 100) ? (ms - waited) : 100;
        vTaskDelay(pdMS_TO_TICKS(step));
    }
    return ble_pairing_is_admitted();
}

static void pairing_task(void *arg)
{
    for (;;) {
        // Wait for a button press.
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        esp_pm_lock_acquire(pairing_no_sleep_lock);
        // Stop Wi-Fi/MQTT before bringing up BLE so the 2.4 GHz radio is free.
        mqtt_pub_stop();

        if (ble_pairing_start() == ESP_OK) {
            TickType_t start = xTaskGetTickCount();
            bool led_on = false;

            // Blink blue at 1 Hz (500 ms on, 500 ms off) for up to 1 minute.
            // Any button presses during this window are ignored.
            while (xTaskGetTickCount() - start < pdMS_TO_TICKS(PAIRING_DURATION_MS)) {
                led_on = !led_on;
                led_set_blue(led_on);
                if (wait_or_admitted(PAIRING_BLINK_HALF_MS)) {
                    led_set_blue(false);
                    // Wait for the gateway to receive the GATT write response and disconnect cleanly.
                    for (int waited = 0; waited < 3000 && ble_pairing_is_connected(); waited += 50) {
                        vTaskDelay(pdMS_TO_TICKS(50));
                    }
                    break;
                }
            }

            led_set_blue(false);
            ble_pairing_stop();
            config_reload_needed = true;
        }
        esp_pm_lock_release(pairing_no_sleep_lock);

        // Discard any button presses/bounce that arrived during the pairing window.
        vTaskDelay(pdMS_TO_TICKS(50));
        ulTaskNotifyTake(pdTRUE, 0);
    }
}

static void button_setup(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));
    // A low level on this pin also wakes the chip from light sleep.
    ESP_ERROR_CHECK(gpio_wakeup_enable(BUTTON_GPIO, GPIO_INTR_LOW_LEVEL));
    ESP_ERROR_CHECK(esp_sleep_enable_gpio_wakeup());

    if (xTaskCreate(pairing_task, "pairing", 4096, NULL, 2, &pairing_task_handle) != pdPASS) {
        ESP_LOGE(TAG, "pairing task failed");
        return;
    }
    ESP_ERROR_CHECK(gpio_install_isr_service(0));
    ESP_ERROR_CHECK(gpio_isr_handler_add(BUTTON_GPIO, button_isr, NULL));
}

/* ---- DHT11 (1-wire bit-bang) -------------------------------------------- */

static void dht11_setup(void)
{
    gpio_reset_pin(DHT_GPIO);
    gpio_set_direction(DHT_GPIO, GPIO_MODE_INPUT);
    gpio_set_pull_mode(DHT_GPIO, GPIO_PULLUP_ONLY);
}

// Waits while the pin stays at `level`, returning elapsed microseconds or -1 on timeout.
static int dht11_wait_level(int level, int timeout_us)
{
    int elapsed = 0;
    while (gpio_get_level(DHT_GPIO) == level) {
        if (elapsed++ > timeout_us) {
            return -1;
        }
        esp_rom_delay_us(1);
    }
    return elapsed;
}

static esp_err_t dht11_read_raw(int *temp_c, int *rh)
{
    uint8_t bytes[5] = {0};

    // Start signal: pull line low for >= 18 ms, drive a crisp rising edge,
    // then release to input + pull-up before the DHT11 responds (>= 20 us).
    gpio_set_level(DHT_GPIO, 0);
    gpio_set_direction(DHT_GPIO, GPIO_MODE_OUTPUT);
    esp_rom_delay_us(20 * 1000);
    gpio_set_level(DHT_GPIO, 1);
    esp_rom_delay_us(15);
    gpio_set_direction(DHT_GPIO, GPIO_MODE_INPUT);
    gpio_set_pull_mode(DHT_GPIO, GPIO_PULLUP_ONLY);

    portENTER_CRITICAL(&dht_mux);

    // Wait for end of host release high, then sensor ack (80 us low, 80 us high).
    if (dht11_wait_level(1, 80) < 0 ||
        dht11_wait_level(0, 90) < 0 ||
        dht11_wait_level(1, 90) < 0) {
        portEXIT_CRITICAL(&dht_mux);
        return ESP_ERR_TIMEOUT;
    }

    // Read 40 bits: each starts with ~50 us low, followed by ~26 us (0) or ~70 us (1) high.
    for (int bit = 0; bit < 40; bit++) {
        if (dht11_wait_level(0, 60) < 0) {
            portEXIT_CRITICAL(&dht_mux);
            return ESP_ERR_TIMEOUT;
        }
        int high_us = dht11_wait_level(1, 80);
        if (high_us < 0) {
            portEXIT_CRITICAL(&dht_mux);
            return ESP_ERR_TIMEOUT;
        }
        bytes[bit / 8] <<= 1;
        if (high_us > 40) {
            bytes[bit / 8] |= 1;
        }
    }

    portEXIT_CRITICAL(&dht_mux);

    uint8_t checksum = (uint8_t)(bytes[0] + bytes[1] + bytes[2] + bytes[3]);
    if (checksum != bytes[4]) {
        return ESP_ERR_INVALID_CRC;
    }

    *rh = bytes[0];
    *temp_c = bytes[2];
    return ESP_OK;
}

static esp_err_t dht11_read(int *temp_c, int *rh)
{
    // Keep CPU clock fixed during busy-wait pulse timing.
    esp_pm_lock_acquire(dht_cpu_lock);
    esp_err_t err = dht11_read_raw(temp_c, rh);
    esp_pm_lock_release(dht_cpu_lock);
    return err;
}

/* ---- ENS160 (I2C air quality sensor) ------------------------------------ */

static esp_err_t ens160_write(uint8_t reg, const uint8_t *data, size_t len)
{
    if (ens160 == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t buf[8];
    if (len + 1 > sizeof(buf)) {
        return ESP_ERR_INVALID_SIZE;
    }
    buf[0] = reg;
    for (size_t i = 0; i < len; i++) {
        buf[i + 1] = data[i];
    }
    return i2c_master_transmit(ens160, buf, len + 1, 100);
}

static esp_err_t ens160_read(uint8_t reg, uint8_t *data, size_t len)
{
    if (ens160 == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(ens160, &reg, 1, data, len, 100);
}

static void ens160_setup(void)
{
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = I2C_SDA_GPIO,
        .scl_io_num = I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus = NULL;
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &bus));

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = ENS160_I2C_ADDR,
        .scl_speed_hz = ENS160_I2C_SPEED_HZ,
    };
    i2c_master_dev_handle_t dev = NULL;
    ESP_ERROR_CHECK(i2c_master_bus_add_device(bus, &dev_cfg, &dev));
    ens160 = dev;

    uint8_t raw_id[2] = {0};
    esp_err_t err = ens160_read(ENS160_REG_PART_ID, raw_id, sizeof(raw_id));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ens160 not responding: %s", esp_err_to_name(err));
        ens160 = NULL;
        return;
    }

    uint16_t part_id = (uint16_t)(raw_id[0] | (raw_id[1] << 8));
    if (part_id != ENS160_EXPECTED_PART_ID) {
        ESP_LOGW(TAG, "unexpected ens160 part id: 0x%04x", part_id);
    } else {
        ESP_LOGI(TAG, "ens160 ready (part id 0x%04x)", part_id);
    }
}

static esp_err_t ens160_set_mode(uint8_t mode)
{
    static int current_mode = -1;
    if (mode == current_mode) {
        return ESP_OK;
    }
    esp_err_t err = ens160_write(ENS160_REG_OPMODE, &mode, 1);
    if (err == ESP_OK) {
        current_mode = mode;
    }
    return err;
}

static void ens160_set_env(int temp_c, int rh)
{
    // Datasheet formats: TEMP_IN = (T_C + 273.15) * 64, RH_IN = RH% * 512.
    uint16_t temp_raw = (uint16_t)((temp_c + 273.15f) * 64.0f);
    uint16_t rh_raw = (uint16_t)(rh * 512);
    uint8_t temp_bytes[2] = { (uint8_t)(temp_raw & 0xFF), (uint8_t)(temp_raw >> 8) };
    uint8_t rh_bytes[2] = { (uint8_t)(rh_raw & 0xFF), (uint8_t)(rh_raw >> 8) };

    ens160_write(ENS160_REG_TEMP_IN, temp_bytes, sizeof(temp_bytes));
    ens160_write(ENS160_REG_RH_IN, rh_bytes, sizeof(rh_bytes));
}

// Waits for the ENS160 heater to finish warming up (up to WARMUP_TIMEOUT_MS).
static void ens160_wait_warmup(void)
{
    if (ens160 == NULL) {
        return;
    }
    for (int waited = 0; waited < WARMUP_TIMEOUT_MS; waited += WARMUP_POLL_MS) {
        vTaskDelay(pdMS_TO_TICKS(WARMUP_POLL_MS));
        if (usb_serial_jtag_is_connected() || ble_pairing_is_active()) {
            return;
        }
        uint8_t status = 0;
        if (ens160_read(ENS160_REG_STATUS, &status, 1) == ESP_OK) {
            int validity = (status >> 2) & 0x03;
            bool has_data = (status & ENS160_STATUS_NEWDAT) != 0;
            if (has_data && validity == ENS160_VALIDITY_NORMAL) {
                return;
            }
        }
    }
}

/* ---- Sampling helpers --------------------------------------------------- */

static bool sample_dht11_and_compensate(int *temp_c_out, int *rh_out)
{
    int temp_c = 0;
    int rh = 0;
    esp_err_t err = dht11_read(&temp_c, &rh);
    if (err == ESP_OK) {
        ens160_set_env(temp_c, rh);
        ESP_LOGI(TAG, "dht11 T=%dC RH=%d%%", temp_c, rh);
        *temp_c_out = temp_c;
        *rh_out = rh;
        return true;
    }
    ESP_LOGW(TAG, "dht11 read failed: %s", esp_err_to_name(err));
    return false;
}

static bool sample_ens160(uint16_t *eco2_out)
{
    uint8_t status = 0;
    uint8_t aqi = 0;
    uint8_t tvoc_bytes[2];
    uint8_t eco2_bytes[2];

    bool ok = ens160_read(ENS160_REG_STATUS, &status, 1) == ESP_OK &&
              ens160_read(ENS160_REG_AQI, &aqi, 1) == ESP_OK &&
              ens160_read(ENS160_REG_TVOC, tvoc_bytes, sizeof(tvoc_bytes)) == ESP_OK &&
              ens160_read(ENS160_REG_ECO2, eco2_bytes, sizeof(eco2_bytes)) == ESP_OK;

    if (!ok) {
        ESP_LOGW(TAG, "ens160 read failed");
        return false;
    }

    uint16_t tvoc = (uint16_t)(tvoc_bytes[0] | (tvoc_bytes[1] << 8));
    uint16_t eco2 = (uint16_t)(eco2_bytes[0] | (eco2_bytes[1] << 8));
    int validity = (status >> 2) & 0x03;

    ESP_LOGI(TAG, "ens160 AQI=%u TVOC=%u ppb eCO2=%u ppm status=0x%02x validity=%d",
             aqi, tvoc, eco2, status, validity);
    *eco2_out = eco2;
    return true;
}

/* ---- Main loop ---------------------------------------------------------- */

void app_main(void)
{
    nvs_setup();
    pm_setup();
    led_setup();
    mqtt_pub_init();
    button_setup();
    dht11_setup();
    ens160_setup();

    gateway_config_t gw_cfg = {0};
    TickType_t boot_tick = xTaskGetTickCount();
    bool boot_lock_held = true;
    bool air_attempted = false;
    TickType_t last_air_tick = 0;

    for (;;) {
        // Release the temporary boot lock once the USB enumeration window expires.
        if (boot_lock_held &&
            xTaskGetTickCount() - boot_tick >= pdMS_TO_TICKS(USB_BOOT_GRACE_MS)) {
            esp_pm_lock_release(boot_no_sleep_lock);
            boot_lock_held = false;
        }

        // Pause sensor sampling during BLE pairing so DHT11's 4.5 ms critical
        // section does not block the single-core BLE Link Layer interrupt.
        if (ble_pairing_is_active()) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        if (config_reload_needed) {
            config_reload_needed = false;
            pairing_load_config(&gw_cfg);
            if (gw_cfg.paired && gw_cfg.ssid[0] && gw_cfg.broker[0]) {
                ESP_LOGI(TAG, "gateway config loaded (id=%s ssid='%s' broker='%s')",
                         pairing_get_sensor_id(), gw_cfg.ssid, gw_cfg.broker);
            } else {
                ESP_LOGI(TAG, "not provisioned yet (id=%s) — press GPIO5 to pair",
                         pairing_get_sensor_id());
            }
        }

        // USB mode: keep ENS160 always on, sample and publish every 2 s.
        if (usb_serial_jtag_is_connected()) {
            if (ens160_set_mode(ENS160_OPMODE_STANDARD) != ESP_OK) {
                ESP_LOGW(TAG, "ens160 wake failed");
            }
            int temp_c = 0;
            int rh = 0;
            uint16_t eco2 = 0;
            bool dht_ok = sample_dht11_and_compensate(&temp_c, &rh);
            bool ens_ok = sample_ens160(&eco2);
            if (dht_ok && ens_ok && gw_cfg.paired && gw_cfg.ssid[0] && gw_cfg.broker[0]) {
                mqtt_pub_publish(&gw_cfg, pairing_get_sensor_id(), temp_c, rh, eco2, true, true);
            }
            vTaskDelay(pdMS_TO_TICKS(USB_SAMPLE_MS));
            continue;
        }

        // Still inside the boot grace window: wait briefly for USB to enumerate.
        if (boot_lock_held) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        // Battery mode: DHT11 every 5 min. ENS160 (the heater) only once an hour.
        TickType_t cycle_start = xTaskGetTickCount();
        bool measure_air = !air_attempted ||
                           (cycle_start - last_air_tick) >= pdMS_TO_TICKS(BATTERY_AIR_MS);

        int temp_c = 0;
        int rh = 0;
        uint16_t eco2 = 0;
        bool ens_ok = false;
        bool dht_ok;
        if (measure_air) {
            if (ens160_set_mode(ENS160_OPMODE_STANDARD) != ESP_OK) {
                ESP_LOGW(TAG, "ens160 wake failed");
            }
            dht_ok = sample_dht11_and_compensate(&temp_c, &rh);
            ens160_wait_warmup();
            ens_ok = sample_ens160(&eco2);
            if (ens160_set_mode(ENS160_OPMODE_DEEP_SLEEP) != ESP_OK) {
                ESP_LOGW(TAG, "ens160 sleep failed");
            }
            air_attempted = true;
            last_air_tick = cycle_start;
        } else {
            esp_err_t err = dht11_read(&temp_c, &rh);
            dht_ok = err == ESP_OK;
            if (dht_ok) {
                ESP_LOGI(TAG, "dht11 T=%dC RH=%d%%", temp_c, rh);
            } else {
                ESP_LOGW(TAG, "dht11 read failed: %s", esp_err_to_name(err));
            }
        }

        if (dht_ok && !ble_pairing_is_active() &&
            gw_cfg.paired && gw_cfg.ssid[0] && gw_cfg.broker[0]) {
            mqtt_pub_publish(&gw_cfg, pairing_get_sensor_id(), temp_c, rh, eco2, ens_ok, false);
        }

        TickType_t elapsed = xTaskGetTickCount() - cycle_start;
        TickType_t period = pdMS_TO_TICKS(BATTERY_TEMP_MS);
        if (elapsed < period) {
            vTaskDelay(period - elapsed);
        }
    }
}
