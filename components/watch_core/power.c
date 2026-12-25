/*
 * Screen sleep, processor sleep, the two side buttons and the cached battery status.
 * Everything here runs in the LVGL task.
 *
 * On battery the processor sleeps whenever the screen is dark. A touch or a button wakes it; so does a
 * timer, once a minute at most, to look at the battery and the USB cable. On USB power it stays awake, so
 * the console keeps working (sleep drops the USB connection).
 */
#include "esp_log.h"
#include "esp_timer.h"
#include "watch_core.h"

#define TICK_MS 30
#define BATTERY_POLL_MS 5000
#define DEFAULT_BRIGHTNESS 200
#define DEFAULT_TIMEOUT_S 15
#define SLEEP_SETTLE_US 500000 /* dark this long before sleeping, so the last frame and logs are out */
#define SLEEP_MAX_MS 60000
#define SLEEP_MIN_MS 100

static const char *TAG = "power";

static board_power_status_t s_status = {.percent = -1, .millivolts = -1};
static bool s_screen_on;
static uint8_t s_brightness = DEFAULT_BRIGHTNESS;
static int s_timeout_s = DEFAULT_TIMEOUT_S;
static bool s_button_was_down[BOARD_BUTTON_COUNT];
static int64_t s_dark_since_us;
static uint32_t s_forced_sleep_ms;
static watch_sleep_stats_t s_sleep;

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
    s_dark_since_us = esp_timer_get_time();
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
    if (watch_alert_active()) {
        watch_alert_dismiss();
        return;
    }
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

const watch_sleep_stats_t *watch_sleep_stats(void)
{
    return &s_sleep;
}

void watch_sleep_test(uint32_t ms)
{
    s_forced_sleep_ms = ms;
    watch_screen_off();
}

/* Lights the screen for a finger that is (or just was) on it, without pressing what is under the finger. */
static void wake_by_touch(void)
{
    watch_screen_on();
    lv_indev_t *touch = board_touch_indev();
    if (touch) {
        /* The touch chip signalled while the processor slept, so ask it now instead of waiting for a signal. */
        lv_indev_read(touch);
        if (lv_indev_get_state(touch) == LV_INDEV_STATE_PRESSED) {
            lv_indev_wait_release(touch);
        }
    }
}

static void sleep_if_idle(void)
{
    bool forced = s_forced_sleep_ms > 0;
    if (s_screen_on || (s_status.usb_power && !forced)) {
        return;
    }
    if (watch_bt_radio_busy() && !forced) {
        return; /* sleep would break the Bluetooth link */
    }
    if (watch_sip_busy() && !forced) {
        return; /* asleep, the phone cannot ring */
    }
    if (esp_timer_get_time() - s_dark_since_us < SLEEP_SETTLE_US) {
        return;
    }
    for (int b = 0; b < BOARD_BUTTON_COUNT; b++) {
        if (board_button_pressed(b)) {
            return;
        }
    }
    /* Wake in time for the next alarm or the end of the countdown. */
    int64_t due_ms = watch_alerts_next_due_ms();
    if (due_ms < SLEEP_MIN_MS) {
        return;
    }
    uint32_t ms = forced ? s_forced_sleep_ms : SLEEP_MAX_MS;
    if (due_ms < ms) {
        ms = due_ms;
    }
    s_forced_sleep_ms = 0;

    int64_t before = esp_timer_get_time();
    board_wake_t wake = board_light_sleep(ms);
    s_sleep.count++;
    s_sleep.last_wake = wake;
    s_sleep.total_ms += (esp_timer_get_time() - before) / 1000;

    board_power_get_status(&s_status);
    if (wake == BOARD_WAKE_TOUCH) {
        wake_by_touch();
    } else if (wake == BOARD_WAKE_BUTTON) {
        /* The press that woke the watch only lights the screen. */
        for (int b = 0; b < BOARD_BUTTON_COUNT; b++) {
            s_button_was_down[b] = board_button_pressed(b);
        }
        watch_screen_on();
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

    watch_alerts_poll();

    uint32_t idle_ms = lv_display_get_inactive_time(NULL);
    if (s_screen_on) {
        if (s_timeout_s > 0 && idle_ms > (uint32_t)s_timeout_s * 1000) {
            watch_screen_off();
        }
    } else if (idle_ms < 2 * TICK_MS) {
        wake_by_touch();
    } else {
        sleep_if_idle();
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
    watch_alerts_init();
    lv_timer_create(tick_cb, TICK_MS, NULL);
    lv_timer_create(battery_cb, BATTERY_POLL_MS, NULL);
}
