/*
 * The countdown timer, the alarms and the full-screen alert they raise.
 * They live here, not in their apps, so they keep counting while another app is open, the screen is dark
 * or the processor sleeps. Everything runs in the LVGL task.
 */
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"
#include "watch_core.h"

#define VIBRATE_FOR_MS 60000
#define BUZZ_ON_MS 400
#define BUZZ_OFF_MS 600

/* ---- Countdown timer --------------------------------------------------- */

static watch_timer_state_t s_timer_state;
static int64_t s_timer_end_us;     /* running: when it ends */
static int64_t s_timer_left_us;    /* paused: what is left */
static uint32_t s_timer_length_s;

watch_timer_state_t watch_timer_state(void)
{
    return s_timer_state;
}

uint32_t watch_timer_length_s(void)
{
    return s_timer_length_s;
}

void watch_timer_set_length(uint32_t seconds)
{
    s_timer_length_s = seconds;
    settings_set_int("timer_len", seconds);
}

int64_t watch_timer_remaining_ms(void)
{
    switch (s_timer_state) {
    case WATCH_TIMER_RUNNING: {
        int64_t left = s_timer_end_us - esp_timer_get_time();
        return left > 0 ? left / 1000 : 0;
    }
    case WATCH_TIMER_PAUSED:
        return s_timer_left_us / 1000;
    default:
        return (int64_t)s_timer_length_s * 1000;
    }
}

void watch_timer_start(void)
{
    if (s_timer_state == WATCH_TIMER_IDLE) {
        s_timer_left_us = (int64_t)s_timer_length_s * 1000000;
    }
    if (s_timer_state != WATCH_TIMER_RUNNING && s_timer_left_us > 0) {
        s_timer_end_us = esp_timer_get_time() + s_timer_left_us;
        s_timer_state = WATCH_TIMER_RUNNING;
    }
}

void watch_timer_pause(void)
{
    if (s_timer_state == WATCH_TIMER_RUNNING) {
        s_timer_left_us = s_timer_end_us - esp_timer_get_time();
        s_timer_state = WATCH_TIMER_PAUSED;
    }
}

void watch_timer_cancel(void)
{
    s_timer_state = WATCH_TIMER_IDLE;
}

/* ---- Alarms ------------------------------------------------------------ */

static watch_alarm_t s_alarms[WATCH_ALARM_COUNT];
static time_t s_alarm_next[WATCH_ALARM_COUNT]; /* 0 = not scheduled */

/* The next moment after `now` at which the alarm rings. */
static time_t next_ring(const watch_alarm_t *alarm, time_t now)
{
    if (!alarm->enabled) {
        return 0;
    }
    struct tm local;
    localtime_r(&now, &local);
    for (int ahead = 0; ahead <= 7; ahead++) {
        struct tm t = local;
        t.tm_mday += ahead;
        t.tm_hour = alarm->hour;
        t.tm_min = alarm->minute;
        t.tm_sec = 0;
        t.tm_isdst = -1;
        time_t at = mktime(&t); /* also works out the weekday and summer time */
        if (at > now && (alarm->days == 0 || (alarm->days & (1 << t.tm_wday)))) {
            return at;
        }
    }
    return 0;
}

static void schedule_all(void)
{
    time_t now = time(NULL);
    for (int i = 0; i < WATCH_ALARM_COUNT; i++) {
        s_alarm_next[i] = next_ring(&s_alarms[i], now);
    }
}

void watch_alerts_time_changed(void)
{
    schedule_all();
}

watch_alarm_t watch_alarm_get(int index)
{
    return s_alarms[index];
}

static void alarm_key(char key[12], int index)
{
    snprintf(key, 12, "alarm%d", index);
}

void watch_alarm_set(int index, const watch_alarm_t *alarm)
{
    s_alarms[index] = *alarm;
    char key[12];
    alarm_key(key, index);
    settings_set_int(key, alarm->enabled << 24 | alarm->days << 16 | alarm->hour << 8 | alarm->minute);
    s_alarm_next[index] = next_ring(alarm, time(NULL));
}

/* ---- The alert --------------------------------------------------------- */

static lv_obj_t *s_alert;
static lv_timer_t *s_buzz_timer;
static int64_t s_alert_since_us;
static bool s_buzz_on;

static void buzz_stop(void)
{
    if (s_buzz_timer) {
        lv_timer_delete(s_buzz_timer);
        s_buzz_timer = NULL;
    }
    s_buzz_on = false;
    board_vibrate(false);
}

static void buzz_cb(lv_timer_t *timer)
{
    if (esp_timer_get_time() - s_alert_since_us > VIBRATE_FOR_MS * 1000LL) {
        buzz_stop(); /* nobody is there; the alert stays up for when they look */
        return;
    }
    s_buzz_on = !s_buzz_on;
    board_vibrate(s_buzz_on);
    lv_timer_set_period(timer, s_buzz_on ? BUZZ_ON_MS : BUZZ_OFF_MS);
    lv_display_trigger_activity(NULL); /* keep the screen lit while it buzzes */
}

bool watch_alert_active(void)
{
    return s_alert != NULL;
}

void watch_alert_dismiss(void)
{
    buzz_stop();
    if (s_alert) {
        lv_obj_delete(s_alert);
        s_alert = NULL;
    }
}

