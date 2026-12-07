#include "ble_prov.h"
#include "app_settings.h"
#include "wifi_manager.h"

#include <stdio.h>
#include <string.h>
#include "cJSON.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "ble_prov";

// Service UUID: 4fafc201-1fb5-459e-8fcc-c5c9c331914b (little-endian for NimBLE)
static const ble_uuid128_t s_svc_uuid =
    BLE_UUID128_INIT(0x4b, 0x91, 0x31, 0xc3, 0xc9, 0xc5, 0xcc, 0x8f,
                     0x9e, 0x45, 0xb5, 0x1f, 0x01, 0xc2, 0xaf, 0x4f);

// Char WIFI_CRED (Write): beb5483e-36e1-4688-b7f5-ea07361b26a8
static const ble_uuid128_t s_cred_chr_uuid =
    BLE_UUID128_INIT(0xa8, 0x26, 0x1b, 0x36, 0x07, 0xea, 0xf5, 0xb7,
                     0x88, 0x46, 0xe1, 0x36, 0x3e, 0x48, 0xb5, 0xbe);

// Char WIFI_STATUS (Read + Notify): beb5483e-36e1-4688-b7f5-ea07361b26a9
static const ble_uuid128_t s_stat_chr_uuid =
    BLE_UUID128_INIT(0xa9, 0x26, 0x1b, 0x36, 0x07, 0xea, 0xf5, 0xb7,
                     0x88, 0x46, 0xe1, 0x36, 0x3e, 0x48, 0xb5, 0xbe);

// Char WIFI_SCAN (Read): beb5483e-36e1-4688-b7f5-ea07361b26aa
static const ble_uuid128_t s_scan_chr_uuid =
    BLE_UUID128_INIT(0xaa, 0x26, 0x1b, 0x36, 0x07, 0xea, 0xf5, 0xb7,
                     0x88, 0x46, 0xe1, 0x36, 0x3e, 0x48, 0xb5, 0xbe);

static bool s_ble_inited = false;
static bool s_ble_active = false;
static bool s_connecting = false;
static uint8_t s_own_addr_type = BLE_OWN_ADDR_PUBLIC;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_stat_val_handle = 0;
static char s_status_json[192] = "{\"connected\":false,\"ip\":\"0.0.0.0\",\"ssid\":\"\",\"state\":\"ready\"}";
static char s_scan_json[448] = "[]";
static bool s_scanning_wifi = false;

static void refresh_wifi_scan_cache(void)
{
    if (s_scanning_wifi) return;
    s_scanning_wifi = true;
    wifi_ap_record_t recs[12] = {0};
    uint16_t cnt = 12;
    if (wifi_manager_scan(recs, &cnt) == ESP_OK) {
        cJSON *arr = cJSON_CreateArray();
        for (uint16_t i = 0; i < cnt; i++) {
            const char *ssid = (const char *)recs[i].ssid;
            if (!ssid[0]) continue;
            bool dup = false;
            cJSON *item = NULL;
            cJSON_ArrayForEach(item, arr) {
                if (cJSON_IsString(item) && strcmp(item->valuestring, ssid) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup && cJSON_GetArraySize(arr) < 10) {
                cJSON_AddItemToArray(arr, cJSON_CreateString(ssid));
            }
        }
        char *printed = cJSON_PrintUnformatted(arr);
        cJSON_Delete(arr);
        if (printed) {
            strncpy(s_scan_json, printed, sizeof(s_scan_json) - 1);
            s_scan_json[sizeof(s_scan_json) - 1] = '\0';
            free(printed);
        }
    }
    s_scanning_wifi = false;
}

typedef struct {
    char ssid[33];
    char password[65];
} ble_wifi_req_t;

static void update_status_json(const char *state_str)
{
    bool conn = wifi_manager_is_connected();
    const char *ip = wifi_manager_get_ip();
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "connected", conn);
    cJSON_AddStringToObject(obj, "ip", ip ? ip : "0.0.0.0");
    cJSON_AddStringToObject(obj, "ssid", g_settings.wifi_ssid);
    cJSON_AddStringToObject(obj, "state", state_str ? state_str : (conn ? "connected" : "ready"));
    char *printed = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (printed) {
        strncpy(s_status_json, printed, sizeof(s_status_json) - 1);
        s_status_json[sizeof(s_status_json) - 1] = '\0';
        free(printed);
    }
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE && s_stat_val_handle != 0) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(s_status_json, strlen(s_status_json));
        if (om) {
            ble_gatts_notify_custom(s_conn_handle, s_stat_val_handle, om);
        }
    }
}

static void ble_connect_task(void *arg)
{
    ble_wifi_req_t *req = (ble_wifi_req_t *)arg;
    if (req) {
        update_status_json("connecting");
        bool ok = wifi_manager_test_connect(req->ssid, req->password, 15000);
        if (ok) {
            strncpy(g_settings.wifi_ssid, req->ssid, sizeof(g_settings.wifi_ssid) - 1);
            g_settings.wifi_ssid[sizeof(g_settings.wifi_ssid) - 1] = '\0';
            strncpy(g_settings.wifi_password, req->password, sizeof(g_settings.wifi_password) - 1);
            g_settings.wifi_password[sizeof(g_settings.wifi_password) - 1] = '\0';
            g_settings.is_configured = true;
            app_settings_save(&g_settings);
            if (wifi_manager_is_ap_active()) {
                wifi_manager_stop_ap_portal();
            }
            update_status_json("connected");
            ESP_LOGI(TAG, "BLE Wi-Fi conectat cu succes la '%s' (IP: %s)",
                     g_settings.wifi_ssid, wifi_manager_get_ip());
            vTaskDelay(pdMS_TO_TICKS(5000));
            ble_prov_stop();
        } else {
            update_status_json("error");
            ESP_LOGW(TAG, "BLE Wi-Fi conexiune esuata spre '%s'", req->ssid);
        }
        free(req);
    }
    s_connecting = false;
    vTaskDelete(NULL);
}

