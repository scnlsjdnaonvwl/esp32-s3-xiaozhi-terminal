/* Basic radio checks for ESP32-S3; uses only ESP-IDF's Wi-Fi and NimBLE. */
#include "radio_tests.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#define WIFI_SCAN_TIMEOUT_MS 6000
#define BLE_SYNC_TIMEOUT_MS 4000
#define BLE_SCAN_TIME_MS 8000
#define BLE_SCAN_WAIT_MS 10000
#define WIFI_RECORD_COUNT 10
#define ECHO_MAX_LEN 64

static const char *TAG = "RADIO_TEST";
static char s_device_name[20] = "S3-TEST-0000";
static SemaphoreHandle_t s_wifi_scan_done;
static SemaphoreHandle_t s_ble_sync_done;
static SemaphoreHandle_t s_ble_scan_done;
static portMUX_TYPE s_status_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_run_started;
static uint8_t s_own_addr_type;
static bool s_ble_scan_started;
static uint8_t s_echo[ECHO_MAX_LEN] = "ESP32-S3 echo ready";
static uint16_t s_echo_len = sizeof("ESP32-S3 echo ready") - 1;

typedef struct {
    bool wifi_failed;
    bool wifi_scan_complete;
    bool wifi_scan_failed;
    bool ap_ready;
    uint16_t wifi_ap_count;
    uint32_t ap_associations;
    uint32_t ap_dhcp_leases;
    bool ble_failed;
    bool ble_synced;
    bool ble_scan_complete;
    bool ble_advertising;
    bool ble_connected;
    uint32_t ble_reports;
    uint32_t ble_connections;
    uint32_t ble_reads;
    uint32_t ble_writes;
} radio_status_t;

static radio_status_t s_status;
static int ble_gap_event(struct ble_gap_event *event, void *arg);
static void ble_advertise(void);

static void wifi_error(const char *operation, esp_err_t err)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.wifi_failed = true;
    portEXIT_CRITICAL(&s_status_lock);
    ESP_LOGE(TAG, "[FAIL] Wi-Fi %s: %s (0x%x)", operation, esp_err_to_name(err), (unsigned)err);
}

static void ble_error(const char *operation, int rc)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.ble_failed = true;
    portEXIT_CRITICAL(&s_status_lock);
    ESP_LOGE(TAG, "[FAIL] BLE %s: rc=%d", operation, rc);
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        const wifi_event_sta_scan_done_t *event = data;
        portENTER_CRITICAL(&s_status_lock);
        s_status.wifi_scan_failed = event->status != 0;
        portEXIT_CRITICAL(&s_status_lock);
        if (event->status != 0) {
            ESP_LOGE(TAG, "[FAIL] Wi-Fi scan completion status=%" PRIu32, event->status);
        }
        xSemaphoreGive(s_wifi_scan_done);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
        portENTER_CRITICAL(&s_status_lock);
        s_status.ap_ready = true;
        portEXIT_CRITICAL(&s_status_lock);
        ESP_LOGI(TAG, "[READY] Open Wi-Fi AP '%s'; join with a phone (no Internet expected)", s_device_name);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        const wifi_event_ap_staconnected_t *event = data;
        portENTER_CRITICAL(&s_status_lock);
        s_status.ap_associations++;
        portEXIT_CRITICAL(&s_status_lock);
        ESP_LOGI(TAG, "[PASS] Wi-Fi TX/RX association: client " MACSTR ", AID=%u", MAC2STR(event->mac), event->aid);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        const wifi_event_ap_stadisconnected_t *event = data;
        ESP_LOGI(TAG, "Wi-Fi client disconnected: " MACSTR ", reason=%u", MAC2STR(event->mac), event->reason);
    } else if (base == IP_EVENT && id == IP_EVENT_ASSIGNED_IP_TO_CLIENT) {
        const ip_event_assigned_ip_to_client_t *event = data;
        portENTER_CRITICAL(&s_status_lock);
        s_status.ap_dhcp_leases++;
        portEXIT_CRITICAL(&s_status_lock);
        ESP_LOGI(TAG, "[PASS] Wi-Fi DHCP exchange: client IP " IPSTR, IP2STR(&event->ip));
    }
}

