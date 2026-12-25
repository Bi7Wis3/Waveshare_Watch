/* Quick settings: pulled down from the top of the screen. Swipe up, or press a button, to put it away.
   Tap a switch to flip it; hold Wi-Fi or Bluetooth to open its page. */
#include <stdio.h>
#include <time.h>
#include "watch_core.h"

#define TILE_W 108
#define TILE_H 104
#define TILE_GAP 12
#define COLS 3
#define TILES_Y 84
#define STAY_ON_KEY "timeout_prev" /* the timeout to go back to when "Stay on" is switched off */
#define DEFAULT_TIMEOUT_S 15

typedef struct {
    const char *icon;
    const char *name;
    bool (*is_on)(void); /* NULL: a shortcut, never lit */
    const char *page;    /* the app a long press opens, or NULL */
    void (*tap)(void);
} tile_t;

static bool wifi_on(void)
{
    return watch_wifi_is_enabled();
}

static void wifi_tap(void)
{
    watch_wifi_set_enabled(!watch_wifi_is_enabled());
}

static bool bt_on(void)
{
    return watch_bt_is_enabled();
}

static void bt_tap(void)
{
    watch_bt_set_enabled(!watch_bt_is_enabled());
}

static bool stay_on(void)
{
    return watch_screen_timeout_get() <= 0;
}

static void stay_tap(void)
{
    if (stay_on()) {
        watch_screen_timeout_set(settings_get_int(STAY_ON_KEY, DEFAULT_TIMEOUT_S), true);
    } else {
        settings_set_int(STAY_ON_KEY, watch_screen_timeout_get());
        watch_screen_timeout_set(0, true);
    }
}

static void torch_tap(void)
{
    app_manager_launch("flashlight");
}

/* The panel is built again in the new colours; the app under it follows when it comes back. */
static void theme_tap(void)
{
    watch_theme_set((watch_theme_get() + 1) % watch_theme_count());
    app_manager_reload();
}

static void settings_tap(void)
{
    app_manager_launch("settings");
}

static const tile_t TILES[] = {
    {LV_SYMBOL_WIFI, "Wi-Fi", wifi_on, "wifi", wifi_tap},
    {LV_SYMBOL_BLUETOOTH, "Bluetooth", bt_on, "bluetooth", bt_tap},
    {LV_SYMBOL_EYE_OPEN, "Stay on", stay_on, NULL, stay_tap},
    {LV_SYMBOL_CHARGE, "Light", NULL, NULL, torch_tap},
    {LV_SYMBOL_TINT, "Theme", NULL, NULL, theme_tap},
    {LV_SYMBOL_SETTINGS, "Settings", NULL, NULL, settings_tap},
};
#define TILE_COUNT ((int)(sizeof(TILES) / sizeof(TILES[0])))

static lv_obj_t *s_tile[TILE_COUNT];
static lv_obj_t *s_top_label, *s_status_label;
static lv_timer_t *s_timer;

static void show_tiles(void)
{
    for (int i = 0; i < TILE_COUNT; i++) {
        bool on = TILES[i].is_on && TILES[i].is_on();
        lv_obj_set_style_bg_color(s_tile[i], on ? WATCH_COLOR_ACCENT : WATCH_COLOR_SURFACE, 0);
        lv_obj_set_style_text_color(s_tile[i], on ? lv_color_black() : WATCH_COLOR_TEXT, 0);
    }
}

static void show_status(void)
{
    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    char date[24];
    strftime(date, sizeof(date), "%a %e %b", &local);
    const board_power_status_t *power = watch_power_status();
    if (power->percent >= 0) {
        lv_label_set_text_fmt(s_top_label, "%s    %s %d%%", date,
                              power->charging ? LV_SYMBOL_CHARGE : LV_SYMBOL_BATTERY_FULL, power->percent);
    } else {
        lv_label_set_text(s_top_label, date);
    }

    watch_wifi_status_t wifi;
    watch_wifi_get_status(&wifi);
    const char *bt = !watch_bt_is_enabled() ? "" : watch_bt_is_connected() ? "Bluetooth connected" : "Bluetooth on";
    char line[80];
    switch (wifi.state) {
    case WATCH_WIFI_CONNECTED:
        snprintf(line, sizeof(line), "%s  %s", wifi.ssid, wifi.ip);
        break;
    case WATCH_WIFI_CONNECTING:
        snprintf(line, sizeof(line), "Wi-Fi connecting...");
        break;
    case WATCH_WIFI_FAILED:
        snprintf(line, sizeof(line), "Wi-Fi could not connect");
        break;
    case WATCH_WIFI_IDLE:
        snprintf(line, sizeof(line), "Wi-Fi on, no network chosen");
        break;
    default:
        line[0] = 0;
        break;
    }
    lv_label_set_text_fmt(s_status_label, "%s%s%s", line, line[0] && bt[0] ? "\n" : "", bt);
}

static void timer_cb(lv_timer_t *timer)
{
    show_tiles();
    show_status();
}