static int gatt_cred_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                               struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    char buf[192] = {0};
    uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    if (len == 0 || len >= sizeof(buf)) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    uint16_t copied = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, len, &copied) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    buf[copied] = '\0';

    cJSON *j = cJSON_Parse(buf);
    if (!j) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    cJSON *js = cJSON_GetObjectItem(j, "ssid");
    cJSON *jp = cJSON_GetObjectItem(j, "password");
    if (!cJSON_IsString(js) || !js->valuestring[0]) {
        cJSON_Delete(j);
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (!s_connecting) {
        ble_wifi_req_t *req = calloc(1, sizeof(ble_wifi_req_t));
        if (req) {
            strncpy(req->ssid, js->valuestring, sizeof(req->ssid) - 1);
            if (cJSON_IsString(jp) && jp->valuestring) {
                strncpy(req->password, jp->valuestring, sizeof(req->password) - 1);
            }
            s_connecting = true;
            xTaskCreate(ble_connect_task, "ble_wifi_conn", 4096, req, 5, NULL);
        }
    }
    cJSON_Delete(j);
    return 0;
}

static int gatt_stat_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                               struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (!s_connecting) {
        update_status_json(wifi_manager_is_connected() ? "connected" : "ready");
    }
    int rc = os_mbuf_append(ctxt->om, s_status_json, strlen(s_status_json));
    return (rc == 0) ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static void ble_scan_bg_task(void *arg)
{
    (void)arg;
    refresh_wifi_scan_cache();
    vTaskDelete(NULL);
}

static int gatt_scan_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                               struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (strcmp(s_scan_json, "[]") == 0 && !s_scanning_wifi) {
        xTaskCreate(ble_scan_bg_task, "ble_wifi_scan", 4096, NULL, 3, NULL);
    }
    int rc = os_mbuf_append(ctxt->om, s_scan_json, strlen(s_scan_json));
    return (rc == 0) ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static const struct ble_gatt_svc_def s_gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &s_cred_chr_uuid.u,
                .access_cb = gatt_cred_access_cb,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = &s_stat_chr_uuid.u,
                .access_cb = gatt_stat_access_cb,
                .val_handle = &s_stat_val_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            },
            {
                .uuid = &s_scan_chr_uuid.u,
                .access_cb = gatt_scan_access_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {0}
        },
    },
    {0}
};

static void ble_advertise(void);

static int ble_gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            ESP_LOGI(TAG, "Client BLE conectat (handle=%u)", s_conn_handle);
        } else {
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            if (s_ble_active) ble_advertise();
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "Client BLE deconectat");
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        if (s_ble_active) ble_advertise();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        if (s_ble_active) ble_advertise();
        break;
    default:
        break;
    }
    return 0;
}

static void ble_advertise(void)
{
    struct ble_hs_adv_fields fields = {0};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    const char *name = ble_svc_gap_device_name();
    fields.name = (uint8_t *)name;
    fields.name_len = strlen(name);
    fields.name_is_complete = 1;
    ble_gap_adv_set_fields(&fields);

    struct ble_hs_adv_fields rsp_fields = {0};
    rsp_fields.uuids128 = (ble_uuid128_t *)&s_svc_uuid;
    rsp_fields.num_uuids128 = 1;
    rsp_fields.uuids128_is_complete = 1;
    ble_gap_adv_rsp_set_fields(&rsp_fields);

    struct ble_gap_adv_params adv_params = {0};
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    adv_params.itvl_min = 0x20; // 20 ms
    adv_params.itvl_max = 0x40; // 40 ms
    int rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER,
                               &adv_params, ble_gap_event_cb, NULL);
    if (rc == 0) {
        ESP_LOGI(TAG, "BLE Advertising activ: '%s'", name);
    } else if (rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "ble_gap_adv_start rc=%d", rc);
    }
}

static void ble_on_sync(void)
{
    if (ble_hs_util_ensure_addr(0) != 0) return;
    if (ble_hs_id_infer_auto(0, &s_own_addr_type) != 0) return;
    if (s_ble_active) ble_advertise();
}

static void nimble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t ble_prov_start(void)
{
    s_ble_active = true;
    // Coexistenta Wi-Fi + BLE pe acelasi radio 2.4 GHz necesita WIFI_PS_MIN_MODEM,
    // altfel Wi-Fi monopolizeaza radioul si cererile CONNECT_IND BLE dau timeout (status 147).
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    if (s_ble_inited) {
        if (ble_hs_synced()) ble_advertise();
        return ESP_OK;
    }

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init esuat: %s", esp_err_to_name(err));
        s_ble_active = false;
        return err;
    }

    ble_hs_cfg.sync_cb = ble_on_sync;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_gap_device_name_set("Deye-BLE");

    int rc = ble_gatts_count_cfg(s_gatt_svcs);
    if (rc != 0) return ESP_FAIL;
    rc = ble_gatts_add_svcs(s_gatt_svcs);
    if (rc != 0) return ESP_FAIL;

    nimble_port_freertos_init(nimble_host_task);
    s_ble_inited = true;
    ESP_LOGI(TAG, "Serviciu BLE Wi-Fi Provisioning pornit ('Deye-BLE')");
    return ESP_OK;
}

void ble_prov_stop(void)
{
    s_ble_active = false;
    if (s_ble_inited) {
        ble_gap_adv_stop();
    }
    wifi_manager_apply_power_mode();
}

bool ble_prov_is_active(void)
{
    return s_ble_active;
}