/* Create netifs without the assert/ESP_ERROR_CHECK used by convenience helpers. */
static bool wifi_prepare(void)
{
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        wifi_error("esp_netif_init", err);
        return false;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        wifi_error("event loop", err);
        return false;
    }
    esp_netif_config_t sta_cfg = ESP_NETIF_DEFAULT_WIFI_STA();
    esp_netif_config_t ap_cfg = ESP_NETIF_DEFAULT_WIFI_AP();
    esp_netif_t *sta = esp_netif_new(&sta_cfg);
    esp_netif_t *ap = esp_netif_new(&ap_cfg);
    if (!sta || !ap) {
        if (sta) {
            esp_netif_destroy(sta);
        }
        if (ap) {
            esp_netif_destroy(ap);
        }
        wifi_error("network interface allocation", ESP_ERR_NO_MEM);
        return false;
    }

#define WIFI_TRY(call) do { err = (call); if (err != ESP_OK) { wifi_error(#call, err); return false; } } while (0)
    WIFI_TRY(esp_netif_attach_wifi_station(sta));
    WIFI_TRY(esp_netif_attach_wifi_ap(ap));
    WIFI_TRY(esp_wifi_set_default_wifi_sta_handlers());
    WIFI_TRY(esp_wifi_set_default_wifi_ap_handlers());
    WIFI_TRY(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    WIFI_TRY(esp_event_handler_register(IP_EVENT, IP_EVENT_ASSIGNED_IP_TO_CLIENT, wifi_event, NULL));
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    WIFI_TRY(esp_wifi_init(&init_cfg));
    /* Test settings are kept in RAM; no credentials are saved or used. */
    WIFI_TRY(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    WIFI_TRY(esp_wifi_set_mode(WIFI_MODE_APSTA));
    wifi_config_t config = {
        .ap = {
            .channel = 1,
            .authmode = WIFI_AUTH_OPEN,
            .max_connection = 2,
            .beacon_interval = 100,
        },
    };
    memcpy(config.ap.ssid, s_device_name, strlen(s_device_name));
    config.ap.ssid_len = strlen(s_device_name);
    WIFI_TRY(esp_wifi_set_config(WIFI_IF_AP, &config));
    WIFI_TRY(esp_wifi_start());
#undef WIFI_TRY
    return true;
}

static void wifi_scan_test(void)
{
    wifi_scan_config_t scan_cfg = {
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active = { .min = 80, .max = 120 },
    };
    ESP_LOGI(TAG, "Scanning nearby 2.4 GHz Wi-Fi APs (no router connection)");
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, false);
    if (err != ESP_OK) {
        wifi_error("scan start", err);
        return;
    }
    if (xSemaphoreTake(s_wifi_scan_done, pdMS_TO_TICKS(WIFI_SCAN_TIMEOUT_MS)) != pdTRUE) {
        (void)esp_wifi_scan_stop();
        (void)esp_wifi_clear_ap_list();
        wifi_error("scan timeout", ESP_ERR_TIMEOUT);
        return;
    }
    portENTER_CRITICAL(&s_status_lock);
    bool scan_failed = s_status.wifi_scan_failed;
    portEXIT_CRITICAL(&s_status_lock);
    if (scan_failed) {
        (void)esp_wifi_clear_ap_list();
        return;
    }

    uint16_t total = 0;
    err = esp_wifi_scan_get_ap_num(&total);
    if (err != ESP_OK) {
        (void)esp_wifi_clear_ap_list();
        wifi_error("scan AP count", err);
        return;
    }
    wifi_ap_record_t records[WIFI_RECORD_COUNT] = {0};
    uint16_t stored = WIFI_RECORD_COUNT;
    err = esp_wifi_scan_get_ap_records(&stored, records);
    if (err != ESP_OK) {
        (void)esp_wifi_clear_ap_list();
        wifi_error("scan records", err);
        return;
    }
    portENTER_CRITICAL(&s_status_lock);
    s_status.wifi_scan_complete = true;
    s_status.wifi_ap_count = total;
    portEXIT_CRITICAL(&s_status_lock);
    if (total) {
        ESP_LOGI(TAG, "[PASS] Wi-Fi RX: %u nearby APs; displaying at most %d", total, WIFI_RECORD_COUNT);
    } else {
        ESP_LOGW(TAG, "[WAIT] Wi-Fi RX: no nearby AP; result inconclusive, try near a 2.4 GHz router");
    }
    for (uint16_t i = 0; i < stored; i++) {
        ESP_LOGI(TAG, "  AP %u: SSID='%.*s', RSSI=%d dBm, channel=%u", i + 1,
                 (int)sizeof(records[i].ssid), (const char *)records[i].ssid, records[i].rssi, records[i].primary);
    }
}