static void tile_cb(lv_event_t *e)
{
    const tile_t *tile = lv_event_get_user_data(e);
    tile->tap();
    if (s_timer) { /* still here: a shortcut may have opened another app */
        show_tiles();
        show_status();
    }
}

/* A long press on a switch opens its page. */
static void tile_long_cb(lv_event_t *e)
{
    const tile_t *tile = lv_event_get_user_data(e);
    if (tile->page && app_manager_launch(tile->page)) {
        lv_indev_t *indev = lv_indev_active();
        if (indev) {
            lv_indev_wait_release(indev); /* the finger is still down: it must not press the new page */
        }
    }
}

static void brightness_cb(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    watch_brightness_set(lv_slider_get_value(slider), lv_event_get_code(e) == LV_EVENT_RELEASED);
}

static void create(lv_obj_t *screen)
{
    s_top_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s_top_label, watch_font(20), 0);
    lv_obj_set_style_text_color(s_top_label, WATCH_COLOR_DIM, 0);
    lv_obj_align(s_top_label, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y - 8);

    int left = (BOARD_LCD_H_RES - COLS * TILE_W - (COLS - 1) * TILE_GAP) / 2;
    for (int i = 0; i < TILE_COUNT; i++) {
        lv_obj_t *tile = s_tile[i] = lv_button_create(screen);
        lv_obj_set_size(tile, TILE_W, TILE_H);
        lv_obj_set_pos(tile, left + (i % COLS) * (TILE_W + TILE_GAP), TILES_Y + (i / COLS) * (TILE_H + TILE_GAP));
        lv_obj_set_style_radius(tile, 30, 0);
        lv_obj_set_style_shadow_width(tile, 0, 0);
        lv_obj_set_style_pad_all(tile, 0, 0);
        /* Not CLICKED: that also comes when a long press ends. */
        lv_obj_add_event_cb(tile, tile_cb, LV_EVENT_SHORT_CLICKED, (void *)&TILES[i]);
        lv_obj_add_event_cb(tile, tile_long_cb, LV_EVENT_LONG_PRESSED, (void *)&TILES[i]);

        lv_obj_t *icon = lv_label_create(tile);
        lv_label_set_text(icon, TILES[i].icon);
        lv_obj_set_style_text_font(icon, watch_font(28), 0);
        lv_obj_align(icon, LV_ALIGN_CENTER, 0, -14);

        lv_obj_t *name = lv_label_create(tile);
        lv_label_set_text(name, TILES[i].name);
        lv_obj_set_style_text_font(name, watch_font(14), 0);
        lv_obj_align(name, LV_ALIGN_CENTER, 0, 26);
    }

    int y = TILES_Y + 2 * (TILE_H + TILE_GAP) + 18;
    lv_obj_t *slider = lv_slider_create(screen);
    lv_obj_set_size(slider, 300, 30);
    lv_obj_align(slider, LV_ALIGN_TOP_MID, 0, y);
    lv_slider_set_range(slider, 10, 255);
    lv_slider_set_value(slider, watch_brightness_get(), LV_ANIM_OFF);
    lv_obj_set_style_bg_color(slider, WATCH_COLOR_SURFACE, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(slider, WATCH_COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider, WATCH_COLOR_TEXT, LV_PART_KNOB);
    /* Dragging the slider sideways is not a swipe to the next app. */
    lv_obj_remove_flag(slider, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(slider, brightness_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(slider, brightness_cb, LV_EVENT_RELEASED, NULL);

    s_status_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s_status_label, watch_font(14), 0);
    lv_obj_set_style_text_color(s_status_label, WATCH_COLOR_DIM, 0);
    lv_obj_set_style_text_align(s_status_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_status_label, LV_ALIGN_TOP_MID, 0, y + 50);

    /* A handle, to show the panel is pushed back up. */
    lv_obj_t *handle = lv_obj_create(screen);
    lv_obj_remove_style_all(handle);
    lv_obj_set_size(handle, 64, 6);
    lv_obj_set_style_radius(handle, 3, 0);
    lv_obj_set_style_bg_color(handle, WATCH_COLOR_DIM, 0);
    lv_obj_set_style_bg_opa(handle, LV_OPA_COVER, 0);
    lv_obj_align(handle, LV_ALIGN_BOTTOM_MID, 0, -22);

    s_timer = lv_timer_create(timer_cb, 1000, NULL);
    show_tiles();
    show_status();
}

static void destroy(void)
{
    lv_timer_delete(s_timer);
    s_timer = NULL;
    s_top_label = s_status_label = NULL;
    for (int i = 0; i < TILE_COUNT; i++) {
        s_tile[i] = NULL;
    }
}

static void pause(void)
{
    lv_timer_pause(s_timer);
}

static void resume(void)
{
    show_tiles();
    show_status();
    lv_timer_resume(s_timer);
}

const watch_app_t panel_app = {
    .id = "panel",
    .name = "Quick settings",
    .hidden = true,
    .create = create,
    .destroy = destroy,
    .pause = pause,
    .resume = resume,
};
