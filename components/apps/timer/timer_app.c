/* Countdown timer. The countdown itself lives in watch_core, so it rings whatever is on screen. */
#include <stdio.h>
#include "watch_core.h"

#define MAX_MINUTES 99

static lv_obj_t *s_time_label, *s_hint_label, *s_adjust_row;
static lv_obj_t *s_left_label, *s_right_label, *s_right_btn;
static lv_timer_t *s_timer;
static int64_t s_shown_s = -1;

static void show(bool force)
{
    watch_timer_state_t state = watch_timer_state();
    /* Round up, so the display reaches 00:00 exactly when the timer rings. */
    int64_t s = (watch_timer_remaining_ms() + 999) / 1000;
    if (force || s != s_shown_s) {
        s_shown_s = s;
        lv_label_set_text_fmt(s_time_label, "%02d:%02d", (int)(s / 60), (int)(s % 60));
    }
    if (!force) {
        /* The timer may have ended (or been dismissed) since the last look. */
        static watch_timer_state_t last;
        if (state == last) {
            return;
        }
        last = state;
    }
    bool idle = state == WATCH_TIMER_IDLE;
    lv_label_set_text(s_right_label, state == WATCH_TIMER_RUNNING ? "Pause" : idle ? "Start" : "Resume");
    lv_obj_set_style_bg_color(s_right_btn, state == WATCH_TIMER_RUNNING ? WATCH_COLOR_SURFACE : WATCH_COLOR_GOOD, 0);
    lv_label_set_text(s_left_label, "Reset");
    if (idle) {
        lv_obj_remove_flag(s_adjust_row, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_hint_label, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_adjust_row, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_hint_label, LV_OBJ_FLAG_HIDDEN);
        uint32_t length = watch_timer_length_s();
        lv_label_set_text_fmt(s_hint_label, "of %02d:%02d%s", (int)(length / 60), (int)(length % 60),
                              state == WATCH_TIMER_PAUSED ? ", paused" : "");
    }
}

static void timer_cb(lv_timer_t *timer)
{
    show(false);
}

static void right_cb(lv_event_t *e)
{
    if (watch_timer_state() == WATCH_TIMER_RUNNING) {
        watch_timer_pause();
    } else {
        watch_timer_start();
    }
    show(true);
}

static void left_cb(lv_event_t *e)
{
    watch_timer_cancel();
    show(true);
}

/* The button's user data is minutes to add (negative: take off) or, above 100, a length to set (100 + minutes). */
static void adjust_cb(lv_event_t *e)
{
    int value = (int)(intptr_t)lv_event_get_user_data(e);
    int minutes = value > 100 ? value - 100 : (int)(watch_timer_length_s() / 60) + value;
    minutes = minutes < 1 ? 1 : minutes > MAX_MINUTES ? MAX_MINUTES : minutes;
    watch_timer_set_length(minutes * 60);
    show(true);
}

static lv_obj_t *big_button(lv_obj_t *parent, int x, lv_event_cb_t cb, lv_obj_t **label)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, 160, 84);
    lv_obj_set_style_radius(btn, 42, 0);
    lv_obj_set_style_bg_color(btn, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, x, -(WATCH_SAFE_PAD_Y + 20));
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    *label = lv_label_create(btn);
    lv_obj_set_style_text_font(*label, watch_font(28), 0);
    lv_obj_center(*label);
    return btn;
}

static void small_button(lv_obj_t *parent, const char *text, int value)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, 62, 62);
    lv_obj_set_style_radius(btn, 31, 0);
    lv_obj_set_style_bg_color(btn, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_add_event_cb(btn, adjust_cb, LV_EVENT_CLICKED, (void *)(intptr_t)value);
    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, watch_font(20), 0);
    lv_obj_center(label);
}

static void create(lv_obj_t *screen)
{
    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "Timer");
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_set_style_text_color(title, WATCH_COLOR_DIM, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y - 14);

    s_time_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s_time_label, watch_font(104), 0);
    lv_obj_align(s_time_label, LV_ALIGN_CENTER, 0, -90);

    s_hint_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s_hint_label, watch_font(28), 0);
    lv_obj_set_style_text_color(s_hint_label, WATCH_COLOR_DIM, 0);
    lv_obj_align(s_hint_label, LV_ALIGN_CENTER, 0, 20);

    s_adjust_row = lv_obj_create(screen);
    lv_obj_remove_style_all(s_adjust_row);
    lv_obj_set_size(s_adjust_row, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X, 62);
    lv_obj_set_flex_flow(s_adjust_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_adjust_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_align(s_adjust_row, LV_ALIGN_CENTER, 0, 20);
    small_button(s_adjust_row, LV_SYMBOL_MINUS, -1);
    small_button(s_adjust_row, "1", 101);
    small_button(s_adjust_row, "5", 105);
    small_button(s_adjust_row, "10", 110);
    small_button(s_adjust_row, LV_SYMBOL_PLUS, 1);

    big_button(screen, -90, left_cb, &s_left_label);
    s_right_btn = big_button(screen, 90, right_cb, &s_right_label);

    s_timer = lv_timer_create(timer_cb, 100, NULL);
    show(true);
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
    show(true);
    lv_timer_resume(s_timer);
}

const watch_app_t timer_app = {
    .id = "timer",
    .name = "Timer",
    .icon = LV_SYMBOL_REFRESH,
    .create = create,
    .destroy = destroy,
    .pause = pause,
    .resume = resume,
};