/* UUIDs are stored least-significant byte first as required by NimBLE. */
static const ble_uuid128_t s_service_uuid = BLE_UUID128_INIT(
    0x00, 0xc1, 0x92, 0xe7, 0x45, 0xc0, 0x7c, 0x8d,
    0x71, 0x4a, 0x23, 0x9d, 0x01, 0x00, 0x7d, 0x7c);
static const ble_uuid128_t s_echo_uuid = BLE_UUID128_INIT(
    0x00, 0xc1, 0x92, 0xe7, 0x45, 0xc0, 0x7c, 0x8d,
    0x71, 0x4a, 0x23, 0x9d, 0x02, 0x00, 0x7d, 0x7c);

static int echo_access(uint16_t conn_handle, uint16_t attr_handle,
                       struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr_handle;
    (void)arg;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        int rc = os_mbuf_append(ctxt->om, s_echo, s_echo_len);
        if (rc != 0) {
            return BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        if (conn_handle != BLE_HS_CONN_HANDLE_NONE) {
            portENTER_CRITICAL(&s_status_lock);
            s_status.ble_reads++;
            portEXIT_CRITICAL(&s_status_lock);
            ESP_LOGI(TAG, "BLE echo READ response queued: %u bytes; verify contents on phone", s_echo_len);
        }
        return 0;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
        if (len > ECHO_MAX_LEN) {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        uint8_t incoming[ECHO_MAX_LEN];
        int rc = ble_hs_mbuf_to_flat(ctxt->om, incoming, sizeof(incoming), &len);
        if (rc != 0) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        memcpy(s_echo, incoming, len);
        s_echo_len = len;
        portENTER_CRITICAL(&s_status_lock);
        s_status.ble_writes++;
        portEXIT_CRITICAL(&s_status_lock);
        ESP_LOGI(TAG, "[PASS] BLE RX echo WRITE: %u bytes; READ same characteristic to check TX", len);
        return 0;
    }
    return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def s_gatt_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_service_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &s_echo_uuid.u,
                .access_cb = echo_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {0},
        },
    },
    {0},
};

static void ble_advertise(void)
{
    if (ble_gap_adv_active()) {
        return;
    }
    struct ble_hs_adv_fields fields = {
        .flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP,
        .name = (const uint8_t *)s_device_name,
        .name_len = strlen(s_device_name),
        .name_is_complete = 1,
    };
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ble_error("advertising data", rc);
        return;
    }
    struct ble_hs_adv_fields response = {
        .uuids128 = &s_service_uuid,
        .num_uuids128 = 1,
        .uuids128_is_complete = 1,
    };
    rc = ble_gap_adv_rsp_set_fields(&response);
    if (rc != 0) {
        ble_error("scan response data", rc);
        return;
    }
    struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
    };
    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params, ble_gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ble_error("advertising start", rc);
        return;
    }
    portENTER_CRITICAL(&s_status_lock);
    s_status.ble_advertising = true;
    portEXIT_CRITICAL(&s_status_lock);
    ESP_LOGI(TAG, "[READY] BLE '%s': connect with a BLE GATT app; echo characteristic ...0002 (0..64 bytes)", s_device_name);
}

