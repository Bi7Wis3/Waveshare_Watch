/* Settings: brightness, screen timeout, device information, power off. */
#include <stdio.h>
#include "esp_app_desc.h"
#include "watch_core.h"

static const int s_timeouts[] = {10, 15, 30, 60, 120, 300, 0}; /* 0 = never turn off */
#define TIMEOUT_COUNT ((int)(sizeof(s_timeouts) / sizeof(s_timeouts[0])))

static lv_obj_t *s_timeout_label;
static lv_obj_t *s_tz_label;

static void brightness_cb(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    bool released = lv_event_get_code(e) == LV_EVENT_RELEASED;
    watch_brightness_set(lv_slider_get_value(slider), released);
}

static void show_timeout(void)
{
    int s = watch_screen_timeout_get();
    if (s <= 0) {
        lv_label_set_text(s_timeout_label, "Screen stays on");
    } else if (s % 60 == 0) {
        lv_label_set_text_fmt(s_timeout_label, "Screen off after %d min", s / 60);
    } else {
        lv_label_set_text_fmt(s_timeout_label, "Screen off after %d s", s);
    }
}

static void timeout_cb(lv_event_t *e)
{
    int next = 0;
    for (int i = 0; i < TIMEOUT_COUNT; i++) {
        if (s_timeouts[i] == watch_screen_timeout_get()) {
            next = (i + 1) % TIMEOUT_COUNT;
        }
    }
    watch_screen_timeout_set(s_timeouts[next], true);
    show_timeout();
}

static void show_tz(void)
{
    int i = watch_tz_current_index();
    lv_label_set_text_fmt(s_tz_label, "Time zone: %s", i >= 0 ? watch_tz_name(i) : "custom");
}

static void tz_cb(lv_event_t *e)
{
    int i = watch_tz_current_index();
    watch_tz_set_index((i + 1) % watch_tz_count()); /* -1 wraps to 0 */
    show_tz();
}

static void wifi_cb(lv_event_t *e)
{
    app_manager_launch("wifi");
}

static void poweroff_cb(lv_event_t *e)
{
    board_power_off();
}

static lv_obj_t *pill(lv_obj_t *parent, lv_color_t color, lv_event_cb_t cb, lv_event_code_t code)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X, 72);
    lv_obj_set_style_radius(btn, 36, 0);
    lv_obj_set_style_bg_color(btn, color, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, cb, code, NULL);
    lv_obj_t *label = lv_label_create(btn);
    lv_obj_set_style_text_font(label, watch_font(20), 0);
    lv_obj_center(label);
    return label;
}

static void create(lv_obj_t *screen)
{
    lv_obj_t *page = lv_obj_create(screen);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, lv_pct(100), lv_pct(100));
    lv_obj_set_flex_flow(page, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(page, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(page, WATCH_SAFE_PAD_Y - 14, 0);
    lv_obj_set_style_pad_bottom(page, WATCH_SAFE_PAD_Y + 20, 0);
    lv_obj_set_style_pad_row(page, 18, 0);
    lv_obj_set_scroll_dir(page, LV_DIR_VER);

    lv_obj_t *title = lv_label_create(page);
    lv_label_set_text(title, "Settings");
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_set_style_text_color(title, WATCH_COLOR_DIM, 0);

    lv_obj_t *caption = lv_label_create(page);
    lv_label_set_text(caption, "Brightness");
    lv_obj_set_style_text_font(caption, watch_font(20), 0);

    lv_obj_t *slider = lv_slider_create(page);
    lv_obj_set_size(slider, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X - 40, 28);
    lv_slider_set_range(slider, 10, 255);
    lv_slider_set_value(slider, watch_brightness_get(), LV_ANIM_OFF);
    lv_obj_set_style_bg_color(slider, WATCH_COLOR_SURFACE, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(slider, WATCH_COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider, WATCH_COLOR_TEXT, LV_PART_KNOB);
    lv_obj_set_style_margin_bottom(slider, 10, 0);
    /* Dragging the slider sideways is not a "back" swipe. */
    lv_obj_remove_flag(slider, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(slider, brightness_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(slider, brightness_cb, LV_EVENT_RELEASED, NULL);

    s_timeout_label = pill(page, WATCH_COLOR_SURFACE, timeout_cb, LV_EVENT_CLICKED);
    show_timeout();

    s_tz_label = pill(page, WATCH_COLOR_SURFACE, tz_cb, LV_EVENT_CLICKED);
    show_tz();

    lv_label_set_text(pill(page, WATCH_COLOR_SURFACE, wifi_cb, LV_EVENT_CLICKED), LV_SYMBOL_WIFI "  Wi-Fi");

    const board_power_status_t *power = watch_power_status();
    lv_obj_t *info = lv_label_create(page);
    lv_obj_set_style_text_font(info, watch_font(20), 0);
    lv_obj_set_style_text_color(info, WATCH_COLOR_DIM, 0);
    lv_obj_set_style_text_align(info, LV_TEXT_ALIGN_CENTER, 0);
    watch_wifi_status_t wifi;
    watch_wifi_get_status(&wifi);
    lv_label_set_text_fmt(info, "Version %s\nBattery %d%%  %d mV\nTouch %s\nWi-Fi %s", esp_app_get_description()->version,
                          power->percent, power->millivolts, board_touch_name(),
                          wifi.state == WATCH_WIFI_CONNECTED ? wifi.ip : "off");

    lv_label_set_text(pill(page, lv_color_hex(0xD93025), poweroff_cb, LV_EVENT_LONG_PRESSED), "Hold to power off");
}

static void destroy(void)
{
    s_timeout_label = NULL;
    s_tz_label = NULL;
}

const watch_app_t settings_app = {
    .id = "settings",
    .name = "Settings",
    .icon = LV_SYMBOL_SETTINGS,
    .create = create,
    .destroy = destroy,
};
