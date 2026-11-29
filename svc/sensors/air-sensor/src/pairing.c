#include "pairing.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "air-pairing";

#define NVS_NAMESPACE "bh_cfg"

/* ---- Gateway pairing UUIDs (little-endian for NimBLE) ------------------- */

// f0b10000-4e00-40b1-8000-00805f9b34fb
static const ble_uuid128_t SERVICE_UUID =
    BLE_UUID128_INIT(0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                     0xb1, 0x40, 0x00, 0x4e, 0x00, 0x00, 0xb1, 0xf0);

// f0b10001-4e00-40b1-8000-00805f9b34fb (READ: JSON {"sensorId","type","wifiMac"})
static const ble_uuid128_t CHAR_INFO_UUID =
    BLE_UUID128_INIT(0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                     0xb1, 0x40, 0x00, 0x4e, 0x01, 0x00, 0xb1, 0xf0);

// f0b10002-4e00-40b1-8000-00805f9b34fb (WRITE: gateway sensor AP SSID)
static const ble_uuid128_t CHAR_WIFI_SSID_UUID =
    BLE_UUID128_INIT(0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                     0xb1, 0x40, 0x00, 0x4e, 0x02, 0x00, 0xb1, 0xf0);

// f0b10003-4e00-40b1-8000-00805f9b34fb (WRITE: gateway sensor AP password)
static const ble_uuid128_t CHAR_WIFI_PASS_UUID =
    BLE_UUID128_INIT(0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                     0xb1, 0x40, 0x00, 0x4e, 0x03, 0x00, 0xb1, 0xf0);

// f0b10004-4e00-40b1-8000-00805f9b34fb (WRITE: gateway MQTT broker host:port)
static const ble_uuid128_t CHAR_BROKER_UUID =
    BLE_UUID128_INIT(0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                     0xb1, 0x40, 0x00, 0x4e, 0x04, 0x00, 0xb1, 0xf0);

// f0b10005-4e00-40b1-8000-00805f9b34fb (WRITE: "1" when admitted)
static const ble_uuid128_t CHAR_ADMIT_UUID =
    BLE_UUID128_INIT(0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                     0xb1, 0x40, 0x00, 0x4e, 0x05, 0x00, 0xb1, 0xf0);

/* ---- Pairing state ------------------------------------------------------ */

static char sensor_id[16];     // e.g. "air-0f2c"
static char info_json[96];     // {"sensorId":"air-0f2c","type":"AIR","wifiMac":"..."}
static bool identity_ready;
static gateway_config_t staged_cfg;
static uint8_t own_addr_type;
static volatile bool pairing_active;
static volatile bool pairing_connected;
static volatile bool pairing_admitted;

static void pairing_advertise(void);

/* ---- Identity from factory Wi-Fi MAC ------------------------------------ */

static void build_identity(void)
{
    if (identity_ready) {
        return;
    }
    uint8_t mac[6] = {0};
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));

    snprintf(sensor_id, sizeof(sensor_id), "air-%02x%02x", mac[4], mac[5]);
    snprintf(info_json, sizeof(info_json),
             "{\"sensorId\":\"%s\",\"type\":\"AIR\",\"wifiMac\":\"%02X:%02X:%02X:%02X:%02X:%02X\"}",
             sensor_id, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    identity_ready = true;
}

const char *pairing_get_sensor_id(void)
{
    build_identity();
    return sensor_id;
}

/* ---- NVS config persistence --------------------------------------------- */

void pairing_load_config(gateway_config_t *out)
{
    memset(out, 0, sizeof(*out));
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return;
    }

    uint8_t paired = 0;
    if (nvs_get_u8(h, "paired", &paired) == ESP_OK) {
        out->paired = (paired != 0);
    }

    size_t len = sizeof(out->ssid);
    if (nvs_get_str(h, "ssid", out->ssid, &len) != ESP_OK) {
        out->ssid[0] = '\0';
    }
    len = sizeof(out->pass);
    if (nvs_get_str(h, "pass", out->pass, &len) != ESP_OK) {
        out->pass[0] = '\0';
    }
    len = sizeof(out->broker);
    if (nvs_get_str(h, "broker", out->broker, &len) != ESP_OK) {
        out->broker[0] = '\0';
    }
    nvs_close(h);
}