static int ble_gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_DISC: {
        portENTER_CRITICAL(&s_status_lock);
        uint32_t reports = ++s_status.ble_reports;
        portEXIT_CRITICAL(&s_status_lock);
        if (reports <= 5) {
            const ble_addr_t *address = &event->disc.addr;
            ESP_LOGI(TAG, "  BLE report %" PRIu32 ": %02X:%02X:%02X:%02X:%02X:%02X RSSI=%d dBm",
                     reports, address->val[5], address->val[4], address->val[3],
                     address->val[2], address->val[1], address->val[0], event->disc.rssi);
        }
        return 0;
    }
    case BLE_GAP_EVENT_DISC_COMPLETE: {
        portENTER_CRITICAL(&s_status_lock);
        s_status.ble_scan_complete = true;
        uint32_t reports = s_status.ble_reports;
        portEXIT_CRITICAL(&s_status_lock);
        if (event->disc_complete.reason != 0) {
            ble_error("scan completion", event->disc_complete.reason);
        } else if (reports) {
            ESP_LOGI(TAG, "[PASS] BLE RX: %" PRIu32 " advertising reports (not a unique-device count)", reports);
        } else {
            ESP_LOGW(TAG, "[WAIT] BLE RX: no advertiser found; result inconclusive, enable a nearby BLE advertiser");
        }
        ble_advertise();
        xSemaphoreGive(s_ble_scan_done);
        return 0;
    }
    case BLE_GAP_EVENT_CONNECT:
        portENTER_CRITICAL(&s_status_lock);
        s_status.ble_advertising = false;
        s_status.ble_connected = event->connect.status == 0;
        if (event->connect.status == 0) {
            s_status.ble_connections++;
        }
        portEXIT_CRITICAL(&s_status_lock);
        if (event->connect.status == 0) {
            ESP_LOGI(TAG, "[PASS] BLE TX/RX connection: handle=%u", event->connect.conn_handle);
        } else {
            ESP_LOGW(TAG, "BLE connection attempt ended: status=%d; advertising again", event->connect.status);
            ble_advertise();
        }
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        portENTER_CRITICAL(&s_status_lock);
        s_status.ble_connected = false;
        portEXIT_CRITICAL(&s_status_lock);
        ESP_LOGI(TAG, "BLE disconnected: reason=%d; advertising again", event->disconnect.reason);
        ble_advertise();
        return 0;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        portENTER_CRITICAL(&s_status_lock);
        s_status.ble_advertising = false;
        portEXIT_CRITICAL(&s_status_lock);
        ESP_LOGW(TAG, "BLE advertising ended: reason=%d", event->adv_complete.reason);
        ble_advertise();
        return 0;
    default:
        return 0;
    }
}

static void ble_on_reset(int reason)
{
    ble_error("host reset", reason);
    portENTER_CRITICAL(&s_status_lock);
    s_status.ble_synced = false;
    s_status.ble_advertising = false;
    s_status.ble_connected = false;
    portEXIT_CRITICAL(&s_status_lock);
    xSemaphoreGive(s_ble_scan_done);
}

static void ble_on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc == 0) {
        rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    }
    if (rc != 0) {
        ble_error("identity address", rc);
        xSemaphoreGive(s_ble_sync_done);
        xSemaphoreGive(s_ble_scan_done);
        return;
    }
    portENTER_CRITICAL(&s_status_lock);
    s_status.ble_synced = true;
    portEXIT_CRITICAL(&s_status_lock);
    xSemaphoreGive(s_ble_sync_done);
    if (s_ble_scan_started) {
        /* After a controller/host reset, keep the manual test available. */
        ble_advertise();
        return;
    }
    s_ble_scan_started = true;
    struct ble_gap_disc_params params = {
        .itvl = 160,     /* 100 ms interval, 50 ms window; allows coexistence. */
        .window = 80,
        .passive = 0,
        .filter_duplicates = 1,
        .filter_policy = 0,
        .limited = 0,
    };
    ESP_LOGI(TAG, "Actively scanning nearby BLE advertisements for %d seconds", BLE_SCAN_TIME_MS / 1000);
    rc = ble_gap_disc(s_own_addr_type, BLE_SCAN_TIME_MS, &params, ble_gap_event, NULL);
    if (rc != 0) {
        ble_error("scan start", rc);
        ble_advertise();
        xSemaphoreGive(s_ble_scan_done);
    }
}

static void ble_host_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    ble_error("host task stopped", BLE_HS_EDISABLED);
    vTaskDelete(NULL);
}

