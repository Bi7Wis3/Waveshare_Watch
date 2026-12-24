/* Alarms: a short list of alarm times, each with a switch. Tap one to change its time and repeat days. */
#include <stdio.h>
#include "watch_core.h"

/* Repeat choices, as weekday bits (bit 0 = Sunday). */
static const struct {
    uint8_t days;
    const char *name;
} s_repeats[] = {{0x7F, "Every day"}, {0x3E, "Weekdays"}, {0x41, "Weekends"}, {0x00, "Once"}};
#define REPEAT_COUNT ((int)(sizeof(s_repeats) / sizeof(s_repeats[0])))

static lv_obj_t *s_list, *s_editor;
static lv_obj_t *s_hour_roller, *s_minute_roller, *s_repeat_label;
static int s_editing = -1;
static int s_repeat;

static const char *repeat_name(uint8_t days)
{
    for (int i = 0; i < REPEAT_COUNT; i++) {
        if (s_repeats[i].days == days) {
            return s_repeats[i].name;
        }
    }
    return "Some days";
}

static void build_list(void);

static void show_list(void)
{
    s_editing = -1;
    build_list();
    lv_obj_add_flag(s_editor, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_list, LV_OBJ_FLAG_HIDDEN);
}

static void edit_cb(lv_event_t *e)
{
    s_editing = (int)(intptr_t)lv_event_get_user_data(e);
    watch_alarm_t alarm = watch_alarm_get(s_editing);
    lv_roller_set_selected(s_hour_roller, alarm.hour, LV_ANIM_OFF);
    lv_roller_set_selected(s_minute_roller, alarm.minute, LV_ANIM_OFF);
    s_repeat = 0;
    for (int i = 0; i < REPEAT_COUNT; i++) {
        if (s_repeats[i].days == alarm.days) {
            s_repeat = i;
        }
    }
    lv_label_set_text(s_repeat_label, s_repeats[s_repeat].name);
    lv_obj_add_flag(s_list, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_editor, LV_OBJ_FLAG_HIDDEN);
}

static void switch_cb(lv_event_t *e)
{
    int index = (int)(intptr_t)lv_event_get_user_data(e);
    watch_alarm_t alarm = watch_alarm_get(index);
    alarm.enabled = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    watch_alarm_set(index, &alarm);
}

static void repeat_cb(lv_event_t *e)
{
    s_repeat = (s_repeat + 1) % REPEAT_COUNT;
    lv_label_set_text(s_repeat_label, s_repeats[s_repeat].name);
}

static void save_cb(lv_event_t *e)
{
    const watch_alarm_t alarm = {
        .hour = lv_roller_get_selected(s_hour_roller),
        .minute = lv_roller_get_selected(s_minute_roller),
        .days = s_repeats[s_repeat].days,
        .enabled = true,
    };
    watch_alarm_set(s_editing, &alarm);
    show_list();
}

static lv_obj_t *page(lv_obj_t *screen, const char *title_text)
{
    lv_obj_t *box = lv_obj_create(screen);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, lv_pct(100), lv_pct(100));
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(box, WATCH_SAFE_PAD_Y - 14, 0);
    lv_obj_set_style_pad_bottom(box, WATCH_SAFE_PAD_Y, 0);
    lv_obj_set_style_pad_row(box, 12, 0);
    lv_obj_set_scroll_dir(box, LV_DIR_VER);
    lv_obj_t *title = lv_label_create(box);
    lv_label_set_text(title, title_text);
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_set_style_text_color(title, WATCH_COLOR_DIM, 0);
    return box;
}

