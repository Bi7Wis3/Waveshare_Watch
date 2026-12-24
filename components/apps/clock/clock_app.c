/* The clock: the home app. Swipe left or right to change the watch face; the choice is remembered. */
#include <stdio.h>
#include "clock_face.h"

static const clock_face_t *const s_faces[] = {&face_digital, &face_minimal, &face_stack,
                                              &face_analog,  &face_words};
#define FACE_COUNT ((int)(sizeof(s_faces) / sizeof(s_faces[0])))

static lv_obj_t *s_screen;
static lv_obj_t *s_face_root;
static lv_obj_t *s_picker;
static lv_timer_t *s_timer;
static int s_face;
static time_t s_shown;

void clock_format_date(char *out, size_t len, const struct tm *now)
{
    strftime(out, len, "%a %e %b", now);
}

void clock_format_battery(char *out, size_t len, const board_power_status_t *power)
{
    if (!power->battery_present || power->percent < 0) {
        snprintf(out, len, LV_SYMBOL_USB);
        return;
    }
    const char *icon = power->charging ? LV_SYMBOL_CHARGE
                     : power->percent > 85 ? LV_SYMBOL_BATTERY_FULL
                     : power->percent > 60 ? LV_SYMBOL_BATTERY_3
                     : power->percent > 35 ? LV_SYMBOL_BATTERY_2
                     : power->percent > 12 ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY;
    snprintf(out, len, "%s %d%%", icon, power->percent);
}

lv_obj_t *clock_label(lv_obj_t *parent, int font_size, lv_color_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, watch_font(font_size), 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_label_set_text(label, "");
    return label;
}

static void refresh(bool force)
{
    time_t now = time(NULL);
    if (!force && now == s_shown) {
        return;
    }
    s_shown = now;
    struct tm local;
    localtime_r(&now, &local);
    s_faces[s_face]->update(&local, watch_power_status());
}

static void timer_cb(lv_timer_t *timer)
{
    refresh(false);
}

static void long_press_cb(lv_event_t *e);

static void show_face(int index)
{
    if (s_face_root) {
        s_faces[s_face]->destroy();
        lv_obj_delete(s_face_root);
    }
    s_face = index;
    s_face_root = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_face_root);
    lv_obj_set_size(s_face_root, lv_pct(100), lv_pct(100));
    lv_obj_remove_flag(s_face_root, LV_OBJ_FLAG_SCROLLABLE);
    /* The face fills the screen and is what the finger presses, so the long-press lives here, not on the
       screen (LONG_PRESSED does not bubble up to the screen behind it). */
    lv_obj_add_event_cb(s_face_root, long_press_cb, LV_EVENT_LONG_PRESSED, NULL);
    s_faces[s_face]->create(s_face_root);
    refresh(true);
}

static void set_face(int index)
{
    show_face(index);
    settings_set_int("face", index);
}

static void close_picker(void)
{
    if (s_picker) {
        lv_obj_delete(s_picker);
        s_picker = NULL;
    }
}

static void pick_cb(lv_event_t *e)
{
    set_face((int)(intptr_t)lv_event_get_user_data(e));
    close_picker();
}

/* A long press on the face opens a gallery of faces; tap one to switch to it. */
static void open_picker(void)
{
    if (s_picker) {
        return;
    }
    s_picker = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_picker);
    lv_obj_set_size(s_picker, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_picker, WATCH_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(s_picker, LV_OPA_COVER, 0);
    lv_obj_set_flex_flow(s_picker, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_picker, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(s_picker, WATCH_SAFE_PAD_Y - 14, 0);
    lv_obj_set_style_pad_bottom(s_picker, WATCH_SAFE_PAD_Y, 0);
    lv_obj_set_style_pad_row(s_picker, 12, 0);
    lv_obj_set_scroll_dir(s_picker, LV_DIR_VER);

    lv_obj_t *title = lv_label_create(s_picker);
    lv_label_set_text(title, "Watch face");
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_set_style_text_color(title, WATCH_COLOR_DIM, 0);

    for (int i = 0; i < FACE_COUNT; i++) {
        lv_obj_t *row = lv_button_create(s_picker);
        lv_obj_set_size(row, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X, 76);
        lv_obj_set_style_radius(row, 38, 0);
        lv_obj_set_style_bg_color(row, i == s_face ? WATCH_COLOR_ACCENT : WATCH_COLOR_SURFACE, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_add_event_cb(row, pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *name = lv_label_create(row);
        lv_label_set_text(name, s_faces[i]->name);
        lv_obj_set_style_text_font(name, watch_font(28), 0);
        lv_obj_set_style_text_color(name, i == s_face ? lv_color_black() : WATCH_COLOR_TEXT, 0);
        lv_obj_center(name);
    }
}

static void long_press_cb(lv_event_t *e)
{
    open_picker();
}

static void create(lv_obj_t *screen)
{
    s_screen = screen;
    s_face_root = NULL;
    s_picker = NULL;
    int saved = settings_get_int("face", 0);
    show_face(saved >= 0 && saved < FACE_COUNT ? saved : 0); /* registers the long-press on the face */
    s_timer = lv_timer_create(timer_cb, 100, NULL);
}

static void destroy(void)
{
    lv_timer_delete(s_timer);
    s_faces[s_face]->destroy();
    s_timer = NULL;
    s_face_root = NULL;
    s_picker = NULL; /* a child of the screen; deleted with it */
    s_screen = NULL;
}

static void pause(void)
{
    lv_timer_pause(s_timer);
}

static void resume(void)
{
    refresh(true);
    lv_timer_resume(s_timer);
}

static bool on_gesture(lv_dir_t dir)
{
    if (s_picker) {
        /* While the gallery is open, a swipe right (or up) closes it instead of changing the face. */
        if (dir == LV_DIR_RIGHT || dir == LV_DIR_TOP) {
            close_picker();
            return true;
        }
        return true; /* swallow swipes so they do not fall through to the face underneath */
    }
    if (dir != LV_DIR_LEFT && dir != LV_DIR_RIGHT) {
        return false;
    }
    int step = dir == LV_DIR_LEFT ? 1 : FACE_COUNT - 1;
    set_face((s_face + step) % FACE_COUNT);
    return true;
}

const watch_app_t clock_app = {
    .id = "clock",
    .name = "Clock",
    .icon = LV_SYMBOL_HOME,
    .create = create,
    .destroy = destroy,
    .pause = pause,
    .resume = resume,
    .on_gesture = on_gesture,
};
