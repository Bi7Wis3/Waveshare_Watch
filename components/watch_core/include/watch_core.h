/*
 * Watch core: the services every app builds on.
 *
 *  - app manager: apps register themselves; one app is on screen at a time; the clock is "home"
 *  - settings:    small values kept across reboots
 *  - time:        system time backed by the clock chip, with a time zone
 *  - power:       screen sleep, buttons, battery status
 *  - GPS:         positions from the phone, and the flight worked out from them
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
/* Builds the open app's screen again, for example after the theme changed. */
void app_manager_reload(void);
/* Handles a swipe as if the user made it. Returns true if something reacted. */
bool app_manager_gesture(lv_dir_t dir);
/* The same, for a swipe that began at the top or bottom edge of the screen (a pull on a menu). */
bool app_manager_gesture_at(lv_dir_t dir, bool from_edge);
const watch_app_t *app_manager_current(void);
bool app_manager_is_home(void);
size_t app_manager_count(void);
/* Whether the user wants the app in the launcher (chosen in Settings, saved across reboots). Apps marked
   `hidden` are never listed whatever this says. A switched-off app can still be opened by its id. */
bool app_manager_listed(const watch_app_t *app);
void app_manager_set_listed(const watch_app_t *app, bool listed);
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
/* Writes the running system time into the clock chip (used after a network time sync). */
void time_service_adopt_system_time(void);

/* A short built-in list of named time zones, for the settings picker. */
int watch_tz_count(void);
const char *watch_tz_name(int index);
const char *watch_tz_posix(int index);
int watch_tz_current_index(void); /* the saved zone's place in the list, or -1 if it is a custom string */
void watch_tz_set_index(int index);

/* ---- Steps ------------------------------------------------------------- */

void watch_steps_init(void);
uint32_t watch_steps_today(void);
uint32_t watch_steps_goal(void);
void watch_steps_set_goal(uint32_t goal);

/* ---- Voice recorder ---------------------------------------------------- */

typedef enum { WATCH_REC_IDLE, WATCH_REC_RECORDING } watch_rec_state_t;

esp_err_t watch_recorder_start(void); /* ESP_ERR_NOT_FOUND = no SD card */
void watch_recorder_stop(void);
watch_rec_state_t watch_recorder_state(void);
uint32_t watch_recorder_elapsed_ms(void);
int watch_recorder_level(void); /* 0..100 recent peak */
const char *watch_recorder_last_file(void);
int watch_recorder_cleanup(void); /* delete header-only/empty WAVs; returns how many removed */

#define WATCH_REC_NAME_MAX 40
int watch_recordings_list(char names[][WATCH_REC_NAME_MAX], int max); /* names only; newest first */
esp_err_t watch_recording_delete(const char *name);                  /* bare name, no path */
esp_err_t watch_recording_rename(const char *oldname, const char *newname);

/* ---- WAV playback ------------------------------------------------------ */

typedef enum { WATCH_PLAY_IDLE, WATCH_PLAY_PLAYING } watch_play_state_t;

esp_err_t watch_player_play(const char *path); /* full path, e.g. /sdcard/REC_1224_230507.wav */
void watch_player_stop(void);
watch_play_state_t watch_player_state(void);
uint32_t watch_player_elapsed_ms(void);
uint32_t watch_player_total_ms(void);
int watch_player_level(void); /* 0..100 recent peak, for a VU meter */
const char *watch_player_now(void); /* path currently playing, or NULL */

/* ---- Wi-Fi and network time -------------------------------------------- */

typedef enum {
    WATCH_WIFI_OFF,
    WATCH_WIFI_IDLE,       /* on, but no network saved */
    WATCH_WIFI_CONNECTING,
    WATCH_WIFI_CONNECTED,
    WATCH_WIFI_FAILED,     /* tried and gave up: wrong password or out of range */
} watch_wifi_state_t;

