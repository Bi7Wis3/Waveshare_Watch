/* Hardware info: the chip, memory, flash, radio and the firmware build, on one scrollable page. */
#include <stdio.h>
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "watch_core.h"

static lv_obj_t *s_dynamic;
static lv_timer_t *s_timer;

static lv_obj_t *section(lv_obj_t *parent, const char *heading, const char *body)
{
    lv_obj_t *h = lv_label_create(parent);
    lv_label_set_text(h, heading);
    lv_obj_set_style_text_font(h, watch_font(20), 0);
    lv_obj_set_style_text_color(h, WATCH_COLOR_ACCENT, 0);

    lv_obj_t *b = lv_label_create(parent);
    lv_label_set_text(b, body);
    lv_obj_set_style_text_font(b, watch_font(20), 0);
    lv_obj_set_style_text_color(b, WATCH_COLOR_TEXT, 0);
    lv_label_set_long_mode(b, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(b, lv_pct(100));
    lv_obj_set_style_text_align(b, LV_TEXT_ALIGN_CENTER, 0);
    return b;
}

static void refresh(lv_timer_t *timer)
{
    int64_t up = esp_timer_get_time() / 1000000;
    watch_wifi_status_t wifi;
    watch_wifi_get_status(&wifi);
    char buf[160];
    snprintf(buf, sizeof(buf),
             "Uptime %lldh %lldm %llds\nHeap %u KB internal\n%u KB PSRAM free\nWi-Fi %s",
             up / 3600, (up % 3600) / 60, up % 60,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
             wifi.state == WATCH_WIFI_CONNECTED ? wifi.ip : "off");
    lv_label_set_text(s_dynamic, buf);
}

static void create(lv_obj_t *screen)
{
    lv_obj_t *page = lv_obj_create(screen);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, lv_pct(100), lv_pct(100));
    lv_obj_set_flex_flow(page, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(page, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(page, WATCH_SAFE_PAD_X - 6, 0);
    lv_obj_set_style_pad_top(page, WATCH_SAFE_PAD_Y - 14, 0);
    lv_obj_set_style_pad_bottom(page, WATCH_SAFE_PAD_Y, 0);
    lv_obj_set_style_pad_row(page, 6, 0);
    lv_obj_set_scroll_dir(page, LV_DIR_VER);

    lv_obj_t *title = lv_label_create(page);
    lv_label_set_text(title, "Hardware");
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_set_style_text_color(title, WATCH_COLOR_DIM, 0);
    lv_obj_set_style_pad_bottom(title, 8, 0);

    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash_size = 0;
    esp_flash_get_size(NULL, &flash_size);
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char buf[160];

    snprintf(buf, sizeof(buf), "ESP32-S3  rev %d.%d\n%d cores @ 240 MHz", chip.revision / 100,
             chip.revision % 100, chip.cores);
    section(page, "Chip", buf);

    snprintf(buf, sizeof(buf), "%lu MB flash\n%u MB PSRAM", (unsigned long)(flash_size / (1024 * 1024)),
             (unsigned)(heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / (1024 * 1024)));
    section(page, "Memory", buf);

    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    section(page, "MAC address", buf);

    snprintf(buf, sizeof(buf), "Touch %s\nMotion %s", board_touch_name(),
             board_imu_present() ? "QMI8658" : "none");
    section(page, "Peripherals", buf);

    snprintf(buf, sizeof(buf), "App %s\nESP-IDF %s", esp_app_get_description()->version, esp_get_idf_version());
    section(page, "Firmware", buf);

    section(page, "Live", "");
    s_dynamic = lv_obj_get_child(page, lv_obj_get_child_count(page) - 1);
    refresh(NULL);
    s_timer = lv_timer_create(refresh, 1000, NULL);
}

static void destroy(void)
{
    lv_timer_delete(s_timer);
    s_timer = NULL;
    s_dynamic = NULL;
}

const watch_app_t sysinfo_app = {
    .id = "sysinfo",
    .name = "Hardware",
    .icon = LV_SYMBOL_LIST,
    .create = create,
    .destroy = destroy,
};
