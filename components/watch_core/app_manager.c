#include <string.h>
#include "esp_log.h"
#include "watch_core.h"

#define MAX_APPS 24
#define LAUNCHER_ID "launcher"

static const char *TAG = "apps";

static const watch_app_t *s_apps[MAX_APPS];
static size_t s_count;
static const watch_app_t *s_current;
static const watch_app_t *s_home;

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

static const watch_app_t *find(const char *id)
{
    for (size_t i = 0; i < s_count; i++) {
        if (strcmp(s_apps[i]->id, id) == 0) {
            return s_apps[i];
        }
    }
    return NULL;
}

/* Swipes the app does not use itself: up from the clock opens the launcher, right goes back to the clock. */
bool app_manager_gesture(lv_dir_t dir)
{
    if (!s_current) {
        return false;
    }
    if (s_current->on_gesture && s_current->on_gesture(dir)) {
        return true;
    }
    if (s_current == s_home && dir == LV_DIR_TOP) {
        return app_manager_launch(LAUNCHER_ID);
    }
    if (s_current != s_home && dir == LV_DIR_RIGHT) {
        app_manager_home();
        return true;
    }
    return false;
}

static void gesture_cb(lv_event_t *e)
{
    lv_indev_t *indev = lv_indev_active();
    if (indev && app_manager_gesture(lv_indev_get_gesture_dir(indev))) {
        /* The finger is still down: do not let the rest of the swipe click something on the new screen. */
        lv_indev_wait_release(indev);
    }
}

static void open(const watch_app_t *app)
{
    if (app == s_current) {
        return;
    }
    if (s_current && s_current->destroy) {
        s_current->destroy();
    }
    lv_obj_t *screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(screen, WATCH_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(screen, WATCH_COLOR_TEXT, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(screen, gesture_cb, LV_EVENT_GESTURE, NULL);

    bool first = s_current == NULL;
    s_current = app;
    app->create(screen);
    if (first) {
        lv_screen_load(screen);
    } else {
        lv_screen_load_anim(screen, LV_SCR_LOAD_ANIM_FADE_IN, 120, 0, true);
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
    open(app);
    return true;
}

void app_manager_home(void)
{
    if (s_home) {
        open(s_home);
    }
}

void app_manager_start(const char *home_id)
{
    s_home = find(home_id);
    if (!s_home && s_count > 0) {
        s_home = s_apps[0];
    }
    app_manager_home();
}
