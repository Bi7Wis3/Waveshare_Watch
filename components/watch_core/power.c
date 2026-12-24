/* Screen sleep, the two side buttons and the cached battery status. Everything here runs in the LVGL task. */
#include "esp_log.h"
#include "watch_core.h"

#define TICK_MS 30
#define BATTERY_POLL_MS 5000
#define DEFAULT_BRIGHTNESS 200
#define DEFAULT_TIMEOUT_S 15

static const char *TAG = "power";

static board_power_status_t s_status = {.percent = -1, .millivolts = -1};
static bool s_screen_on;
static uint8_t s_brightness = DEFAULT_BRIGHTNESS;
static int s_timeout_s = DEFAULT_TIMEOUT_S;
static bool s_button_was_down[BOARD_BUTTON_COUNT];

const board_power_status_t *watch_power_status(void)
{
    return &s_status;
}

bool watch_screen_is_on(void)
{
    return s_screen_on;
}

void watch_screen_on(void)
{
    lv_display_trigger_activity(NULL);
    if (s_screen_on) {
        return;
    }
    s_screen_on = true;
    const watch_app_t *app = app_manager_current();
    if (app && app->resume) {
        app->resume();
    }
    board_display_power(true);
    board_display_set_brightness(s_brightness);
}

void watch_screen_off(void)
{
    if (!s_screen_on) {
        return;
    }
    s_screen_on = false;
    board_display_set_brightness(0);
    board_display_power(false);
    const watch_app_t *app = app_manager_current();
    if (app && app->pause) {
        app->pause();
    }
}

uint8_t watch_brightness_get(void)
{
    return s_brightness;
}

void watch_brightness_set(uint8_t level, bool save)
{
    if (level < 10) {
        level = 10; /* never so dark that the settings cannot be found again */
    }
    s_brightness = level;
    if (s_screen_on) {
        board_display_set_brightness(level);
    }
    if (save) {
        settings_set_int("brightness", level);
    }
}

int watch_screen_timeout_get(void)
{
    return s_timeout_s;
}

void watch_screen_timeout_set(int seconds, bool save)
{
    s_timeout_s = seconds;
    if (save) {
        settings_set_int("timeout", seconds);
    }
}

/* PWR: back to the clock, or screen off when already there. BOOT: app list, or back to the clock. */
void watch_power_button(board_button_t button)
{
    if (!s_screen_on) {
        watch_screen_on();
        return;
    }
    lv_display_trigger_activity(NULL);
    const watch_app_t *app = app_manager_current();
    if (app && app->on_button && app->on_button(button)) {
        return;
    }
    if (!app_manager_is_home()) {
        app_manager_home();
    } else if (button == BOARD_BUTTON_PWR) {
        watch_screen_off();
    } else {
        app_manager_launch("launcher");
    }
}

static void tick_cb(lv_timer_t *timer)
{
    for (int b = 0; b < BOARD_BUTTON_COUNT; b++) {
        bool down = board_button_pressed(b);
        if (down && !s_button_was_down[b]) {
            watch_power_button(b);
        }
        s_button_was_down[b] = down;
    }

    uint32_t idle_ms = lv_display_get_inactive_time(NULL);
    if (s_screen_on) {
        if (s_timeout_s > 0 && idle_ms > (uint32_t)s_timeout_s * 1000) {
            watch_screen_off();
        }
    } else if (idle_ms < 2 * TICK_MS) {
        /* A touch on the dark screen wakes it, but must not press whatever is under the finger. */
        watch_screen_on();
        lv_indev_t *touch = board_touch_indev();
        if (touch) {
            lv_indev_wait_release(touch);
        }
    }
}

static void battery_cb(lv_timer_t *timer)
{
    if (board_power_get_status(&s_status) != ESP_OK) {
        ESP_LOGW(TAG, "power chip did not answer");
    }
}

void watch_power_init(void)
{
    s_brightness = settings_get_int("brightness", DEFAULT_BRIGHTNESS);
    s_timeout_s = settings_get_int("timeout", DEFAULT_TIMEOUT_S);
    /* A button still held from switching on is not a new press. */
    for (int b = 0; b < BOARD_BUTTON_COUNT; b++) {
        s_button_was_down[b] = board_button_pressed(b);
    }
    board_power_get_status(&s_status);
    lv_timer_create(tick_cb, TICK_MS, NULL);
    lv_timer_create(battery_cb, BATTERY_POLL_MS, NULL);
}
