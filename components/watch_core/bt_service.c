/*
 * Bluetooth Low Energy: a connectable device named "esp-watch" with the standard battery and current time
 * services. A phone or computer can read the battery level and the clock, and can set the clock.
 *
 * Starting and stopping the Bluetooth stack takes too long for the UI task, so watch_bt_set_enabled() only
 * notes what the user wants and a short-lived worker task makes it so. Switched off, the whole stack is shut
 * down: the radio is off and its memory is free again.
 *
 * Bluetooth events arrive on the NimBLE host task.
 */
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "bt_link.h"
#include "watch_core.h"

static const char *TAG = "bt";

void ble_store_config_init(void); /* the stack's store for pairing keys; it has no header */

#define DEVICE_NAME "Wave-Watch"
#define APPEARANCE_WATCH 0x00C0
#define APPEARANCE_HID 0x03C0 /* a phone's own Bluetooth settings list input devices, and little else */
#define UUID_HID_SERVICE 0x1812
#define UUID_HID_INFO 0x2A4A
#define UUID_HID_REPORT_MAP 0x2A4B
#define UUID_HID_CONTROL 0x2A4C
#define UUID_HID_REPORT 0x2A4D
#define UUID_HID_PROTOCOL 0x2A4E
#define UUID_REPORT_REFERENCE 0x2908
#define UUID_DEVICE_INFO_SERVICE 0x180A
#define UUID_PNP_ID 0x2A50
#define MEDIA_REPORT_ID 1
#define UUID_BATTERY_SERVICE 0x180F
#define UUID_BATTERY_LEVEL 0x2A19
#define UUID_TIME_SERVICE 0x1805
#define UUID_CURRENT_TIME 0x2A2B
#define CURRENT_TIME_LEN 10

#define ADV_INTERVAL_MIN_MS 100 /* quick, so a phone's short scan in its settings finds the watch */
#define ADV_INTERVAL_MAX_MS 150
#define BATTERY_NOTIFY_MS 60000
#define SYNC_TIMEOUT_MS 3000
#define STOP_RETRY_MS 500

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_wanted;    /* the user wants Bluetooth on */
static volatile bool s_working;   /* the worker task is starting or stopping the stack */
static volatile bool s_running;   /* the stack is up */
static volatile bool s_connected;
static volatile bool s_quiet;     /* not advertising for a moment, so Wi-Fi can scan */
static SemaphoreHandle_t s_synced; /* given when the host and the radio have found each other */
static struct ble_npl_callout s_battery_timer;
static uint16_t s_battery_handle;
static uint16_t s_media_handle;
static uint16_t s_serial_tx_handle;
static volatile bool s_serial_listening; /* the phone asked for what the watch sends on the serial service */

/* The Nordic serial service: text both ways. The phone writes to RX and is notified on TX. */
static const ble_uuid128_t UUID_SERIAL_SERVICE =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e);
static const ble_uuid128_t UUID_SERIAL_RX =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5, 0x02, 0x00, 0x40, 0x6e);
static const ble_uuid128_t UUID_SERIAL_TX =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5, 0x03, 0x00, 0x40, 0x6e);

static int on_serial(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return 0; /* TX is only ever notified */
    }
    for (const struct os_mbuf *om = ctxt->om; om; om = SLIST_NEXT(om, om_next)) {
        phone_link_rx(om->om_data, om->om_len);
    }
    return 0;
}
static volatile uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;

/* ---- Services ---------------------------------------------------------- */

