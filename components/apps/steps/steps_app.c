/* Steps: today's step count against a daily goal, as a ring and a number. */
#include <stdio.h>
#include "watch_core.h"

static lv_obj_t *s_arc, *s_count, *s_goal_label;
static lv_timer_t *s_timer;

static void show(void)
{
    uint32_t steps = watch_steps_today();
    uint32_t goal = watch_steps_goal();
    lv_arc_set_value(s_arc, goal ? (int)(steps * 100 / goal) : 0);
    lv_label_set_text_fmt(s_count, "%u", (unsigned)steps);
    lv_label_set_text_fmt(s_goal_label, "of %u steps", (unsigned)goal);
}

static void timer_cb(lv_timer_t *timer)
{
    show();
}

static void create(lv_obj_t *screen)
{
    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "Steps");
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_set_style_text_color(title, WATCH_COLOR_DIM, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y - 14);

    s_arc = lv_arc_create(screen);
    lv_obj_set_size(s_arc, 300, 300);
    lv_obj_center(s_arc);
    lv_arc_set_rotation(s_arc, 270);
    lv_arc_set_bg_angles(s_arc, 0, 360);
    lv_arc_set_range(s_arc, 0, 100);
    lv_obj_remove_style(s_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_arc, 18, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_arc, WATCH_COLOR_SURFACE, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_arc, 18, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_arc, WATCH_COLOR_GOOD, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_arc, true, LV_PART_INDICATOR);

    lv_obj_t *icon = lv_label_create(screen);
    lv_label_set_text(icon, LV_SYMBOL_GPS); /* a walking-figure glyph is not in the built-in symbols */
    lv_obj_set_style_text_font(icon, watch_font(28), 0);
    lv_obj_set_style_text_color(icon, WATCH_COLOR_GOOD, 0);
    lv_obj_align(icon, LV_ALIGN_CENTER, 0, -70);

    s_count = lv_label_create(screen);
    lv_obj_set_style_text_font(s_count, watch_font(88), 0);
    lv_obj_align(s_count, LV_ALIGN_CENTER, 0, 0);

    s_goal_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s_goal_label, watch_font(28), 0);
    lv_obj_set_style_text_color(s_goal_label, WATCH_COLOR_DIM, 0);
    lv_obj_align(s_goal_label, LV_ALIGN_CENTER, 0, 70);

    show();
    s_timer = lv_timer_create(timer_cb, 2000, NULL);
}

static void destroy(void)
{
    lv_timer_delete(s_timer);
    s_timer = NULL;
    s_arc = s_count = s_goal_label = NULL;
}

static void pause(void)
{
    lv_timer_pause(s_timer);
}

static void resume(void)
{
    show();
    lv_timer_resume(s_timer);
}

const watch_app_t steps_app = {
    .id = "steps",
    .name = "Steps",
    .icon = LV_SYMBOL_GPS,
    .create = create,
    .destroy = destroy,
    .pause = pause,
    .resume = resume,
};
