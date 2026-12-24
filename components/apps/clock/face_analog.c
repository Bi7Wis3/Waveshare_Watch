/* Analog face: a dial with hour, minute and second hands. */
#include <stdio.h>
#include "clock_face.h"

#define DIAL_SIZE 390

static lv_obj_t *s_dial, *s_hour, *s_minute, *s_second, *s_date, *s_battery;

static lv_obj_t *hand(lv_obj_t *dial, int width, lv_color_t color)
{
    lv_obj_t *line = lv_line_create(dial);
    lv_obj_set_style_line_width(line, width, 0);
    lv_obj_set_style_line_rounded(line, true, 0);
    lv_obj_set_style_line_color(line, color, 0);
    return line;
}

static void create(lv_obj_t *parent)
{
    static const char *const hours[] = {"12", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", NULL};

    s_dial = lv_scale_create(parent);
    lv_obj_set_size(s_dial, DIAL_SIZE, DIAL_SIZE);
    lv_obj_center(s_dial);
    lv_scale_set_mode(s_dial, LV_SCALE_MODE_ROUND_INNER);
    lv_scale_set_label_show(s_dial, true);
    lv_scale_set_total_tick_count(s_dial, 61);
    lv_scale_set_major_tick_every(s_dial, 5);
    lv_scale_set_text_src(s_dial, (const char **)hours);
    lv_scale_set_range(s_dial, 0, 60);
    lv_scale_set_angle_range(s_dial, 360);
    lv_scale_set_rotation(s_dial, 270);

    lv_obj_set_style_bg_opa(s_dial, LV_OPA_TRANSP, 0);
    lv_obj_set_style_arc_width(s_dial, 0, LV_PART_MAIN);
    lv_obj_set_style_length(s_dial, 16, LV_PART_INDICATOR);
    lv_obj_set_style_line_width(s_dial, 4, LV_PART_INDICATOR);
    lv_obj_set_style_line_color(s_dial, WATCH_COLOR_TEXT, LV_PART_INDICATOR);
    lv_obj_set_style_text_font(s_dial, watch_font(28), LV_PART_INDICATOR);
    lv_obj_set_style_text_color(s_dial, WATCH_COLOR_TEXT, LV_PART_INDICATOR);
    lv_obj_set_style_length(s_dial, 8, LV_PART_ITEMS);
    lv_obj_set_style_line_width(s_dial, 2, LV_PART_ITEMS);
    lv_obj_set_style_line_color(s_dial, WATCH_COLOR_DIM, LV_PART_ITEMS);

    s_date = clock_label(parent, 28, WATCH_COLOR_DIM);
    lv_obj_align(s_date, LV_ALIGN_CENTER, 0, 78);
    s_battery = clock_label(parent, 20, WATCH_COLOR_DIM);
    lv_obj_align(s_battery, LV_ALIGN_CENTER, 0, -78);

    s_hour = hand(s_dial, 10, WATCH_COLOR_TEXT);
    s_minute = hand(s_dial, 6, WATCH_COLOR_TEXT);
    s_second = hand(s_dial, 3, WATCH_COLOR_ACCENT);

    lv_obj_t *hub = lv_obj_create(parent);
    lv_obj_remove_style_all(hub);
    lv_obj_set_size(hub, 16, 16);
    lv_obj_set_style_radius(hub, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(hub, WATCH_COLOR_ACCENT, 0);
    lv_obj_set_style_bg_opa(hub, LV_OPA_COVER, 0);
    lv_obj_center(hub);
}

static void update(const struct tm *now, const board_power_status_t *power)
{
    /* The dial counts 0-60, so the hour hand moves in steps of one minute mark (12 minutes of time). */
    lv_scale_set_line_needle_value(s_dial, s_hour, 95, (now->tm_hour % 12) * 5 + now->tm_min / 12);
    lv_scale_set_line_needle_value(s_dial, s_minute, 140, now->tm_min);
    lv_scale_set_line_needle_value(s_dial, s_second, 150, now->tm_sec);

    char text[32];
    clock_format_date(text, sizeof(text), now);
    lv_label_set_text(s_date, text);
    clock_format_battery(text, sizeof(text), power);
    lv_label_set_text(s_battery, text);
}

static void destroy(void)
{
    s_dial = s_hour = s_minute = s_second = s_date = s_battery = NULL;
}

const clock_face_t face_analog = {"analog", "Analog", create, update, destroy};
