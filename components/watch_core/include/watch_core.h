/*
 * Watch core: the services every app builds on.
 *
 *  - app manager: apps register themselves; one app is on screen at a time; the clock is "home"
 *  - settings:    small values kept across reboots
 *  - time:        system time backed by the clock chip, with a time zone
 *  - power:       screen sleep, buttons, battery status
 *  - fonts, colours and layout constants shared by all apps
 *
 * All app callbacks run in the LVGL task, so they may call lv_* freely. Code in any other task must wrap
 * lv_* and app manager calls in board_lvgl_lock() / board_lvgl_unlock().
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "board.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Apps -------------------------------------------------------------- */

typedef struct watch_app {
    const char *id;   /* short, lower case, unique: "clock" */
    const char *name; /* shown in the launcher */
    const char *icon; /* an LV_SYMBOL_* string, or NULL */
    bool hidden;      /* not listed in the launcher */

    /* Build the UI on `screen`, a fresh black full-screen object owned by the app manager. */
    void (*create)(lv_obj_t *screen);
    /* Stop timers and drop pointers into the screen. The app manager deletes the screen afterwards. */
    void (*destroy)(void);
    /* Optional: the screen went dark / lit up again while this app is open. */
    void (*pause)(void);
    void (*resume)(void);
    /* Optional: return true if the app used the swipe or button press itself. */
    bool (*on_gesture)(lv_dir_t dir);
    bool (*on_button)(board_button_t button);
} watch_app_t;

void app_manager_register(const watch_app_t *app);
/* Opens the home app. Call once, after all apps are registered. */
void app_manager_start(const char *home_id);
bool app_manager_launch(const char *id);
void app_manager_home(void);
/* Handles a swipe as if the user made it. Returns true if something reacted. */
bool app_manager_gesture(lv_dir_t dir);
const watch_app_t *app_manager_current(void);
bool app_manager_is_home(void);
size_t app_manager_count(void);
const watch_app_t *app_manager_get(size_t index);

/* ---- Settings ---------------------------------------------------------- */

void settings_init(void);
int32_t settings_get_int(const char *key, int32_t fallback);
void settings_set_int(const char *key, int32_t value);
void settings_get_str(const char *key, char *out, size_t out_len, const char *fallback);
void settings_set_str(const char *key, const char *value);

/* ---- Time -------------------------------------------------------------- */

#define WATCH_DEFAULT_TZ "CET-1CEST,M3.5.0,M10.5.0/3" /* Europe/Amsterdam */

/* Loads the time zone and sets the system time from the clock chip. */
void time_service_init(void);
/* Sets the system time and the clock chip. */
void time_service_set(time_t utc);
/* POSIX TZ string, for example "CET-1CEST,M3.5.0,M10.5.0/3". Saved across reboots. */
void time_service_set_tz(const char *posix_tz);

/* ---- Power, screen and buttons ----------------------------------------- */

void watch_power_init(void);
/* Handles a button press as if the user made it. */
void watch_power_button(board_button_t button);
const board_power_status_t *watch_power_status(void);
bool watch_screen_is_on(void);
void watch_screen_on(void);
void watch_screen_off(void);
uint8_t watch_brightness_get(void);
void watch_brightness_set(uint8_t level, bool save);
int watch_screen_timeout_get(void); /* seconds */
void watch_screen_timeout_set(int seconds, bool save);

typedef struct {
    uint32_t count;        /* times the processor slept since boot */
    uint32_t total_ms;     /* time spent asleep */
    board_wake_t last_wake;
} watch_sleep_stats_t;

const watch_sleep_stats_t *watch_sleep_stats(void);
/* Diagnostics: darken the screen and sleep for up to `ms`, even on USB power. */
void watch_sleep_test(uint32_t ms);

/* ---- Look -------------------------------------------------------------- */

#define WATCH_COLOR_BG lv_color_black() /* pure black: AMOLED pixels are off, and dark greys shimmer */
#define WATCH_COLOR_TEXT lv_color_white()
#define WATCH_COLOR_DIM lv_color_hex(0x9AA0A6)
#define WATCH_COLOR_ACCENT lv_color_hex(0xFF8A00)
#define WATCH_COLOR_GOOD lv_color_hex(0x35D07F)
#define WATCH_COLOR_SURFACE lv_color_hex(0x202124)

/* Keep text and controls this far from the edges: the corners of the glass are round. */
#define WATCH_SAFE_PAD_X 28
#define WATCH_SAFE_PAD_Y 44

/* A font of about `size` pixels. Sizes up to 28 use built-in bitmap fonts; larger ones are rendered
   from the embedded Montserrat file and cached. */
const lv_font_t *watch_font(int size);

/* Starts the USB command console (time, screenshot, app, ...). */
void watch_console_start(void);

#ifdef __cplusplus
}
#endif