typedef struct {
    watch_wifi_state_t state;
    char ssid[33];
    char ip[16];   /* "192.168.1.23" */
    int8_t rssi;   /* dBm, negative; 0 when not connected */
    uint8_t channel;
    bool time_synced;
} watch_wifi_status_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool open; /* no password */
} watch_wifi_ap_t;

void watch_wifi_init(void);
void watch_wifi_set_enabled(bool enable);
bool watch_wifi_is_enabled(void);
void watch_wifi_set_credentials(const char *ssid, const char *password);
bool watch_wifi_has_credentials(void);
/* The watch remembers the password of every network it joined (the last eight). */
bool watch_wifi_known(const char *ssid);
bool watch_wifi_connect_known(const char *ssid); /* joins with the remembered password; false if unknown */
void watch_wifi_forget(const char *ssid);
void watch_wifi_get_status(watch_wifi_status_t *out);
/* Blocks for a second or two while it scans; returns the number written, strongest first is not guaranteed. */
int watch_wifi_scan(watch_wifi_ap_t *out, int max);

/* ---- Bluetooth --------------------------------------------------------- */

/* Bluetooth Low Energy: connectable as "esp-watch", with the battery level and the clock (which a phone or
   computer can set). Switching takes a moment and happens in the background. */
void watch_bt_init(void);                 /* call at boot; switches the radio on if it was on when last saved */
void watch_bt_set_enabled(bool enable);   /* saved across reboots */
bool watch_bt_is_enabled(void);           /* what the user wants; false again if the radio could not start */
bool watch_bt_is_connected(void);         /* a phone or computer is connected right now */
/* Stops advertising for a moment (true) and starts it again (false): used around a Wi-Fi scan. */
void watch_bt_quiet(bool quiet);
const char *watch_bt_name(void); /* the name a phone sees */
/* The phone app (Gadgetbridge) sets the clock, shows the phone's notifications and calls on the watch and
   sends positions. */
void watch_phone_link_init(void);
bool watch_phone_linked(void); /* the phone app is connected and listening */
/* Media keys for the connected phone or computer: the watch is also a Bluetooth remote control. */
#define WATCH_MEDIA_PLAY_PAUSE 0x01
#define WATCH_MEDIA_NEXT 0x02
#define WATCH_MEDIA_PREVIOUS 0x04
#define WATCH_MEDIA_VOLUME_UP 0x08
#define WATCH_MEDIA_VOLUME_DOWN 0x10
#define WATCH_MEDIA_MUTE 0x20
#define WATCH_MEDIA_STOP 0x40
bool watch_bt_media_key(uint8_t keys); /* press and release; false when nothing is connected */
void watch_bt_forget_all(void);  /* forgets every paired phone; they have to pair again */
bool watch_bt_radio_busy(void);           /* on, or still switching: the processor must not sleep */

/* ---- Phone: SIP calls over Wi-Fi ----------------------------------------- */

/*
 * One SIP account (UDP, G.711). When enabled and Wi-Fi is connected the watch registers with the server and
 * can then make and take calls with its own microphone and speaker. An incoming call lights the screen,
 * opens the "phone" app and buzzes. While the account is registered the processor does not sleep.
 */
typedef enum {
    WATCH_SIP_OFF,         /* switched off */
    WATCH_SIP_NO_ACCOUNT,  /* on, but no server or user saved */
    WATCH_SIP_NO_NETWORK,  /* on, waiting for Wi-Fi */
    WATCH_SIP_REGISTERING,
    WATCH_SIP_READY,       /* registered: calls can be made and received */
    WATCH_SIP_FAILED,      /* the server refused or does not answer; `reason` says why. Retried by itself. */
} watch_sip_reg_t;

typedef enum {
    WATCH_CALL_IDLE,
    WATCH_CALL_DIALING,   /* our call is on its way, no answer from the other side yet */
    WATCH_CALL_RINGING,   /* our call rings at the other side */
    WATCH_CALL_INCOMING,  /* someone calls us: answer or hang up */
    WATCH_CALL_ACTIVE,    /* talking */
    WATCH_CALL_ENDED,     /* just over; `reason` says how. Goes back to idle after a few seconds or at the next call. */
} watch_call_state_t;