esp_err_t pairing_save_config(const gateway_config_t *cfg)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_set_u8(h, "paired", cfg->paired ? 1 : 0);
    if (err == ESP_OK) {
        err = nvs_set_str(h, "ssid", cfg->ssid);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, "pass", cfg->pass);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, "broker", cfg->broker);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs save failed: %s", esp_err_to_name(err));
    }
    return err;
}

/* ---- GATT callbacks ----------------------------------------------------- */

static int read_gatt_string(struct os_mbuf *om, char *dst, size_t dst_size)
{
    memset(dst, 0, dst_size);
    uint16_t len = 0;
    int rc = ble_hs_mbuf_to_flat(om, dst, (uint16_t)(dst_size - 1), &len);
    if (rc != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    while (len > 0 && (dst[len - 1] == '\r' || dst[len - 1] == '\n')) {
        dst[--len] = '\0';
    }
    return 0;
}

static int info_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    ESP_LOGI(TAG, "gatt read info (%s)", sensor_id);
    int rc = os_mbuf_append(ctxt->om, info_json, strlen(info_json));
    return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int wifi_ssid_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                               struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    int rc = read_gatt_string(ctxt->om, staged_cfg.ssid, sizeof(staged_cfg.ssid));
    if (rc == 0) {
        ESP_LOGI(TAG, "gatt write wifi ssid: '%s'", staged_cfg.ssid);
    }
    return rc;
}

static int wifi_pass_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                               struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    int rc = read_gatt_string(ctxt->om, staged_cfg.pass, sizeof(staged_cfg.pass));
    if (rc == 0) {
        ESP_LOGI(TAG, "gatt write wifi pass (%u chars)", (unsigned)strlen(staged_cfg.pass));
    }
    return rc;
}

static int broker_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                            struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    int rc = read_gatt_string(ctxt->om, staged_cfg.broker, sizeof(staged_cfg.broker));
    if (rc == 0) {
        ESP_LOGI(TAG, "gatt write broker: '%s'", staged_cfg.broker);
    }
    return rc;
}

static int admit_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    char buf[16] = {0};
    uint16_t len = 0;
    int rc = ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf) - 1, &len);
    if (rc != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    while (len > 0 && (buf[len - 1] == ' ' || buf[len - 1] == '\r' || buf[len - 1] == '\n')) {
        buf[--len] = '\0';
    }

    ESP_LOGI(TAG, "gatt write admit: '%s' (len=%u)", buf, len);
    if (strcmp(buf, "1") == 0 || strcmp(buf, "true") == 0 || strcmp(buf, "TRUE") == 0 ||
        (len == 1 && buf[0] == 1)) {
        // Merge any newly provisioned fields onto the saved NVS config.
        gateway_config_t merged;
        pairing_load_config(&merged);
        if (staged_cfg.ssid[0] != '\0') {
            strlcpy(merged.ssid, staged_cfg.ssid, sizeof(merged.ssid));
        }
        if (staged_cfg.pass[0] != '\0') {
            strlcpy(merged.pass, staged_cfg.pass, sizeof(merged.pass));
        }
        if (staged_cfg.broker[0] != '\0') {
            strlcpy(merged.broker, staged_cfg.broker, sizeof(merged.broker));
        }
        if (merged.ssid[0] == '\0' || merged.broker[0] == '\0') {
            ESP_LOGW(TAG, "rejecting admit: missing wifi ssid or mqtt broker");
            return BLE_ATT_ERR_UNLIKELY;
        }
        merged.paired = true;
        if (pairing_save_config(&merged) != ESP_OK) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        pairing_admitted = true;
        ESP_LOGI(TAG, "admitted by gateway (%s, ssid='%s', broker='%s')",
                 sensor_id, merged.ssid, merged.broker);
    }
    return 0;
}

static const struct ble_gatt_svc_def pairing_gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &SERVICE_UUID.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &CHAR_INFO_UUID.u,
                .access_cb = info_access_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = &CHAR_WIFI_SSID_UUID.u,
                .access_cb = wifi_ssid_access_cb,
                .flags = BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &CHAR_WIFI_PASS_UUID.u,
                .access_cb = wifi_pass_access_cb,
                .flags = BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &CHAR_BROKER_UUID.u,
                .access_cb = broker_access_cb,
                .flags = BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &CHAR_ADMIT_UUID.u,
                .access_cb = admit_access_cb,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            { 0 },
        },
    },
    { 0 },
};

