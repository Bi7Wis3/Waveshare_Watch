/* The clock: the home app. Swipe left or right to change the watch face; the choice is remembered. */
#include <stdio.h>
#include "clock_face.h"

static const clock_face_t *const s_faces[] = {&face_digital, &face_stack, &face_analog};
#define FACE_COUNT ((int)(sizeof(s_faces) / sizeof(s_faces[0])))

static lv_obj_t *s_screen;
static lv_obj_t *s_face_root;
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
    s_faces[s_face]->create(s_face_root);
    refresh(true);
}

static void create(lv_obj_t *screen)
{
    s_screen = screen;
    s_face_root = NULL;
    int saved = settings_get_int("face", 0);
    show_face(saved >= 0 && saved < FACE_COUNT ? saved : 0);
    s_timer = lv_timer_create(timer_cb, 100, NULL);
}

static void destroy(void)
{
    lv_timer_delete(s_timer);
    s_faces[s_face]->destroy();
    s_timer = NULL;
    s_face_root = NULL;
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
    if (dir != LV_DIR_LEFT && dir != LV_DIR_RIGHT) {
        return false;
    }
    int step = dir == LV_DIR_LEFT ? 1 : FACE_COUNT - 1;
    show_face((s_face + step) % FACE_COUNT);
    settings_set_int("face", s_face);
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
