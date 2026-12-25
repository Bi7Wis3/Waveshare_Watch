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
#include <stdlib.h>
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
static volatile bool s_scanning; /* a scan runs: connection attempts wait, because they make it fail */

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
        if (s_enabled && !s_scanning) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_scanning) {
            return; /* the scan connects again when it is done */
        }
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

/* ---- Remembered networks ----------------------------------------------- */

/* Every network that was joined keeps its password: one line each, "name<0x1F>password", newest first. */
#define NETS_KEY "wifi_nets"
#define NETS_MAX 8
#define NETS_LEN (NETS_MAX * (33 + 65 + 2) + 1)
#define NETS_SEP '\x1f'

/* Looks a network up; copies its password when pass is not NULL. */
static bool nets_find(const char *ssid, char *pass, size_t pass_len)
{
    char *all = malloc(NETS_LEN);
    if (!all) {
        return false;
    }
    settings_get_str(NETS_KEY, all, NETS_LEN, "");
    bool found = false;
    char *save = NULL;
    for (char *line = strtok_r(all, "\n", &save); line && !found; line = strtok_r(NULL, "\n", &save)) {
        char *sep = strchr(line, NETS_SEP);
        if (sep && (size_t)(sep - line) == strlen(ssid) && !strncmp(line, ssid, sep - line)) {
            found = true;
            if (pass) {
                strlcpy(pass, sep + 1, pass_len);
            }
        }
    }
    free(all);
    return found;
}

/* Puts a network first in the list (password NULL: only removes it); the oldest falls off the end. */
static void nets_put(const char *ssid, const char *password)
{
    char *all = malloc(NETS_LEN), *out = calloc(1, NETS_LEN);
    if (all && out && ssid[0] && !strchr(ssid, '\n') && !strchr(ssid, NETS_SEP)) {
        settings_get_str(NETS_KEY, all, NETS_LEN, "");
        int count = 0;
        size_t used = 0;
        if (password && !strchr(password, '\n')) {
            used = snprintf(out, NETS_LEN, "%s%c%s\n", ssid, NETS_SEP, password);
            count = 1;
        }
        char *save = NULL;
        for (char *line = strtok_r(all, "\n", &save); line && count < NETS_MAX; line = strtok_r(NULL, "\n", &save)) {
            char *sep = strchr(line, NETS_SEP);
            const bool same = sep && (size_t)(sep - line) == strlen(ssid) && !strncmp(line, ssid, sep - line);
            if (sep && !same && used + strlen(line) + 2 < NETS_LEN) {
                used += snprintf(out + used, NETS_LEN - used, "%s\n", line);
                count++;
            }
        }
        settings_set_str(NETS_KEY, out);
    }
    free(all);
    free(out);
}

bool watch_wifi_known(const char *ssid)
{
    return nets_find(ssid, NULL, 0);
}

bool watch_wifi_connect_known(const char *ssid)
{
    char pass[65];
    if (!nets_find(ssid, pass, sizeof(pass))) {
        return false;
    }
    watch_wifi_set_credentials(ssid, pass);
    watch_wifi_set_enabled(true);
    return true;
}

void watch_wifi_forget(const char *ssid)
{
    nets_put(ssid, NULL);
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
        esp_err_t err = esp_wifi_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "could not start the radio (%s)", esp_err_to_name(err));
            return;
        }
        s_started = true;
    }
}

void watch_wifi_set_credentials(const char *ssid, const char *password)
{
    settings_set_str("wifi_ssid", ssid);
    settings_set_str("wifi_pass", password ? password : "");
    nets_put(ssid, password ? password : "");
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
        /* New details are refused while a connection attempt is running: end it first, and try again if
           the retry logic got in between. */
        esp_err_t err = ESP_FAIL;
        for (int attempt = 0; attempt < 5 && err != ESP_OK; attempt++) {
            if (s_started) {
                esp_wifi_disconnect();
            }
            err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
            if (err != ESP_OK) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "could not set the network (%s)", esp_err_to_name(err));
        }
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
    s_scanning = true;
    ensure_started(); /* scanning needs the radio on, even when Wi-Fi is "off" */
    watch_wifi_status_t before;
    watch_wifi_get_status(&before);
    bool reconnect = s_enabled && before.state != WATCH_WIFI_CONNECTED && watch_wifi_has_credentials();
    if (reconnect) {
        esp_wifi_disconnect(); /* a connection attempt in progress would make the scan fail */
    }

    /* Bluetooth shares the antenna: it stops advertising for the scan, and with a phone connected (which
       cannot be paused) the scan listens longer on each channel. */
    bool bt = watch_bt_is_enabled();
    if (bt) {
        watch_bt_quiet(true);
    }
    /* Longer on each channel than the default: a quick scan often misses half the networks. */
    wifi_scan_config_t cfg = {.show_hidden = false};
    cfg.scan_time.active.min = 120;
    cfg.scan_time.active.max = bt && watch_bt_is_connected() ? 400 : 250;
    esp_err_t err = esp_wifi_scan_start(&cfg, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan failed (%s), trying once more", esp_err_to_name(err));
        esp_wifi_scan_stop();
        err = esp_wifi_scan_start(&cfg, true);
    }
    if (bt) {
        watch_bt_quiet(false);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan failed (%s)", esp_err_to_name(err));
        if (was_off) {
            esp_wifi_stop();
            s_started = false;
        }
        s_scanning = false;
        if (reconnect && s_enabled) {
            s_retries = 0;
            esp_wifi_connect();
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
    s_scanning = false;
    if (reconnect && s_enabled) {
        s_retries = 0;
        set_state(WATCH_WIFI_CONNECTING);
        esp_wifi_connect();
    }
    return n;
}

/* ---- Bring-up ---------------------------------------------------------- */

void watch_wifi_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_status.state = WATCH_WIFI_OFF;

    {
        /* A network saved before the watch remembered several. */
        char ssid[33], pass[65];
        settings_get_str("wifi_ssid", ssid, sizeof(ssid), "");
        settings_get_str("wifi_pass", pass, sizeof(pass), "");
        if (ssid[0] && !nets_find(ssid, NULL, 0)) {
            nets_put(ssid, pass);
        }
    }
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    /* 20 MHz channels only: on a 40 MHz Wi-Fi link some Android phones no longer receive the watch's
       Bluetooth advertising (Espressif advisory AR2024-001). */
    esp_err_t bw = esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
    if (bw != ESP_OK) {
        ESP_LOGW(TAG, "could not set 20 MHz (%s)", esp_err_to_name(bw));
    }
    /* Wi-Fi uses less power with a little modem sleep; the link stays up. */
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);

    if (settings_get_int("wifi_on", 0) && watch_wifi_has_credentials()) {
        watch_wifi_set_enabled(true);
    }
}