static int on_battery_level(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    int percent = watch_power_status()->percent; /* -1 when unknown */
    uint8_t level = percent < 0 ? 0 : percent > 100 ? 100 : percent;
    return os_mbuf_append(ctxt->om, &level, sizeof(level)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

/* Current Time: year (2 bytes, low first), month, day, hours, minutes, seconds, weekday (1 = Monday ... 7 =
   Sunday, 0 = unknown), 1/256 seconds, reason for the last change. All in local time. */
static int read_time(struct os_mbuf *om)
{
    time_t now = time(NULL);
    struct tm t;
    localtime_r(&now, &t);
    const int year = t.tm_year + 1900;
    const uint8_t buf[CURRENT_TIME_LEN] = {
        year & 0xFF, year >> 8, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec,
        t.tm_wday == 0 ? 7 : t.tm_wday, 0, 0,
    };
    return os_mbuf_append(om, buf, sizeof(buf)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int write_time(const struct os_mbuf *om)
{
    uint8_t buf[CURRENT_TIME_LEN];
    uint16_t len = 0;
    if (OS_MBUF_PKTLEN(om) != sizeof(buf) || ble_hs_mbuf_to_flat(om, buf, sizeof(buf), &len) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    const int year = buf[0] | buf[1] << 8;
    /* The clock chip stores years 2000-2099. */
    if (year < 2000 || year > 2099 || buf[2] < 1 || buf[2] > 12 || buf[3] < 1 || buf[3] > 31 || buf[4] > 23 ||
        buf[5] > 59 || buf[6] > 59) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    struct tm t = {
        .tm_year = year - 1900, .tm_mon = buf[2] - 1, .tm_mday = buf[3],
        .tm_hour = buf[4], .tm_min = buf[5], .tm_sec = buf[6],
        .tm_isdst = -1, /* let the time zone decide */
    };
    time_t utc = mktime(&t);
    /* mktime turns 30 February into 2 March: such a date was never valid. */
    if (utc == (time_t)-1 || t.tm_mday != buf[3]) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    time_service_set(utc);
    ESP_LOGI(TAG, "time set over Bluetooth");
    return 0;
}

static int on_current_time(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    return ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR ? write_time(ctxt->om) : read_time(ctxt->om);
}

/* Media remote: the watch is an input device with eight keys, one bit each (see watch_bt_media_key). */
static const uint8_t MEDIA_REPORT_MAP[] = {
    0x05, 0x0C,       /* usage page: consumer */
    0x09, 0x01,       /* usage: consumer control */
    0xA1, 0x01,       /* collection: application */
    0x85, MEDIA_REPORT_ID,
    0x15, 0x00,       /* each key 0 or 1 */
    0x25, 0x01,
    0x75, 0x01,       /* 1 bit each */
    0x95, 0x08,       /* 8 keys */
    0x09, 0xCD,       /* play/pause */
    0x09, 0xB5,       /* next track */
    0x09, 0xB6,       /* previous track */
    0x09, 0xE9,       /* volume up */
    0x09, 0xEA,       /* volume down */
    0x09, 0xE2,       /* mute */
    0x09, 0xB7,       /* stop */
    0x0A, 0x23, 0x02, /* home */
    0x81, 0x02,       /* input: data, variable, absolute */
    0xC0,
};

static int on_hid(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    static const uint8_t INFO[] = {0x11, 0x01, 0x00, 0x02}; /* HID 1.11, no country, normally connectable */
    static const uint8_t PNP[] = {0x01, 0xE5, 0x02, 0x01, 0x00, 0x00, 0x01}; /* Bluetooth id of Espressif */
    static const uint8_t REPORT_REF[] = {MEDIA_REPORT_ID, 0x01};            /* an input report */
    static const uint8_t PROTOCOL = 1, RELEASED = 0;
    const void *data = NULL;
    size_t len = 0;
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return 0; /* suspend, and the protocol mode: nothing to do */
    }
    switch ((uintptr_t)arg) {
    case UUID_HID_INFO: data = INFO; len = sizeof(INFO); break;
    case UUID_HID_REPORT_MAP: data = MEDIA_REPORT_MAP; len = sizeof(MEDIA_REPORT_MAP); break;
    case UUID_HID_PROTOCOL: data = &PROTOCOL; len = 1; break;
    case UUID_HID_REPORT: data = &RELEASED; len = 1; break;
    case UUID_REPORT_REFERENCE: data = REPORT_REF; len = sizeof(REPORT_REF); break;
    case UUID_PNP_ID: data = PNP; len = sizeof(PNP); break;
    default: return BLE_ATT_ERR_UNLIKELY;
    }
    return os_mbuf_append(ctxt->om, data, len) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static const struct ble_gatt_svc_def s_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &UUID_SERIAL_SERVICE.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = &UUID_SERIAL_RX.u,
                .access_cb = on_serial,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = &UUID_SERIAL_TX.u,
                .access_cb = on_serial,
                .flags = BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_serial_tx_handle,
            },
            {0},
        },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(UUID_HID_SERVICE),
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = BLE_UUID16_DECLARE(UUID_HID_INFO),
                .access_cb = on_hid, .arg = (void *)UUID_HID_INFO,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID_HID_REPORT_MAP),
                .access_cb = on_hid, .arg = (void *)UUID_HID_REPORT_MAP,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID_HID_CONTROL),
                .access_cb = on_hid, .arg = (void *)UUID_HID_CONTROL,
                .flags = BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID_HID_PROTOCOL),
                .access_cb = on_hid, .arg = (void *)UUID_HID_PROTOCOL,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID_HID_REPORT),
                .access_cb = on_hid, .arg = (void *)UUID_HID_REPORT,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_media_handle,
                .descriptors = (struct ble_gatt_dsc_def[]){
                    {
                        .uuid = BLE_UUID16_DECLARE(UUID_REPORT_REFERENCE),
                        .att_flags = BLE_ATT_F_READ,
                        .access_cb = on_hid, .arg = (void *)UUID_REPORT_REFERENCE,
                    },
                    {0},
                },
            },
            {0},
        },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(UUID_DEVICE_INFO_SERVICE),
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = BLE_UUID16_DECLARE(UUID_PNP_ID),
                .access_cb = on_hid, .arg = (void *)UUID_PNP_ID,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {0},
        },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(UUID_BATTERY_SERVICE),
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = BLE_UUID16_DECLARE(UUID_BATTERY_LEVEL),
                .access_cb = on_battery_level,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_battery_handle,
            },
            {0},
        },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(UUID_TIME_SERVICE),
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = BLE_UUID16_DECLARE(UUID_CURRENT_TIME),
                .access_cb = on_current_time,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {0},
        },
    },
    {0},
};

