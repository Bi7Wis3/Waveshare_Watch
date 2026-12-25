#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "watch_core.h"

#define MAX_APPS 24
#define LAUNCHER_ID "launcher"
#define PANEL_ID "panel"
#define EDGE_PX 44 /* a swipe that starts this close to the top or bottom edge is a pull on a menu */

static const char *TAG = "apps";

static const watch_app_t *s_apps[MAX_APPS];
static size_t s_count;
static const watch_app_t *s_current;
static const watch_app_t *s_home;
static const watch_app_t *s_under; /* the app a menu (launcher or quick settings) was pulled over */
static lv_point_t s_press;         /* where the finger last went down */

void app_manager_register(const watch_app_t *app)
{
    if (s_count < MAX_APPS) {
        s_apps[s_count++] = app;
    } else {
        ESP_LOGE(TAG, "app table full, %s not registered", app->id);
    }
}

size_t app_manager_count(void)
{
    return s_count;
}

const watch_app_t *app_manager_get(size_t index)
{
    return index < s_count ? s_apps[index] : NULL;
}

const watch_app_t *app_manager_current(void)
{
    return s_current;
}

bool app_manager_is_home(void)
{
    return s_current == s_home;
}

/* The ids of the apps switched off in Settings, each wrapped in commas: ",dice,tilt,". */
#define OFF_KEY "apps_off"
static char s_off[MAX_APPS * 16];
static bool s_off_loaded;

static char *off_entry(const watch_app_t *app, char needle[20])
{
    if (!s_off_loaded) {
        settings_get_str(OFF_KEY, s_off, sizeof(s_off), "");
        s_off_loaded = true;
    }
    snprintf(needle, 20, ",%s,", app->id);
    return strstr(s_off, needle);
}

bool app_manager_listed(const watch_app_t *app)
{
    char needle[20];
    return !app->hidden && !off_entry(app, needle);
}

void app_manager_set_listed(const watch_app_t *app, bool listed)
{
    char needle[20];
    char *at = off_entry(app, needle);
    if (listed == !at) {
        return;
    }
    if (listed) {
        /* Keep one of the two commas for the neighbours. */
        memmove(at, at + strlen(needle) - 1, strlen(at + strlen(needle) - 1) + 1);
        if (strcmp(s_off, ",") == 0) {
            s_off[0] = 0;
        }
    } else if (strlen(s_off) + strlen(needle) < sizeof(s_off)) {
        strcat(s_off, s_off[0] ? needle + 1 : needle);
    }
    settings_set_str(OFF_KEY, s_off);
}

static const watch_app_t *find(const char *id)
{
    for (size_t i = 0; i < s_count; i++) {
        if (strcmp(s_apps[i]->id, id) == 0) {
            return s_apps[i];
        }
    }
    return NULL;
}

static void open(const watch_app_t *app, bool again, lv_screen_load_anim_t anim);

static bool is_menu(const watch_app_t *app)
{
    return strcmp(app->id, LAUNCHER_ID) == 0 || strcmp(app->id, PANEL_ID) == 0;
}

static bool open_menu(const char *id, lv_screen_load_anim_t anim)
{
    const watch_app_t *menu = find(id);
    if (!menu) {
        return false;
    }
    if (!is_menu(s_current)) {
        s_under = s_current;
    }
    open(menu, false, anim);
    return true;
}

/* Leaves a menu for the app it was pulled over. */
static void close_menu(lv_screen_load_anim_t anim)
{
    open(s_under ? s_under : s_home, false, anim);
}

/* The next (step 1) or previous (step -1) app of those listed in the launcher, going round. */
static const watch_app_t *neighbour(int step)
{
    size_t at = 0;
    while (at < s_count && s_apps[at] != s_current) {
        at++;
    }
    for (size_t i = 0; i < s_count; i++) {
        at = (at + s_count + step) % s_count;
        if (app_manager_listed(s_apps[at])) {
            return s_apps[at];
        }
    }
    return s_home;
}

/*
 * Swipes, in this order:
 *  - a pull from the top edge opens the quick settings, from the bottom edge the app list, in any app;
 *  - the app may use the swipe itself;
 *  - on the clock, up and down open the same two menus from anywhere on the screen;
 *  - in a menu, a swipe away closes it (up for the quick settings; sideways for both);
 *  - left and right step through the listed apps.
 */