static void build_list(void)
{
    /* Keep the title, rebuild the rows. */
    while (lv_obj_get_child_count(s_list) > 1) {
        lv_obj_delete(lv_obj_get_child(s_list, 1));
    }
    for (int i = 0; i < WATCH_ALARM_COUNT; i++) {
        watch_alarm_t alarm = watch_alarm_get(i);
        lv_obj_t *row = lv_button_create(s_list);
        lv_obj_set_size(row, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X, 80);
        lv_obj_set_style_radius(row, 40, 0);
        lv_obj_set_style_bg_color(row, WATCH_COLOR_SURFACE, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_add_event_cb(row, edit_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *time_label = lv_label_create(row);
        lv_label_set_text_fmt(time_label, "%02u:%02u", alarm.hour, alarm.minute);
        lv_obj_set_style_text_font(time_label, watch_font(40), 0);
        lv_obj_align(time_label, LV_ALIGN_LEFT_MID, 8, 0);

        lv_obj_t *days = lv_label_create(row);
        lv_label_set_text(days, repeat_name(alarm.days));
        lv_obj_set_style_text_font(days, watch_font(20), 0);
        lv_obj_set_style_text_color(days, WATCH_COLOR_DIM, 0);
        lv_obj_align(days, LV_ALIGN_LEFT_MID, 136, 0);

        lv_obj_t *sw = lv_switch_create(row);
        lv_obj_set_size(sw, 72, 40);
        lv_obj_set_style_bg_color(sw, lv_color_hex(0x5F6368), 0);
        lv_obj_set_style_bg_color(sw, WATCH_COLOR_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
        lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
        if (alarm.enabled) {
            lv_obj_add_state(sw, LV_STATE_CHECKED);
        }
        lv_obj_add_event_cb(sw, switch_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)i);
    }
}

static lv_obj_t *roller(lv_obj_t *parent, int count)
{
    static char options[60 * 3];
    char *p = options;
    for (int i = 0; i < count; i++) {
        p += snprintf(p, 4, "%02d%s", i, i < count - 1 ? "\n" : "");
    }
    lv_obj_t *r = lv_roller_create(parent);
    lv_roller_set_options(r, options, LV_ROLLER_MODE_INFINITE);
    lv_obj_set_width(r, 130);
    lv_obj_set_style_text_font(r, watch_font(40), 0);
    lv_obj_set_style_text_font(r, watch_font(40), LV_PART_SELECTED);
    lv_roller_set_visible_row_count(r, 3); /* after the font: the height is worked out from it */
    lv_obj_set_style_text_color(r, WATCH_COLOR_DIM, 0);
    lv_obj_set_style_bg_color(r, WATCH_COLOR_BG, 0);
    lv_obj_set_style_border_width(r, 0, 0);
    lv_obj_set_style_text_color(r, WATCH_COLOR_TEXT, LV_PART_SELECTED);
    lv_obj_set_style_bg_color(r, WATCH_COLOR_SURFACE, LV_PART_SELECTED);
    /* Dragging the roller must not count as a swipe that leaves the app. */
    lv_obj_remove_flag(r, LV_OBJ_FLAG_GESTURE_BUBBLE);
    return r;
}

static lv_obj_t *pill(lv_obj_t *parent, lv_color_t color, lv_color_t text, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X - 40, 68);
    lv_obj_set_style_radius(btn, 34, 0);
    lv_obj_set_style_bg_color(btn, color, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = lv_label_create(btn);
    lv_obj_set_style_text_font(label, watch_font(28), 0);
    lv_obj_set_style_text_color(label, text, 0);
    lv_obj_center(label);
    return label;
}

static void create(lv_obj_t *screen)
{
    s_list = page(screen, "Alarms");
    build_list();

    s_editor = page(screen, "Set alarm");
    lv_obj_add_flag(s_editor, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *rollers = lv_obj_create(s_editor);
    lv_obj_remove_style_all(rollers);
    lv_obj_set_size(rollers, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(rollers, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(rollers, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(rollers, 10, 0);
    s_hour_roller = roller(rollers, 24);
    lv_obj_t *colon = lv_label_create(rollers);
    lv_label_set_text(colon, ":");
    lv_obj_set_style_text_font(colon, watch_font(40), 0);
    s_minute_roller = roller(rollers, 60);

    s_repeat_label = pill(s_editor, WATCH_COLOR_SURFACE, WATCH_COLOR_TEXT, repeat_cb);
    lv_label_set_text(pill(s_editor, WATCH_COLOR_ACCENT, lv_color_black(), save_cb), "Save");
}

static void destroy(void)
{
    s_editing = -1;
}

/* Swiping right in the editor goes back to the list without saving. */
static bool on_gesture(lv_dir_t dir)
{
    if (s_editing >= 0 && dir == LV_DIR_RIGHT) {
        show_list();
        return true;
    }
    return false;
}

const watch_app_t alarms_app = {
    .id = "alarms",
    .name = "Alarms",
    .icon = LV_SYMBOL_BELL,
    .create = create,
    .destroy = destroy,
    .on_gesture = on_gesture,
};