static void battery_timer_start(void)
{
    ble_npl_callout_reset(&s_battery_timer, ble_npl_time_ms_to_ticks32(BATTERY_NOTIFY_MS));
}

static void on_battery_timer(struct ble_npl_event *ev)
{
    if (s_connected) {
        ble_gatts_chr_updated(s_battery_handle); /* sends the level to a peer that asked for updates */
        battery_timer_start();
    }
}

/* ---- Advertising and connections --------------------------------------- */

static int on_gap_event(struct ble_gap_event *event, void *arg);

static void advertise(void)
{
    if (!s_wanted || s_quiet || s_connected || ble_gap_adv_active()) {
        return;
    }
    static const ble_uuid16_t uuids[] = {
        BLE_UUID16_INIT(UUID_HID_SERVICE),
        BLE_UUID16_INIT(UUID_BATTERY_SERVICE),
        BLE_UUID16_INIT(UUID_TIME_SERVICE),
    };
    const struct ble_hs_adv_fields fields = {
        .flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP,
        .name = (const uint8_t *)DEVICE_NAME,
        .name_len = strlen(DEVICE_NAME),
        .name_is_complete = 1,
        .uuids16 = uuids,
        .num_uuids16 = sizeof(uuids) / sizeof(uuids[0]),
        .uuids16_is_complete = 1,
        .appearance = APPEARANCE_HID,
        .appearance_is_present = 1,
    };
    const struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
        .itvl_min = BLE_GAP_ADV_ITVL_MS(ADV_INTERVAL_MIN_MS),
        .itvl_max = BLE_GAP_ADV_ITVL_MS(ADV_INTERVAL_MAX_MS),
    };
    uint8_t addr_type;
    int rc = ble_hs_id_infer_auto(0, &addr_type);
    if (rc == 0) {
        rc = ble_gap_adv_set_fields(&fields);
    }
    if (rc == 0) {
        /* A phone that asks for more also learns of the serial service; it does not fit the first packet. */
        const struct ble_hs_adv_fields more = {
            .uuids128 = &UUID_SERIAL_SERVICE,
            .num_uuids128 = 1,
            .uuids128_is_complete = 1,
        };
        rc = ble_gap_adv_rsp_set_fields(&more);
    }
    if (rc == 0) {
        rc = ble_gap_adv_start(addr_type, NULL, BLE_HS_FOREVER, &params, on_gap_event, NULL);
    }
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "could not advertise (%d)", rc);
    }
}

