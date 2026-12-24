#include <string.h>
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "watch_core.h"

static const char *TAG = "settings";
static nvs_handle_t s_nvs;
static bool s_ready;

void settings_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "settings storage is unusable (%s), erasing it", esp_err_to_name(err));
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err == ESP_OK) {
        err = nvs_open("watch", NVS_READWRITE, &s_nvs);
    }
    s_ready = err == ESP_OK;
    if (!s_ready) {
        ESP_LOGE(TAG, "settings unavailable (%s), using defaults", esp_err_to_name(err));
    }
}

int32_t settings_get_int(const char *key, int32_t fallback)
{
    int32_t value = fallback;
    if (s_ready) {
        nvs_get_i32(s_nvs, key, &value);
    }
    return value;
}

void settings_set_int(const char *key, int32_t value)
{
    if (s_ready && nvs_set_i32(s_nvs, key, value) == ESP_OK) {
        nvs_commit(s_nvs);
    }
}

void settings_get_str(const char *key, char *out, size_t out_len, const char *fallback)
{
    size_t len = out_len;
    if (!s_ready || nvs_get_str(s_nvs, key, out, &len) != ESP_OK) {
        strlcpy(out, fallback, out_len);
    }
}

void settings_set_str(const char *key, const char *value)
{
    if (s_ready && nvs_set_str(s_nvs, key, value) == ESP_OK) {
        nvs_commit(s_nvs);
    }
}