bool app_manager_gesture_at(lv_dir_t dir, bool from_edge)
{
    if (!s_current) {
        return false;
    }
    bool menu = is_menu(s_current);
    if (from_edge && !menu) {
        if (dir == LV_DIR_BOTTOM && open_menu(PANEL_ID, LV_SCR_LOAD_ANIM_OVER_BOTTOM)) {
            return true;
        }
        if (dir == LV_DIR_TOP && open_menu(LAUNCHER_ID, LV_SCR_LOAD_ANIM_OVER_TOP)) {
            return true;
        }
    }
    if (s_current->on_gesture && s_current->on_gesture(dir)) {
        return true;
    }
    if (menu) {
        bool panel = strcmp(s_current->id, PANEL_ID) == 0;
        if (dir == LV_DIR_LEFT || dir == LV_DIR_RIGHT || (panel && dir == LV_DIR_TOP)) {
            close_menu(panel ? LV_SCR_LOAD_ANIM_OVER_TOP : LV_SCR_LOAD_ANIM_FADE_IN);
            return true;
        }
        return false;
    }
    if (s_current == s_home && dir == LV_DIR_BOTTOM) {
        return open_menu(PANEL_ID, LV_SCR_LOAD_ANIM_OVER_BOTTOM);
    }
    if (s_current == s_home && dir == LV_DIR_TOP) {
        return open_menu(LAUNCHER_ID, LV_SCR_LOAD_ANIM_OVER_TOP);
    }
    if (dir == LV_DIR_LEFT || dir == LV_DIR_RIGHT) {
        open(neighbour(dir == LV_DIR_LEFT ? 1 : -1), false,
             dir == LV_DIR_LEFT ? LV_SCR_LOAD_ANIM_MOVE_LEFT : LV_SCR_LOAD_ANIM_MOVE_RIGHT);
        return true;
    }
    return false;
}

bool app_manager_gesture(lv_dir_t dir)
{
    return app_manager_gesture_at(dir, false);
}

static void press_cb(lv_event_t *e)
{
    lv_indev_get_point(lv_event_get_target(e), &s_press);
}

static void gesture_cb(lv_event_t *e)
{
    lv_indev_t *indev = lv_indev_active();
    if (!indev) {
        return;
    }
    lv_dir_t dir = lv_indev_get_gesture_dir(indev);
    bool from_edge = (dir == LV_DIR_BOTTOM && s_press.y < EDGE_PX) ||
                     (dir == LV_DIR_TOP && s_press.y >= BOARD_LCD_V_RES - EDGE_PX);
    /* A list that still has rows to show in that direction is being scrolled, not pulled away. */
    lv_obj_t *scrolled = lv_indev_get_scroll_obj(indev);
    if (from_edge && scrolled &&
        (dir == LV_DIR_TOP ? lv_obj_get_scroll_bottom(scrolled) : lv_obj_get_scroll_top(scrolled)) > 0) {
        from_edge = false;
    }
    if (app_manager_gesture_at(dir, from_edge)) {
        /* The finger is still down: do not let the rest of the swipe click something on the new screen. */
        lv_indev_wait_release(indev);
    }
}

static void open(const watch_app_t *app, bool again, lv_screen_load_anim_t anim)
{
    if (app == s_current && !again) {
        return;
    }
    if (s_current && s_current->destroy) {
        s_current->destroy();
    }
    lv_obj_t *screen = lv_obj_create(NULL);
    watch_bg_apply(screen);
    lv_obj_set_style_text_color(screen, WATCH_COLOR_TEXT, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(screen, gesture_cb, LV_EVENT_GESTURE, NULL);

    bool first = s_current == NULL;
    s_current = app;
    app->create(screen);
    if (first) {
        lv_screen_load(screen);
    } else {
        lv_screen_load_anim(screen, anim, anim == LV_SCR_LOAD_ANIM_FADE_IN ? 120 : 180, 0, true);
    }
    ESP_LOGI(TAG, "opened %s", app->id);
}

bool app_manager_launch(const char *id)
{
    const watch_app_t *app = find(id);
    if (!app) {
        ESP_LOGW(TAG, "no app called %s", id);
        return false;
    }
    if (is_menu(app)) {
        return open_menu(id, LV_SCR_LOAD_ANIM_FADE_IN);
    }
    open(app, false, LV_SCR_LOAD_ANIM_FADE_IN);
    return true;
}

void app_manager_home(void)
{
    if (s_home) {
        open(s_home, false, LV_SCR_LOAD_ANIM_FADE_IN);
    }
}

void app_manager_reload(void)
{
    if (s_current) {
        open(s_current, true, LV_SCR_LOAD_ANIM_FADE_IN);
    }
}

void app_manager_start(const char *home_id)
{
    s_home = find(home_id);
    if (!s_home && s_count > 0) {
        s_home = s_apps[0];
    }
    if (board_touch_indev()) {
        lv_indev_add_event_cb(board_touch_indev(), press_cb, LV_EVENT_PRESSED, NULL);
    }
    app_manager_home();
}