static int on_gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        s_connected = event->connect.status == 0;
        s_conn = s_connected ? event->connect.conn_handle : BLE_HS_CONN_HANDLE_NONE;
        if (s_connected) {
            ESP_LOGI(TAG, "connected");
            battery_timer_start();
        } else {
            advertise();
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected (%d)", event->disconnect.reason);
        s_connected = false;
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        if (s_serial_listening) {
            s_serial_listening = false;
            phone_link_ready(false);
        }
        ble_npl_callout_stop(&s_battery_timer);
        advertise();
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_serial_tx_handle) {
            const bool listening = event->subscribe.cur_notify;
            if (listening != s_serial_listening) {
                s_serial_listening = listening;
                phone_link_ready(listening);
            }
        }
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        if (event->enc_change.status == 0) {
            ESP_LOGI(TAG, "link encrypted");
        } else {
            ESP_LOGW(TAG, "pairing failed (0x%x)", event->enc_change.status);
        }
        break;
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        /* The phone forgot us and pairs again: drop the old keys and let it. */
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertise();
        break;
    default:
        break;
    }
    return 0;
}

/* ---- Starting and stopping the stack ----------------------------------- */

/* Also called when the host has recovered from a radio fault. */
static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "no Bluetooth address (%d)", rc);
    } else {
        advertise();
    }
    xSemaphoreGive(s_synced);
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "radio reset (%d)", reason);
}

static void host_task(void *arg)
{
    nimble_port_run(); /* returns after nimble_port_stop() */
    nimble_port_freertos_deinit();
}

static void stack_free(void)
{
    ble_npl_callout_deinit(&s_battery_timer);
    esp_err_t err = nimble_port_deinit();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "shutdown failed (%s)", esp_err_to_name(err));
    }
}

