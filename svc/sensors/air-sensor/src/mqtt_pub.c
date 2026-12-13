#include "mqtt_pub.h"

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_pm.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "mqtt_client.h"

static const char *TAG = "air-mqtt";

#define MQTT_TOPIC            "home/sensors/air"
#define WIFI_MAX_RETRIES      3
#define WIFI_CONNECT_TIMEOUT  pdMS_TO_TICKS(12000)
#define MQTT_CONNECT_TIMEOUT  pdMS_TO_TICKS(8000)
#define MQTT_PUBACK_TIMEOUT   pdMS_TO_TICKS(3000)

#define BIT_WIFI_CONNECTED    BIT0
#define BIT_WIFI_FAILED       BIT1
#define BIT_MQTT_CONNECTED    BIT2
#define BIT_MQTT_PUBLISHED    BIT3
#define BIT_STOP_REQUESTED    BIT4

static SemaphoreHandle_t pub_mutex;
static EventGroupHandle_t net_events;
static esp_pm_lock_handle_t wifi_no_sleep_lock;
static esp_mqtt_client_handle_t mqtt_client;

static gateway_config_t active_cfg;
static bool wifi_started;
static volatile bool wifi_allow_reconnect;
static volatile bool stop_requested;
static int wifi_retries;
static volatile int pending_msg_id = -1;

/* ---- Event handlers ----------------------------------------------------- */

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)data;
        xEventGroupClearBits(net_events, BIT_WIFI_CONNECTED);
        if (wifi_allow_reconnect && !stop_requested && wifi_retries < WIFI_MAX_RETRIES) {
            wifi_retries++;
            ESP_LOGW(TAG, "wifi disconnected (reason=%u), retry %d/%d",
                     disc ? disc->reason : 0, wifi_retries, WIFI_MAX_RETRIES);
            esp_wifi_connect();
        } else {
            if (wifi_allow_reconnect) {
                ESP_LOGW(TAG, "wifi connect failed (reason=%u)", disc ? disc->reason : 0);
            }
            xEventGroupSetBits(net_events, BIT_WIFI_FAILED);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        wifi_retries = 0;
        ESP_LOGI(TAG, "wifi got ip " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupClearBits(net_events, BIT_WIFI_FAILED);
        xEventGroupSetBits(net_events, BIT_WIFI_CONNECTED);
    }
}

static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "mqtt connected");
        xEventGroupSetBits(net_events, BIT_MQTT_CONNECTED);
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "mqtt disconnected");
        xEventGroupClearBits(net_events, BIT_MQTT_CONNECTED);
        break;
    case MQTT_EVENT_PUBLISHED:
        if (event->msg_id == pending_msg_id) {
            xEventGroupSetBits(net_events, BIT_MQTT_PUBLISHED);
        }
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGW(TAG, "mqtt error (type=%d)",
                 event->error_handle ? event->error_handle->error_type : -1);
        break;
    default:
        break;
    }
}

/* ---- Internal teardown / connect helpers (caller holds pub_mutex) ------- */

static void teardown_locked(void)
{
    if (mqtt_client != NULL) {
        esp_mqtt_client_stop(mqtt_client);
        esp_mqtt_client_destroy(mqtt_client);
        mqtt_client = NULL;
    }
    xEventGroupClearBits(net_events, BIT_MQTT_CONNECTED | BIT_MQTT_PUBLISHED);

    if (wifi_started) {
        wifi_allow_reconnect = false;
        esp_wifi_disconnect();
        esp_wifi_stop();
        wifi_started = false;
    }
    xEventGroupClearBits(net_events, BIT_WIFI_CONNECTED | BIT_WIFI_FAILED);
    memset(&active_cfg, 0, sizeof(active_cfg));
}

static bool config_matches_active(const gateway_config_t *cfg)
{
    return strcmp(active_cfg.ssid, cfg->ssid) == 0 &&
           strcmp(active_cfg.pass, cfg->pass) == 0 &&
           strcmp(active_cfg.broker, cfg->broker) == 0;
}

static esp_err_t ensure_wifi_locked(const gateway_config_t *cfg)
{
    if (wifi_started && (xEventGroupGetBits(net_events) & BIT_WIFI_CONNECTED)) {
        return ESP_OK;
    }

    if (wifi_started) {
        wifi_allow_reconnect = false;
        esp_wifi_stop();
        wifi_started = false;
    }

    wifi_config_t wifi_cfg = {0};
    strlcpy((char *)wifi_cfg.sta.ssid, cfg->ssid, sizeof(wifi_cfg.sta.ssid));
    strlcpy((char *)wifi_cfg.sta.password, cfg->pass, sizeof(wifi_cfg.sta.password));
    wifi_cfg.sta.threshold.authmode =
        (cfg->pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));

    wifi_retries = 0;
    wifi_allow_reconnect = true;
    xEventGroupClearBits(net_events, BIT_WIFI_CONNECTED | BIT_WIFI_FAILED);

    esp_err_t err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start failed: %s", esp_err_to_name(err));
        wifi_allow_reconnect = false;
        return err;
    }
    wifi_started = true;

    EventBits_t bits = xEventGroupWaitBits(
        net_events,
        BIT_WIFI_CONNECTED | BIT_WIFI_FAILED | BIT_STOP_REQUESTED,
        pdFALSE, pdFALSE, WIFI_CONNECT_TIMEOUT);

    if (bits & BIT_WIFI_CONNECTED) {
        return ESP_OK;
    }

    ESP_LOGW(TAG, "wifi did not connect to '%s'", cfg->ssid);
    teardown_locked();
    return ESP_FAIL;
}

