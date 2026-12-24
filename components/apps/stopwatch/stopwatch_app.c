/* Stopwatch with laps. It keeps running while another app is open or the screen is dark. */
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"
#include "watch_core.h"

#define MAX_LAPS 3
#define DIGITS 8 /* MM:SS.cc */
#define TEXT_LEN 16

static bool s_running;
static int64_t s_started_us; /* when the current run began */
static int64_t s_banked_us;  /* time from earlier runs */
static int64_t s_laps[MAX_LAPS];
static int s_lap_total;

static lv_obj_t *s_digit[DIGITS];
static lv_obj_t *s_lap_label, *s_left_label, *s_right_label, *s_right_btn;
static lv_timer_t *s_timer;

static int64_t elapsed_us(void)
{
    return s_banked_us + (s_running ? esp_timer_get_time() - s_started_us : 0);
}

static void format(char out[TEXT_LEN], int64_t us)
{
    int64_t cs = us / 10000;
    snprintf(out, TEXT_LEN, "%02u:%02u.%02u", (unsigned)((cs / 6000) % 100), (unsigned)((cs / 100) % 60),
             (unsigned)(cs % 100));
}

static void show_time(void)
{
    char text[TEXT_LEN];
    format(text, elapsed_us());
    for (int i = 0; i < DIGITS; i++) {
        const char one[2] = {text[i], 0};
        if (lv_label_get_text(s_digit[i])[0] != text[i]) {
            lv_label_set_text(s_digit[i], one);
        }
    }
}

static void show_controls(void)
{
    lv_label_set_text(s_right_label, s_running ? "Stop" : "Start");
    lv_obj_set_style_bg_color(s_right_btn, s_running ? lv_color_hex(0xD93025) : WATCH_COLOR_GOOD, 0);
    lv_label_set_text(s_left_label, s_running ? "Lap" : "Reset");

    char text[96] = "";
    int shown = s_lap_total < MAX_LAPS ? s_lap_total : MAX_LAPS;
    for (int i = 0; i < shown; i++) {
        char lap[TEXT_LEN];
        format(lap, s_laps[i]);
        size_t used = strlen(text);
        snprintf(text + used, sizeof(text) - used, "%sLap %d   %s", i ? "\n" : "", s_lap_total - i, lap);
    }
    lv_label_set_text(s_lap_label, text);
}

static void timer_cb(lv_timer_t *timer)
{
    show_time();
}

static void right_cb(lv_event_t *e)
{
    if (s_running) {
        s_banked_us = elapsed_us();
        s_running = false;
        lv_timer_pause(s_timer);
    } else {
        s_started_us = esp_timer_get_time();
        s_running = true;
        lv_timer_resume(s_timer);
    }
    show_time();
    show_controls();
}

static void left_cb(lv_event_t *e)
{
    if (s_running) {
        for (int i = MAX_LAPS - 1; i > 0; i--) {
            s_laps[i] = s_laps[i - 1];
        }
        s_laps[0] = elapsed_us();
        s_lap_total++;
    } else {
        s_banked_us = 0;
        s_lap_total = 0;
    }
    show_time();
    show_controls();
}

static lv_obj_t *button(lv_obj_t *parent, lv_align_t align, int x, lv_event_cb_t cb, lv_obj_t **label)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, 160, 84);
    lv_obj_set_style_radius(btn, 42, 0);
    lv_obj_set_style_bg_color(btn, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_align(btn, align, x, -(WATCH_SAFE_PAD_Y + 20));
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    *label = lv_label_create(btn);
    lv_obj_set_style_text_font(*label, watch_font(28), 0);
    lv_obj_center(*label);
    return btn;
}

static void create(lv_obj_t *screen)
{
    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "Stopwatch");
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_set_style_text_color(title, WATCH_COLOR_DIM, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y - 14);

    /* One fixed-width cell per character, so the digits do not jump sideways while counting. */
    lv_obj_t *row = lv_obj_create(screen);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_align(row, LV_ALIGN_CENTER, 0, -90);
    for (int i = 0; i < DIGITS; i++) {
        bool separator = i == 2 || i == 5;
        s_digit[i] = lv_label_create(row);
        lv_obj_set_width(s_digit[i], separator ? 24 : 52);
        lv_obj_set_style_text_align(s_digit[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(s_digit[i], watch_font(80), 0);
        lv_obj_set_style_text_color(s_digit[i], i > 5 ? WATCH_COLOR_ACCENT : WATCH_COLOR_TEXT, 0);
        lv_label_set_text(s_digit[i], "");
    }

    s_lap_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s_lap_label, watch_font(28), 0);
    lv_obj_set_style_text_color(s_lap_label, WATCH_COLOR_DIM, 0);
    lv_obj_set_style_text_align(s_lap_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_lap_label, LV_ALIGN_CENTER, 0, 30);

    button(screen, LV_ALIGN_BOTTOM_MID, -90, left_cb, &s_left_label);
    s_right_btn = button(screen, LV_ALIGN_BOTTOM_MID, 90, right_cb, &s_right_label);

    s_timer = lv_timer_create(timer_cb, 40, NULL);
    if (!s_running) {
        lv_timer_pause(s_timer);
    }
    show_time();
    show_controls();
}

static void destroy(void)
{
    lv_timer_delete(s_timer);
    s_timer = NULL;
}

static void pause(void)
{
    lv_timer_pause(s_timer);
}

static void resume(void)
{
    show_time();
    if (s_running) {
        lv_timer_resume(s_timer);
    }
}

const watch_app_t stopwatch_app = {
    .id = "stopwatch",
    .name = "Stopwatch",
    .icon = LV_SYMBOL_LOOP,
    .create = create,
    .destroy = destroy,
    .pause = pause,
    .resume = resume,
};
