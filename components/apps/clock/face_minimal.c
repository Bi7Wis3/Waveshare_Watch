/* Minimal face: just the hours and minutes, centred and large, with a thin minute ring. */
#include <stdio.h>
#include "clock_face.h"

static lv_obj_t *s_arc, *s_time, *s_ampm;

static void create(lv_obj_t *parent)
{
    s_arc = lv_arc_create(parent);
    lv_obj_set_size(s_arc, 404, 404);
    lv_obj_center(s_arc);
    lv_arc_set_rotation(s_arc, 270);
    lv_arc_set_bg_angles(s_arc, 0, 360);
    lv_arc_set_range(s_arc, 0, 60);
    lv_obj_remove_style(s_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_arc, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_arc, WATCH_COLOR_SURFACE, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_arc, 4, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_arc, WATCH_COLOR_ACCENT, LV_PART_INDICATOR);

    s_time = clock_label(parent, 150, WATCH_COLOR_TEXT);
    lv_obj_center(s_time);
    s_ampm = clock_label(parent, 28, WATCH_COLOR_DIM);
    lv_obj_align(s_ampm, LV_ALIGN_CENTER, 0, 96);
}

static void update(const struct tm *now, const board_power_status_t *power)
{
    (void)power;
    /* The ring sweeps once a minute, a mark per second, so it visibly ticks. */
    lv_arc_set_value(s_arc, now->tm_sec);
    lv_label_set_text_fmt(s_time, "%02d:%02d", now->tm_hour, now->tm_min);
    char text[16];
    strftime(text, sizeof(text), "%A", now);
    lv_label_set_text(s_ampm, text);
}

static void destroy(void)
{
    s_arc = s_time = s_ampm = NULL;
}

const clock_face_t face_minimal = {"minimal", "Minimal", create, update, destroy};