typedef struct {
    watch_sip_reg_t reg;
    watch_call_state_t call;
    char peer[48];     /* number or name of the other side of the current or last call */
    char reason[48];   /* "Busy", "No answer", "Wrong password", ...; empty when there is nothing to say */
    uint32_t talk_ms;  /* time in WATCH_CALL_ACTIVE of the current or last call */
    bool muted;
    bool outgoing;     /* the current or last call was made by us */
} watch_sip_status_t;

void watch_sip_init(void); /* call at boot, after watch_wifi_init() */
void watch_sip_set_enabled(bool enable); /* saved across reboots, off by default */
bool watch_sip_is_enabled(void);
/* server is "host" or "host:port" (a name or an address). Saved across reboots; registers again at once. */
void watch_sip_set_account(const char *server, const char *user, const char *password);
void watch_sip_get_account(char *server, size_t server_len, char *user, size_t user_len); /* never the password */
void watch_sip_get_status(watch_sip_status_t *out);
/* ESP_ERR_INVALID_STATE when not registered or already in a call, ESP_ERR_INVALID_ARG for an empty number. */
esp_err_t watch_sip_call(const char *number);
void watch_sip_answer(void);
void watch_sip_hangup(void); /* ends, cancels or rejects, whatever the call is doing */
void watch_sip_set_muted(bool muted);
void watch_sip_dtmf(char digit);     /* 0-9 * # during a call, for menus */
int watch_sip_volume_get(void);      /* 0-100, saved */
void watch_sip_volume_set(int percent);
bool watch_sip_busy(void);           /* registered or in a call: the processor must not sleep */

/* ---- GPS (from the phone) ------------------------------------------------ */

/*
 * The watch has no GPS of its own: a phone sends its position over Bluetooth. The link feeds the fixes in here
 * and apps read them, together with the state of the flight that is worked out from them. All of this may be
 * called from any task.
 */
typedef struct {
    bool valid;
    double lat, lon;   /* degrees */
    float alt_m;       /* above sea level (or the phone's idea of it): only differences are used */
    float speed_kmh, course_deg, accuracy_m; /* accuracy 0 = unknown */
    int satellites;    /* 0 = unknown */
    int64_t time_ms;   /* unix time in ms, from the fix */
    int64_t age_ms;    /* since it was received; filled in by watch_gps_get() */
} watch_gps_fix_t;

void watch_gps_init(void); /* call at boot, after the other services */
/* A new fix, about once a second. One without a position (`valid` false, or no altitude) is dropped. */
void watch_gps_feed(const watch_gps_fix_t *fix);
/* False when there is no fix from the last 5 seconds; `out` is then the last one there was (`valid` false if none). */
bool watch_gps_get(watch_gps_fix_t *out);
/* An app wants positions (true) or is done with them (false); calls are counted, so pair them. */
void watch_gps_request(bool on);
/* Whether the phone should send positions: an app asked for them, or a flight is going on. */
bool watch_gps_wanted(void);
/* Feeds a made-up flight, over and over, for testing without a phone. Real fixes are dropped meanwhile.
   Switching it on or off resets the flight. */
void watch_gps_simulate(bool on);
bool watch_gps_simulated(void);

typedef enum {
    WATCH_FLIGHT_GROUND, /* waiting for a takeoff: faster than 12 km/h for 5 s, or watch_flight_set_takeoff() */
    WATCH_FLIGHT_FLYING,
    WATCH_FLIGHT_LANDED, /* the totals stay until the next takeoff or watch_flight_reset() */
} watch_flight_phase_t;

typedef struct {
    watch_flight_phase_t phase;
    float height_m;       /* above the takeoff point, filtered */
    float climb_ms;       /* m/s, positive = up, filtered */
    float course_deg;     /* direction of travel; keeps its value when standing still */
    uint32_t time_s;      /* flight time */
    float max_height_m, max_speed_kmh, distance_m;
    /* The takeoff point. Only when the phase is not WATCH_FLIGHT_GROUND. */
    double takeoff_lat, takeoff_lon;
    float takeoff_alt_m;
    float home_m, home_deg; /* straight distance and bearing back to it */
} watch_flight_t;