static bool stack_stop(void)
{
    /* Fails when a peer that went out of range does not confirm the disconnect in time. */
    if (nimble_port_stop() != 0) {
        return false;
    }
    stack_free();
    s_connected = false;
    s_conn = BLE_HS_CONN_HANDLE_NONE;
    if (s_serial_listening) {
        s_serial_listening = false;
        phone_link_ready(false);
    }
    s_running = false;
    ESP_LOGI(TAG, "off, %u bytes internal memory free", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return true;
}

static bool stack_start(void)
{
    esp_err_t err = nimble_port_init(); /* starts the radio's controller too */
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "start failed (%s)", esp_err_to_name(err));
        return false;
    }
    ble_npl_callout_init(&s_battery_timer, nimble_port_get_dflt_eventq(), on_battery_timer, NULL);
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    /* Pairing without a code ("just works"), remembered on both sides. */
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    /* Shutting down forgets the services, so they are added on every start. */
    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_gatts_count_cfg(s_services);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(s_services);
    }
    if (rc == 0) {
        rc = ble_svc_gap_device_name_set(DEVICE_NAME);
    }
    if (rc == 0) {
        rc = ble_svc_gap_device_appearance_set(APPEARANCE_HID);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "could not add the services (%d)", rc);
        stack_free();
        return false;
    }

    ble_store_config_init();

    xSemaphoreTake(s_synced, 0);
    /* Not nimble_port_freertos_init(): that aborts when there is no memory for the task. */
    err = esp_nimble_enable(host_task);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "no host task (%s)", esp_err_to_name(err));
        stack_free();
        return false;
    }
    s_running = true;
    /* Stopping is only safe once the host runs, so wait for it here. */
    if (xSemaphoreTake(s_synced, pdMS_TO_TICKS(SYNC_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "the radio does not answer");
        return false; /* the worker stops the stack again */
    }
    ESP_LOGI(TAG, "on, %u bytes internal memory free", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return true;
}

/* Starts or stops the stack until it matches what the user wants, then ends. */
static void worker_task(void *arg)
{
    if (!s_synced) {
        s_synced = xSemaphoreCreateBinary();
    }
    while (true) {
        taskENTER_CRITICAL(&s_mux);
        bool wanted = s_wanted;
        bool done = wanted == s_running;
        if (done) {
            s_working = false;
        }
        taskEXIT_CRITICAL(&s_mux);
        if (done) {
            break;
        }
        if (wanted) {
            if (!s_synced || !stack_start()) {
                s_wanted = false; /* show it as off; the saved choice stays, so the next boot tries again */
            }
        } else if (!stack_stop()) {
            ESP_LOGW(TAG, "still disconnecting");
            vTaskDelay(pdMS_TO_TICKS(STOP_RETRY_MS));
            if (s_wanted) {
                advertise(); /* switched on again meanwhile: carry on with the running stack */
            }
        }
    }
    vTaskDelete(NULL);
}

/* ---- Control ----------------------------------------------------------- */

static void apply(bool enable)
{
    taskENTER_CRITICAL(&s_mux);
    s_wanted = enable;
    bool start_worker = !s_working && s_wanted != s_running;
    if (start_worker) {
        s_working = true;
    }
    taskEXIT_CRITICAL(&s_mux);

    /* On the host's core and below its priority, so the host task is gone before its memory is freed. */
    if (start_worker && xTaskCreatePinnedToCore(worker_task, "bt_switch", 4096, NULL, 3, NULL, NIMBLE_CORE) != pdPASS) {
        ESP_LOGE(TAG, "no memory to switch Bluetooth %s", enable ? "on" : "off");
        s_wanted = s_running;
        s_working = false;
    }
}

void watch_bt_set_enabled(bool enable)
{
    settings_set_int("bt_on", enable);
    apply(enable);
}

bool watch_bt_is_enabled(void)
{
    return s_wanted;
}

bool watch_bt_is_connected(void)
{
    return s_connected;
}

/* The two radios share the antenna, and a Wi-Fi scan finds nothing while Bluetooth advertises. */
void watch_bt_quiet(bool quiet)
{
    s_quiet = quiet;
    if (!s_running || s_working || !ble_hs_synced()) {
        return;
    }
    if (quiet) {
        ble_gap_adv_stop();
    } else {
        advertise();
    }
}

bool bt_serial_send(const char *text)
{
    const uint16_t conn = s_conn;
    if (!s_running || s_working || conn == BLE_HS_CONN_HANDLE_NONE || !s_serial_listening) {
        return false;
    }
    size_t left = strlen(text);
    const size_t piece = ble_att_mtu(conn) > 23 ? ble_att_mtu(conn) - 3 : 20;
    int waits = 0;
    while (left > 0) {
        const size_t n = left < piece ? left : piece;
        struct os_mbuf *om = ble_hs_mbuf_from_flat(text, n);
        int rc = om ? ble_gatts_notify_custom(conn, s_serial_tx_handle, om) : BLE_HS_ENOMEM;
        if (rc == BLE_HS_ENOMEM && waits++ < 50) {
            vTaskDelay(pdMS_TO_TICKS(20)); /* the radio is behind: let it send */
            continue;
        }
        if (rc != 0) {
            return false;
        }
        text += n;
        left -= n;
    }
    return true;
}

bool watch_bt_media_key(uint8_t keys)
{
    const uint16_t conn = s_conn;
    if (!s_running || s_working || conn == BLE_HS_CONN_HANDLE_NONE) {
        return false;
    }
    /* Pressed, then released. */
    const uint8_t reports[2] = {keys, 0};
    for (int i = 0; i < 2; i++) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(&reports[i], 1);
        if (!om || ble_gatts_notify_custom(conn, s_media_handle, om) != 0) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    return true;
}

const char *watch_bt_name(void)
{
    return DEVICE_NAME;
}

void watch_bt_forget_all(void)
{
    if (s_running && !s_working && ble_hs_synced()) {
        ble_store_clear();
        ESP_LOGI(TAG, "paired phones forgotten");
    } else {
        ESP_LOGW(TAG, "switch Bluetooth on to forget paired phones");
    }
}

bool watch_bt_radio_busy(void)
{
    return s_wanted || s_working || s_running;
}

void watch_bt_init(void)
{
    if (settings_get_int("bt_on", 0)) {
        apply(true);
    }
}