static void ble_test(void)
{
    int rc = nimble_port_init();
    if (rc != ESP_OK) {
        ble_error("NimBLE initialization", rc);
        return;
    }
    ble_hs_cfg.reset_cb = ble_on_reset;
    ble_hs_cfg.sync_cb = ble_on_sync;
    /* Read/write does not require pairing; do not persist any bonds. */
    ble_hs_cfg.sm_bonding = 0;
    ble_hs_cfg.sm_mitm = 0;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    rc = ble_svc_gap_device_name_set(s_device_name);
    if (rc == 0) {
        rc = ble_gatts_count_cfg(s_gatt_services);
    }
    if (rc == 0) {
        rc = ble_gatts_add_svcs(s_gatt_services);
    }
    if (rc != 0) {
        ble_error("GATT setup", rc);
        (void)nimble_port_deinit();
        return;
    }
    /* The IDF convenience wrapper does not check task creation's result. */
    BaseType_t created = xTaskCreatePinnedToCore(ble_host_task, "s3_ble_host",
        CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE, NULL, configMAX_PRIORITIES - 4,
        NULL, CONFIG_BT_NIMBLE_PINNED_TO_CORE);
    if (created != pdPASS) {
        ble_error("host task allocation", BLE_HS_ENOMEM);
        (void)nimble_port_deinit();
        return;
    }
    if (xSemaphoreTake(s_ble_sync_done, pdMS_TO_TICKS(BLE_SYNC_TIMEOUT_MS)) != pdTRUE) {
        ble_error("host synchronization timeout", BLE_HS_ETIMEOUT);
        return;
    }
    portENTER_CRITICAL(&s_status_lock);
    bool synced = s_status.ble_synced;
    portEXIT_CRITICAL(&s_status_lock);
    if (!synced) {
        return;
    }
    if (xSemaphoreTake(s_ble_scan_done, pdMS_TO_TICKS(BLE_SCAN_WAIT_MS)) != pdTRUE) {
        ble_error("scan callback timeout", BLE_HS_ETIMEOUT);
        /* Cancellation is thread-safe and does not send DISC_COMPLETE. */
        rc = ble_gap_disc_cancel();
        if (rc == 0 || rc == BLE_HS_EALREADY) {
            ble_advertise();
        } else {
            ble_error("scan cancellation", rc);
        }
    }
}

void radio_tests_run(void)
{
    if (s_run_started) {
        radio_tests_print_status();
        return;
    }
    s_run_started = true;
    uint8_t mac[6] = {0};
    esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (err == ESP_OK) {
        snprintf(s_device_name, sizeof(s_device_name), "S3-TEST-%02X%02X", mac[4], mac[5]);
    } else {
        ESP_LOGW(TAG, "Device-name MAC unavailable: %s; using %s", esp_err_to_name(err), s_device_name);
    }
    s_wifi_scan_done = xSemaphoreCreateBinary();
    s_ble_sync_done = xSemaphoreCreateBinary();
    s_ble_scan_done = xSemaphoreCreateBinary();
    if (s_wifi_scan_done) {
        if (wifi_prepare()) {
            wifi_scan_test();
        }
    } else {
        wifi_error("scan semaphore allocation", ESP_ERR_NO_MEM);
    }
    if (s_ble_sync_done && s_ble_scan_done) {
        ble_test();
    } else {
        ble_error("semaphore allocation", BLE_HS_ENOMEM);
    }
    radio_tests_print_status();
}

void radio_tests_print_status(void)
{
    portENTER_CRITICAL(&s_status_lock);
    radio_status_t snapshot = s_status;
    portEXIT_CRITICAL(&s_status_lock);
    const char *wifi_rx = snapshot.wifi_failed || snapshot.wifi_scan_failed ? "FAIL" :
                          snapshot.wifi_scan_complete && snapshot.wifi_ap_count ? "PASS" : "WAIT";
    const char *wifi_txrx = snapshot.ap_associations ? "PASS" : snapshot.wifi_failed ? "FAIL" : "WAIT";
    const char *ble_rx = snapshot.ble_failed ? "FAIL" : snapshot.ble_reports ? "PASS" : "WAIT";
    const char *ble_txrx = snapshot.ble_connections ? "PASS" : snapshot.ble_failed ? "FAIL" : "WAIT";
    ESP_LOGI(TAG, "Wi-Fi RX [%s] APs=%u | TX/RX [%s] associations=%" PRIu32 " DHCP=%" PRIu32 " AP=%s (%s)",
             wifi_rx, snapshot.wifi_ap_count, wifi_txrx, snapshot.ap_associations,
             snapshot.ap_dhcp_leases, snapshot.ap_ready ? "ready" : "unavailable", s_device_name);
    ESP_LOGI(TAG, "BLE RX [%s] reports=%" PRIu32 " | TX/RX [%s] connections=%" PRIu32 " reads=%" PRIu32 " writes=%" PRIu32 " | %s (%s)",
             ble_rx, snapshot.ble_reports, ble_txrx, snapshot.ble_connections,
             snapshot.ble_reads, snapshot.ble_writes,
             snapshot.ble_connected ? "connected" : snapshot.ble_advertising ? "advertising" : "unavailable", s_device_name);
    ESP_LOGI(TAG, "WAIT means missing external evidence; phone connection and BLE echo read-back complete manual checks");
}