static esp_err_t ensure_mqtt_locked(const gateway_config_t *cfg)
{
    if (mqtt_client != NULL && (xEventGroupGetBits(net_events) & BIT_MQTT_CONNECTED)) {
        return ESP_OK;
    }

    if (mqtt_client == NULL) {
        char uri[80];
        snprintf(uri, sizeof(uri), "mqtt://%s", cfg->broker);

        esp_mqtt_client_config_t mqtt_cfg = {
            .broker.address.uri = uri,
            .session.keepalive = 30,
        };
        mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
        if (mqtt_client == NULL) {
            ESP_LOGE(TAG, "esp_mqtt_client_init failed");
            return ESP_FAIL;
        }
        ESP_ERROR_CHECK(esp_mqtt_client_register_event(
            mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL));
        xEventGroupClearBits(net_events, BIT_MQTT_CONNECTED);
        esp_err_t err = esp_mqtt_client_start(mqtt_client);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_mqtt_client_start failed: %s", esp_err_to_name(err));
            esp_mqtt_client_destroy(mqtt_client);
            mqtt_client = NULL;
            return err;
        }
    }

    EventBits_t bits = xEventGroupWaitBits(
        net_events,
        BIT_MQTT_CONNECTED | BIT_STOP_REQUESTED,
        pdFALSE, pdFALSE, MQTT_CONNECT_TIMEOUT);

    if (bits & BIT_MQTT_CONNECTED) {
        return ESP_OK;
    }

    ESP_LOGW(TAG, "mqtt connect timeout (%s)", cfg->broker);
    return ESP_FAIL;
}

/* ---- Public API --------------------------------------------------------- */

void mqtt_pub_init(void)
{
    pub_mutex = xSemaphoreCreateMutex();
    net_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "wifi-mqtt", &wifi_no_sleep_lock));

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));
}

esp_err_t mqtt_pub_publish(const gateway_config_t *cfg, const char *sensor_id,
                           int temp_c, int rh, uint16_t eco2, bool include_co2,
                           bool keep_connected)
{
    if (!cfg->paired || cfg->ssid[0] == '\0' || cfg->broker[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(pub_mutex, portMAX_DELAY);
    if (stop_requested) {
        xSemaphoreGive(pub_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    esp_pm_lock_acquire(wifi_no_sleep_lock);

    if (wifi_started && !config_matches_active(cfg)) {
        teardown_locked();
    }

    esp_err_t err = ensure_wifi_locked(cfg);
    if (err == ESP_OK) {
        active_cfg = *cfg;
        err = ensure_mqtt_locked(cfg);
    }

    if (err == ESP_OK) {
        char payload[128];
        if (include_co2) {
            snprintf(payload, sizeof(payload),
                     "{\"sensorId\":\"%s\",\"temperature\":%d,\"humidity\":%d,\"co2\":%u}",
                     sensor_id, temp_c, rh, (unsigned)eco2);
        } else {
            snprintf(payload, sizeof(payload),
                     "{\"sensorId\":\"%s\",\"temperature\":%d,\"humidity\":%d}",
                     sensor_id, temp_c, rh);
        }

        xEventGroupClearBits(net_events, BIT_MQTT_PUBLISHED);
        int msg_id = esp_mqtt_client_publish(mqtt_client, MQTT_TOPIC, payload, 0, 1, 0);
        if (msg_id < 0) {
            ESP_LOGW(TAG, "mqtt publish failed");
            err = ESP_FAIL;
        } else {
            pending_msg_id = msg_id;
            EventBits_t bits = xEventGroupWaitBits(
                net_events,
                BIT_MQTT_PUBLISHED | BIT_STOP_REQUESTED,
                pdTRUE, pdFALSE, MQTT_PUBACK_TIMEOUT);
            if (bits & BIT_MQTT_PUBLISHED) {
                ESP_LOGI(TAG, "mqtt published %s -> %s", MQTT_TOPIC, payload);
            } else {
                ESP_LOGW(TAG, "mqtt puback timeout");
                err = ESP_ERR_TIMEOUT;
            }
        }
    }

    if (!keep_connected || err != ESP_OK) {
        teardown_locked();
    }

    esp_pm_lock_release(wifi_no_sleep_lock);
    xSemaphoreGive(pub_mutex);
    return err;
}

void mqtt_pub_stop(void)
{
    // Wake any in-flight connect/publish wait immediately.
    stop_requested = true;
    xEventGroupSetBits(net_events, BIT_STOP_REQUESTED);

    xSemaphoreTake(pub_mutex, portMAX_DELAY);
    teardown_locked();
    xEventGroupClearBits(net_events, BIT_STOP_REQUESTED);
    stop_requested = false;
    xSemaphoreGive(pub_mutex);
}
