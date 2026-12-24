/* Stack face: hours above minutes in very large digits. */
#include <stdio.h>
#include "clock_face.h"

static lv_obj_t *s_date, *s_hours, *s_minutes, *s_battery;

static void create(lv_obj_t *parent)
{
    s_date = clock_label(parent, 28, WATCH_COLOR_DIM);
    lv_obj_align(s_date, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y - 14);
    s_hours = clock_label(parent, 190, WATCH_COLOR_ACCENT);
    lv_obj_align(s_hours, LV_ALIGN_CENTER, 0, -84);
    s_minutes = clock_label(parent, 190, WATCH_COLOR_TEXT);
    lv_obj_align(s_minutes, LV_ALIGN_CENTER, 0, 84);
    s_battery = clock_label(parent, 28, WATCH_COLOR_DIM);
    lv_obj_align(s_battery, LV_ALIGN_BOTTOM_MID, 0, -(WATCH_SAFE_PAD_Y - 14));
}

static void update(const struct tm *now, const board_power_status_t *power)
{
    char text[32];
    clock_format_date(text, sizeof(text), now);
    lv_label_set_text(s_date, text);
    lv_label_set_text_fmt(s_hours, "%02d", now->tm_hour);
    lv_label_set_text_fmt(s_minutes, "%02d", now->tm_min);
    clock_format_battery(text, sizeof(text), power);
    lv_label_set_text(s_battery, text);
}

static void destroy(void)
{
    s_date = s_hours = s_minutes = s_battery = NULL;
}

const clock_face_t face_stack = {"stack", "Stack", create, update, destroy};