typedef struct {
    double lat, lon;
    float height_m; /* above the takeoff point */
} watch_track_point_t;

void watch_flight_get(watch_flight_t *out);
/* Makes the present position the takeoff point. On the ground this starts the flight; in the air only the point and
   the height reference move. False without a recent fix. */
bool watch_flight_set_takeoff(void);
/* Forgets the flight and waits for the next takeoff. A flight that was going on is saved first. */
void watch_flight_reset(void);
/* The track of the flight, oldest point first; returns the number written. A track of more than `max` points is
   thinned out evenly. After a landing or a reset it is also written to /sdcard/flights/ as a GPX file. */
int watch_flight_track(watch_track_point_t *out, int max);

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

/* ---- Countdown timer, alarms and alerts -------------------------------- */

/* One countdown timer. It keeps counting whatever app is open and rings with a full-screen alert. */
typedef enum {
    WATCH_TIMER_IDLE,
    WATCH_TIMER_RUNNING,
    WATCH_TIMER_PAUSED,
} watch_timer_state_t;

watch_timer_state_t watch_timer_state(void);
uint32_t watch_timer_length_s(void);
void watch_timer_set_length(uint32_t seconds); /* saved across reboots */
void watch_timer_start(void);                  /* from idle or paused */
void watch_timer_pause(void);
void watch_timer_cancel(void);
/* Idle: the set length. Paused or running: what is left. */
int64_t watch_timer_remaining_ms(void);

#define WATCH_ALARM_COUNT 4

typedef struct {
    uint8_t hour, minute; /* local time */
    uint8_t days;         /* bit 0 = Sunday ... bit 6 = Saturday; 0 = ring once, then switch off */
    bool enabled;
} watch_alarm_t;

watch_alarm_t watch_alarm_get(int index);
void watch_alarm_set(int index, const watch_alarm_t *alarm); /* saved across reboots */

/* A full-screen message over whatever is open, with vibration, until dismissed. Lights the screen. */
void watch_alert_show(const char *icon, const char *title, const char *text);
void watch_alert_dismiss(void);
bool watch_alert_active(void);

/* Used by the core itself. */
void watch_alerts_init(void);
void watch_alerts_poll(void);             /* rings what is due */
int64_t watch_alerts_next_due_ms(void);   /* INT64_MAX when nothing is set */
void watch_alerts_time_changed(void);

/* ---- Look -------------------------------------------------------------- */

/* For panels that cover the screen. An app's own screen already has the chosen background: leave it alone. */
#define WATCH_COLOR_BG lv_color_black() /* pure black: AMOLED pixels are off, and dark greys shimmer */
#define WATCH_COLOR_TEXT lv_color_white()
#define WATCH_COLOR_DIM lv_color_hex(0x9AA0A6)
#define WATCH_COLOR_ACCENT watch_color_accent() /* follows the theme */
#define WATCH_COLOR_GOOD lv_color_hex(0x35D07F)
#define WATCH_COLOR_SURFACE watch_color_surface() /* follows the theme */

/* Themes set the accent and surface colours; backgrounds fill every app's screen. Both are picked in Settings
   and saved. Apps read the colours when they build their screen, so a change shows after
   app_manager_reload() or when the next app opens. */
int watch_theme_count(void);
const char *watch_theme_name(int index);
int watch_theme_get(void);
void watch_theme_set(int index);
int watch_bg_count(void);
const char *watch_bg_name(int index);
int watch_bg_get(void);
void watch_bg_set(int index);
/* Paints the chosen background on a screen. The app manager does this for every app. */
void watch_bg_apply(lv_obj_t *screen);
lv_color_t watch_color_accent(void);
lv_color_t watch_color_surface(void);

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
