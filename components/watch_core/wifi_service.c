/*
 * Wi-Fi station and network time.
 *
 * One saved network (name + password, kept in settings). When Wi-Fi is on the watch joins it, keeps the
 * link up, and asks a time server for the clock once it has an address. The rest of the firmware reads a
 * small status snapshot (watch_wifi_status) and may ask for a scan of nearby networks.
 *
 * Wi-Fi events arrive on the system event task; the status snapshot is guarded by a mutex so the UI task
 * can read it at any time.
 */
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "watch_core.h"

static const char *TAG = "wifi";

static esp_netif_t *s_netif;
static SemaphoreHandle_t s_lock;
static watch_wifi_status_t s_status;
static bool s_enabled;      /* the user wants Wi-Fi on */
static bool s_started;      /* esp_wifi_start has run */
static bool s_sntp_running;
static int s_retries;

#define MAX_RETRIES 8

static void lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}
static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

void watch_wifi_get_status(watch_wifi_status_t *out)
{
    lock();
    *out = s_status;
    unlock();
}

static void set_state(watch_wifi_state_t state)
{
    lock();
    s_status.state = state;
    if (state != WATCH_WIFI_CONNECTED) {
        s_status.ip[0] = 0;
        s_status.rssi = 0;
    }
    unlock();
}

/* ---- Network time ------------------------------------------------------ */

static void on_ntp(struct timeval *tv)
{
    /* The SNTP code has already set the system clock; copy it into the backup clock chip. */
    time_service_adopt_system_time();
    lock();
    s_status.time_synced = true;
    unlock();
    ESP_LOGI(TAG, "time set from the network");
}

static void sntp_start(void)
{
    if (s_sntp_running) {
        esp_netif_sntp_deinit();
    }
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    cfg.sync_cb = on_ntp;
    cfg.start = true;
    if (esp_netif_sntp_init(&cfg) == ESP_OK) {
        s_sntp_running = true;
    }
}

/* ---- Events ------------------------------------------------------------ */

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        set_state(s_enabled ? WATCH_WIFI_CONNECTING : WATCH_WIFI_OFF);
        if (s_enabled && s_retries++ < MAX_RETRIES) {
            esp_wifi_connect();
        } else if (s_enabled) {
            ESP_LOGW(TAG, "giving up after %d tries", s_retries);
            set_state(WATCH_WIFI_FAILED);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = data;
        s_retries = 0;
        lock();
        s_status.state = WATCH_WIFI_CONNECTED;
        esp_ip4addr_ntoa(&event->ip_info.ip, s_status.ip, sizeof(s_status.ip));
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            strlcpy(s_status.ssid, (char *)ap.ssid, sizeof(s_status.ssid));
            s_status.rssi = ap.rssi;
            s_status.channel = ap.primary;
        }
        unlock();
        ESP_LOGI(TAG, "connected, address %s", s_status.ip);
        sntp_start();
    }
}

/* ---- Control ----------------------------------------------------------- */

static void load_creds(wifi_config_t *cfg)
{
    char ssid[33], pass[65];
    settings_get_str("wifi_ssid", ssid, sizeof(ssid), "");
    settings_get_str("wifi_pass", pass, sizeof(pass), "");
    memset(cfg, 0, sizeof(*cfg));
    strlcpy((char *)cfg->sta.ssid, ssid, sizeof(cfg->sta.ssid));
    strlcpy((char *)cfg->sta.password, pass, sizeof(cfg->sta.password));
    cfg->sta.scan_method = WIFI_ALL_CHANNEL_SCAN; /* pick the strongest matching AP */
}

bool watch_wifi_has_credentials(void)
{
    char ssid[33];
    settings_get_str("wifi_ssid", ssid, sizeof(ssid), "");
    return ssid[0] != 0;
}

static void ensure_started(void)
{
    if (!s_started) {
        ESP_ERROR_CHECK(esp_wifi_start());
        s_started = true;
    }
}

void watch_wifi_set_credentials(const char *ssid, const char *password)
{
    settings_set_str("wifi_ssid", ssid);
    settings_set_str("wifi_pass", password ? password : "");
    lock();
    strlcpy(s_status.ssid, ssid, sizeof(s_status.ssid));
    unlock();
    if (s_enabled) {
        watch_wifi_set_enabled(true); /* reconnect with the new details */
    }
}

void watch_wifi_set_enabled(bool enable)
{
    s_enabled = enable;
    settings_set_int("wifi_on", enable);
    s_retries = 0;
    if (enable) {
        wifi_config_t cfg;
        load_creds(&cfg);
        lock();
        strlcpy(s_status.ssid, (char *)cfg.sta.ssid, sizeof(s_status.ssid));
        unlock();
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
        ensure_started();
        set_state(cfg.sta.ssid[0] ? WATCH_WIFI_CONNECTING : WATCH_WIFI_IDLE);
        if (cfg.sta.ssid[0]) {
            esp_wifi_connect();
        }
    } else {
        if (s_started) {
            esp_wifi_disconnect();
            esp_wifi_stop();
            s_started = false;
        }
        set_state(WATCH_WIFI_OFF);
    }
}

bool watch_wifi_is_enabled(void)
{
    return s_enabled;
}

/* ---- Scan -------------------------------------------------------------- */

int watch_wifi_scan(watch_wifi_ap_t *out, int max)
{
    bool was_off = !s_started;
    ensure_started(); /* scanning needs the radio on, even when Wi-Fi is "off" */

    const wifi_scan_config_t cfg = {.show_hidden = false};
    if (esp_wifi_scan_start(&cfg, true) != ESP_OK) {
        if (was_off) {
            esp_wifi_stop();
            s_started = false;
        }
        return 0;
    }
    uint16_t found = 0;
    esp_wifi_scan_get_ap_num(&found);
    uint16_t want = found;
    wifi_ap_record_t *records = calloc(want, sizeof(*records));
    int n = 0;
    if (records && esp_wifi_scan_get_ap_records(&want, records) == ESP_OK) {
        for (int i = 0; i < want && n < max; i++) {
            if (records[i].ssid[0] == 0) {
                continue; /* hidden network, no name to show */
            }
            strlcpy(out[n].ssid, (char *)records[i].ssid, sizeof(out[n].ssid));
            out[n].rssi = records[i].rssi;
            out[n].open = records[i].authmode == WIFI_AUTH_OPEN;
            n++;
        }
    }
    free(records);
    if (was_off) {
        esp_wifi_stop();
        s_started = false;
    }
    return n;
}

/* ---- Bring-up ---------------------------------------------------------- */

void watch_wifi_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_status.state = WATCH_WIFI_OFF;

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    /* Wi-Fi uses less power with a little modem sleep; the link stays up. */
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);

    if (settings_get_int("wifi_on", 0) && watch_wifi_has_credentials()) {
        watch_wifi_set_enabled(true);
    }
}
