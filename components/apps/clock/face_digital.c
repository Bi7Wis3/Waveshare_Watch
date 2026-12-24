/* Digital face: date, large hours and minutes, seconds, battery. */
#include <stdio.h>
#include "clock_face.h"

static lv_obj_t *s_date, *s_time, *s_seconds, *s_battery;

static void create(lv_obj_t *parent)
{
    s_date = clock_label(parent, 36, WATCH_COLOR_DIM);
    lv_obj_align(s_date, LV_ALIGN_CENTER, 0, -128);
    s_time = clock_label(parent, 128, WATCH_COLOR_TEXT);
    lv_obj_align(s_time, LV_ALIGN_CENTER, 0, -14);
    s_seconds = clock_label(parent, 48, WATCH_COLOR_ACCENT);
    lv_obj_align(s_seconds, LV_ALIGN_CENTER, 0, 92);
    s_battery = clock_label(parent, 28, WATCH_COLOR_DIM);
    lv_obj_align(s_battery, LV_ALIGN_BOTTOM_MID, 0, -WATCH_SAFE_PAD_Y);
}

static void update(const struct tm *now, const board_power_status_t *power)
{
    char text[32];
    clock_format_date(text, sizeof(text), now);
    lv_label_set_text(s_date, text);
    lv_label_set_text_fmt(s_time, "%02d:%02d", now->tm_hour, now->tm_min);
    lv_label_set_text_fmt(s_seconds, "%02d", now->tm_sec);
    clock_format_battery(text, sizeof(text), power);
    lv_label_set_text(s_battery, text);
}

static void destroy(void)
{
    s_date = s_time = s_seconds = s_battery = NULL;
}

const clock_face_t face_digital = {"digital", "Digital", create, update, destroy};