static void dismiss_cb(lv_event_t *e)
{
    watch_alert_dismiss();
}

void watch_alert_show(const char *icon, const char *title, const char *text)
{
    watch_alert_dismiss();
    watch_screen_on();

    /* On the top layer, so it covers whichever app is open and survives app changes. */
    s_alert = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_alert);
    lv_obj_set_size(s_alert, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_alert, WATCH_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(s_alert, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(s_alert, WATCH_COLOR_TEXT, 0);
    lv_obj_add_flag(s_alert, LV_OBJ_FLAG_CLICKABLE); /* swallow touches meant for the app underneath */

    lv_obj_t *icon_label = lv_label_create(s_alert);
    lv_label_set_text(icon_label, icon);
    lv_obj_set_style_text_font(icon_label, watch_font(28), 0);
    lv_obj_set_style_text_color(icon_label, WATCH_COLOR_ACCENT, 0);
    lv_obj_align(icon_label, LV_ALIGN_CENTER, 0, -150);

    lv_obj_t *title_label = lv_label_create(s_alert);
    lv_label_set_text(title_label, title);
    lv_obj_set_style_text_font(title_label, watch_font(64), 0);
    lv_obj_align(title_label, LV_ALIGN_CENTER, 0, -80);

    lv_obj_t *text_label = lv_label_create(s_alert);
    lv_label_set_text(text_label, text);
    lv_obj_set_style_text_font(text_label, watch_font(28), 0);
    lv_obj_set_style_text_color(text_label, WATCH_COLOR_DIM, 0);
    lv_obj_align(text_label, LV_ALIGN_CENTER, 0, -10);

    lv_obj_t *btn = lv_button_create(s_alert);
    lv_obj_set_size(btn, 260, 96);
    lv_obj_set_style_radius(btn, 48, 0);
    lv_obj_set_style_bg_color(btn, WATCH_COLOR_ACCENT, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -(WATCH_SAFE_PAD_Y + 20));
    lv_obj_add_event_cb(btn, dismiss_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *btn_label = lv_label_create(btn);
    lv_label_set_text(btn_label, "Dismiss");
    lv_obj_set_style_text_font(btn_label, watch_font(28), 0);
    lv_obj_set_style_text_color(btn_label, lv_color_black(), 0);
    lv_obj_center(btn_label);

    s_alert_since_us = esp_timer_get_time();
    s_buzz_on = true;
    board_vibrate(true);
    s_buzz_timer = lv_timer_create(buzz_cb, BUZZ_ON_MS, NULL);
}

/* ---- Checking ---------------------------------------------------------- */

void watch_alerts_poll(void)
{
    if (s_timer_state == WATCH_TIMER_RUNNING && esp_timer_get_time() >= s_timer_end_us) {
        s_timer_state = WATCH_TIMER_IDLE;
        char text[32];
        uint32_t s = s_timer_length_s;
        if (s % 60) {
            snprintf(text, sizeof(text), "%u min %u s are over", (unsigned)(s / 60), (unsigned)(s % 60));
        } else {
            snprintf(text, sizeof(text), "%u min are over", (unsigned)(s / 60));
        }
        watch_alert_show(LV_SYMBOL_BELL, "Timer", text);
    }

    time_t now = time(NULL);
    for (int i = 0; i < WATCH_ALARM_COUNT; i++) {
        if (s_alarm_next[i] && now >= s_alarm_next[i]) {
            char text[8];
            snprintf(text, sizeof(text), "%02u:%02u", s_alarms[i].hour, s_alarms[i].minute);
            if (s_alarms[i].days == 0) {
                /* Rings once: switch it off. */
                watch_alarm_t once = s_alarms[i];
                once.enabled = false;
                watch_alarm_set(i, &once);
            } else {
                s_alarm_next[i] = next_ring(&s_alarms[i], now);
            }
            watch_alert_show(LV_SYMBOL_BELL, text, "Alarm");
        }
    }
}

int64_t watch_alerts_next_due_ms(void)
{
    int64_t due = INT64_MAX;
    if (s_timer_state == WATCH_TIMER_RUNNING) {
        due = (s_timer_end_us - esp_timer_get_time()) / 1000;
    }
    time_t now = time(NULL);
    for (int i = 0; i < WATCH_ALARM_COUNT; i++) {
        if (s_alarm_next[i]) {
            int64_t ms = (int64_t)(s_alarm_next[i] - now) * 1000;
            if (ms < due) {
                due = ms;
            }
        }
    }
    return due < 0 ? 0 : due;
}

void watch_alerts_init(void)
{
    s_timer_length_s = settings_get_int("timer_len", 300);
    for (int i = 0; i < WATCH_ALARM_COUNT; i++) {
        char key[12];
        alarm_key(key, i);
        /* Unset alarms start as 07:00, off, every day. */
        int32_t v = settings_get_int(key, 0x7F << 16 | 7 << 8);
        s_alarms[i] = (watch_alarm_t){
            .enabled = (v >> 24) & 1, .days = (v >> 16) & 0x7F, .hour = (v >> 8) & 0xFF, .minute = v & 0xFF};
    }
    schedule_all();
}