/* ---- GAP events & advertising ------------------------------------------- */

static int pairing_gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        ESP_LOGI(TAG, "ble connect status=%d", event->connect.status);
        if (event->connect.status == 0) {
            pairing_connected = true;
        } else if (pairing_active && !pairing_admitted) {
            pairing_advertise();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "ble disconnect reason=%d", event->disconnect.reason);
        pairing_connected = false;
        if (pairing_active && !pairing_admitted) {
            pairing_advertise();
        }
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        if (pairing_active && !pairing_admitted) {
            pairing_advertise();
        }
        return 0;

    default:
        return 0;
    }
}

static void pairing_advertise(void)
{
    // Primary adv packet (31 bytes max):
    //   flags (3) + 128-bit service UUID (18) + local name "air-xxxx" (10) = 31 bytes.
    struct ble_hs_adv_fields fields = {0};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128 = &SERVICE_UUID;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    fields.name = (const uint8_t *)sensor_id;
    fields.name_len = (uint8_t)strlen(sensor_id);
    fields.name_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_set_fields failed: %d", rc);
        return;
    }

    // Scan response packet (31 bytes max):
    //   128-bit service data: header (2) + UUID (16) + "AIR:air-xxxx" (12) = 30 bytes.
    uint8_t svc_data[16 + 13];
    memcpy(svc_data, SERVICE_UUID.value, 16);
    int text_len = snprintf((char *)(svc_data + 16), sizeof(svc_data) - 16, "AIR:%s", sensor_id);

    struct ble_hs_adv_fields rsp = {0};
    rsp.svc_data_uuid128 = svc_data;
    rsp.svc_data_uuid128_len = (uint8_t)(16 + text_len);

    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_rsp_set_fields failed: %d", rc);
        return;
    }

    struct ble_gap_adv_params adv_params = {0};
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;

    rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER,
                           &adv_params, pairing_gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "ble_gap_adv_start failed: %d", rc);
    }
}

static void ble_on_sync(void)
{
    int rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_id_infer_auto failed: %d", rc);
        return;
    }
    if (pairing_active) {
        pairing_advertise();
    }
}

static void ble_on_reset(int reason)
{
    ESP_LOGW(TAG, "ble host reset: reason=%d", reason);
}

static void ble_host_task(void *param)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* ---- Public API --------------------------------------------------------- */

esp_err_t ble_pairing_start(void)
{
    build_identity();
    memset(&staged_cfg, 0, sizeof(staged_cfg));
    pairing_admitted = false;
    pairing_connected = false;
    pairing_active = true;

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        pairing_active = false;
        ESP_LOGE(TAG, "nimble_port_init failed: %s", esp_err_to_name(err));
        return err;
    }

    ble_hs_cfg.reset_cb = ble_on_reset;
    ble_hs_cfg.sync_cb = ble_on_sync;

    ble_svc_gap_init();
    ble_svc_gatt_init();

    int rc = ble_gatts_count_cfg(pairing_gatt_svcs);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(pairing_gatt_svcs);
    }
    if (rc == 0) {
        rc = ble_svc_gap_device_name_set(sensor_id);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "gatt setup failed: %d", rc);
        pairing_active = false;
        nimble_port_deinit();
        return ESP_FAIL;
    }

    nimble_port_freertos_init(ble_host_task);
    ESP_LOGI(TAG, "pairing started (%s)", info_json);
    return ESP_OK;
}

void ble_pairing_stop(void)
{
    if (!pairing_active) {
        return;
    }
    pairing_active = false;
    ble_gap_adv_stop();

    int rc = nimble_port_stop();
    if (rc != 0) {
        ESP_LOGW(TAG, "nimble_port_stop failed: %d", rc);
    }
    esp_err_t err = nimble_port_deinit();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nimble_port_deinit failed: %s", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "pairing stopped (admitted=%s)", pairing_admitted ? "yes" : "no");
}

bool ble_pairing_is_active(void)
{
    return pairing_active;
}

bool ble_pairing_is_connected(void)
{
    return pairing_connected;
}

bool ble_pairing_is_admitted(void)
{
    return pairing_admitted;
}
