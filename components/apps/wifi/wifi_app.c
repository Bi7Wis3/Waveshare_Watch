/*
 * Wi-Fi: an on/off switch, a live status line, and a list of nearby networks that is scanned automatically
 * when the app opens. Tap a network to join it, typing the password on an on-screen keyboard. The connection
 * itself lives in watch_core, so it survives leaving this app.
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "watch_core.h"

#define MAX_APS 16

enum { VIEW_MAIN, VIEW_PASSWORD };

static lv_obj_t *s_main, *s_pw_page;
static lv_obj_t *s_toggle, *s_status, *s_list, *s_pw_field, *s_pw_title;
static lv_timer_t *s_timer;
static int s_view;
static char s_pending_ssid[33];

static const char *state_word(watch_wifi_state_t s)
{
    switch (s) {
    case WATCH_WIFI_CONNECTING: return "Connecting...";
    case WATCH_WIFI_CONNECTED:  return "Connected";
    case WATCH_WIFI_FAILED:     return "Not connected";
    case WATCH_WIFI_IDLE:       return "On";
    default:                    return "Off";
    }
}

static const char *signal_word(int rssi)
{
    if (rssi >= -55) return "excellent";
    if (rssi >= -67) return "good";
    if (rssi >= -78) return "fair";
    return "weak";
}

static void show_status(void)
{
    watch_wifi_status_t st;
    watch_wifi_get_status(&st);
    if (st.state == WATCH_WIFI_CONNECTED) {
        lv_label_set_text_fmt(s_status, LV_SYMBOL_WIFI " %s\nIP %s   %d dBm (%s)%s", st.ssid, st.ip, st.rssi,
                              signal_word(st.rssi), st.time_synced ? "\nTime synced" : "");
    } else if (st.state == WATCH_WIFI_CONNECTING) {
        lv_label_set_text_fmt(s_status, "%s\n%s", st.ssid, state_word(st.state));
    } else {
        lv_label_set_text(s_status, state_word(st.state));
    }
}

static void show_view(int view)
{
    s_view = view;
    lv_obj_t *views[] = {s_main, s_pw_page};
    for (int i = 0; i < 2; i++) {
        if (i == view) {
            lv_obj_remove_flag(views[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(views[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* ---- Password entry ---------------------------------------------------- */

static void pw_ready_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        watch_wifi_set_credentials(s_pending_ssid, lv_textarea_get_text(s_pw_field));
        watch_wifi_set_enabled(true);
        lv_obj_add_state(s_toggle, LV_STATE_CHECKED);
        show_view(VIEW_MAIN);
        show_status();
    } else if (code == LV_EVENT_CANCEL) {
        show_view(VIEW_MAIN);
    }
}

static void ask_password(const char *ssid, bool open)
{
    strlcpy(s_pending_ssid, ssid, sizeof(s_pending_ssid));
    if (open) {
        watch_wifi_set_credentials(ssid, "");
        watch_wifi_set_enabled(true);
        lv_obj_add_state(s_toggle, LV_STATE_CHECKED);
        show_status();
        return;
    }
    lv_label_set_text_fmt(s_pw_title, "Password for\n%s", ssid);
    lv_textarea_set_text(s_pw_field, "");
    show_view(VIEW_PASSWORD);
}

/* ---- Network list ------------------------------------------------------ */

static void pick_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    bool open = (bool)(intptr_t)lv_event_get_user_data(e);
    const char *ssid = lv_label_get_text(lv_obj_get_child(btn, 0));
    if (!open && watch_wifi_connect_known(ssid)) { /* joined before: the password is remembered */
        lv_obj_add_state(s_toggle, LV_STATE_CHECKED);
        show_status();
        return;
    }
    ask_password(ssid, open);
}

/* Holding a network asks for its password again, for when it has changed. */
static void pick_long_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    bool open = (bool)(intptr_t)lv_event_get_user_data(e);
    if (!open) {
        lv_indev_t *indev = lv_indev_active();
        if (indev) {
            lv_indev_wait_release(indev);
        }
        ask_password(lv_label_get_text(lv_obj_get_child(btn, 0)), false);
    }
}

/* The scan takes seconds, so it runs in a task of its own and the screen stays alive. */
enum { SCAN_IDLE, SCAN_RUNNING, SCAN_DONE };
static volatile int s_scan_state;
static watch_wifi_ap_t s_aps[MAX_APS];
static int s_ap_count;
static lv_timer_t *s_scan_timer;

static void scan_task(void *arg)
{
    int n = watch_wifi_scan(s_aps, MAX_APS);
    if (n == 0) {
        n = watch_wifi_scan(s_aps, MAX_APS); /* one scan can miss everything: look again before saying so */
    }
    s_ap_count = n;
    s_scan_state = SCAN_DONE;
    vTaskDelete(NULL);
}

static void list_note(const char *text)
{
    lv_obj_clean(s_list);
    lv_obj_t *note = lv_label_create(s_list);
    lv_label_set_text(note, text);
    lv_obj_set_style_text_color(note, WATCH_COLOR_DIM, 0);
}

static void show_networks(void)
{
    if (!watch_wifi_is_enabled()) {
        list_note("Switch Wi-Fi on to see networks"); /* off means off: nothing is scanned */
        return;
    }
    if (s_ap_count == 0) {
        list_note("No networks found");
        return;
    }
    lv_obj_clean(s_list);
    for (int i = 0; i < s_ap_count; i++) {
        lv_obj_t *row = lv_button_create(s_list);
        lv_obj_set_size(row, lv_pct(100), 64); /* explicit height: children are aligned, not laid out */
        lv_obj_set_style_radius(row, 32, 0);
        lv_obj_set_style_bg_color(row, WATCH_COLOR_SURFACE, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_add_event_cb(row, pick_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)s_aps[i].open);
        lv_obj_add_event_cb(row, pick_long_cb, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)s_aps[i].open);
        lv_obj_t *name = lv_label_create(row);
        lv_label_set_text(name, s_aps[i].ssid);
        lv_obj_set_style_text_font(name, watch_font(20), 0);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 8, 0);
        lv_obj_t *icon = lv_label_create(row);
        lv_label_set_text(icon, s_aps[i].open ? signal_word(s_aps[i].rssi)
                                : watch_wifi_known(s_aps[i].ssid) ? LV_SYMBOL_OK "  " LV_SYMBOL_WIFI : LV_SYMBOL_WIFI);
        lv_obj_set_style_text_font(icon, watch_font(20), 0);
        lv_obj_set_style_text_color(icon, WATCH_COLOR_DIM, 0);
        lv_obj_align(icon, LV_ALIGN_RIGHT_MID, -8, 0);
    }
}

static void run_scan(void)
{
    if (!watch_wifi_is_enabled()) {
        show_networks();
        return;
    }
    list_note("Scanning...");
    if (s_scan_state == SCAN_RUNNING) {
        return; /* its result is shown when it arrives */
    }
    s_scan_state = SCAN_RUNNING;
    if (xTaskCreate(scan_task, "wifi_scan", 4096, NULL, 4, NULL) != pdPASS) {
        s_scan_state = SCAN_IDLE;
        list_note("Could not scan");
    }
}

static void scan_timer_cb(lv_timer_t *timer)
{
    if (s_scan_state == SCAN_DONE) {
        s_scan_state = SCAN_IDLE;
        show_networks();
    }
}

static void rescan_cb(lv_event_t *e)
{
    run_scan();
}

static void toggle_cb(lv_event_t *e)
{
    bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    watch_wifi_set_enabled(on);
    show_status();
    run_scan(); /* fills the list, or empties it when switched off */
}

/* ---- Layout ------------------------------------------------------------ */

static void create(lv_obj_t *screen)
{
    s_main = lv_obj_create(screen);
    lv_obj_remove_style_all(s_main);
    lv_obj_set_size(s_main, lv_pct(100), lv_pct(100));
    lv_obj_set_flex_flow(s_main, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_main, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(s_main, WATCH_SAFE_PAD_X, 0);
    lv_obj_set_style_pad_top(s_main, WATCH_SAFE_PAD_Y - 14, 0);
    lv_obj_set_style_pad_bottom(s_main, WATCH_SAFE_PAD_Y, 0);
    lv_obj_set_style_pad_row(s_main, 12, 0);
    lv_obj_set_scroll_dir(s_main, LV_DIR_VER);

    lv_obj_t *switch_row = lv_obj_create(s_main);
    lv_obj_remove_style_all(switch_row);
    lv_obj_set_size(switch_row, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_t *switch_label = lv_label_create(switch_row);
    lv_label_set_text(switch_label, "Wi-Fi");
    lv_obj_set_style_text_font(switch_label, watch_font(28), 0);
    lv_obj_align(switch_label, LV_ALIGN_LEFT_MID, 0, 0);
    s_toggle = lv_switch_create(switch_row);
    lv_obj_set_size(s_toggle, 72, 40);
    lv_obj_set_style_bg_color(s_toggle, lv_color_hex(0x5F6368), 0);
    lv_obj_set_style_bg_color(s_toggle, WATCH_COLOR_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_align(s_toggle, LV_ALIGN_RIGHT_MID, 0, 0);
    if (watch_wifi_is_enabled()) {
        lv_obj_add_state(s_toggle, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(s_toggle, toggle_cb, LV_EVENT_VALUE_CHANGED, NULL);

    s_status = lv_label_create(s_main);
    lv_obj_set_style_text_font(s_status, watch_font(20), 0);
    lv_obj_set_width(s_status, lv_pct(100));
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *heading = lv_label_create(s_main);
    lv_label_set_text(heading, "Networks");
    lv_obj_set_style_text_font(heading, watch_font(20), 0);
    lv_obj_set_style_text_color(heading, WATCH_COLOR_DIM, 0);

    s_list = lv_obj_create(s_main);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_width(s_list, lv_pct(100));
    lv_obj_set_height(s_list, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_list, 10, 0);

    lv_obj_t *rescan = lv_button_create(s_main);
    lv_obj_set_size(rescan, lv_pct(100), 60);
    lv_obj_set_style_radius(rescan, 30, 0);
    lv_obj_set_style_bg_color(rescan, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_shadow_width(rescan, 0, 0);
    lv_obj_add_event_cb(rescan, rescan_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *rescan_label = lv_label_create(rescan);
    lv_label_set_text(rescan_label, LV_SYMBOL_REFRESH "  Rescan");
    lv_obj_set_style_text_font(rescan_label, watch_font(20), 0);
    lv_obj_center(rescan_label);

    /* Password view: a field and a keyboard. */
    s_pw_page = lv_obj_create(screen);
    lv_obj_remove_style_all(s_pw_page);
    lv_obj_set_size(s_pw_page, lv_pct(100), lv_pct(100));
    lv_obj_add_flag(s_pw_page, LV_OBJ_FLAG_HIDDEN);
    s_pw_title = lv_label_create(s_pw_page);
    lv_obj_set_style_text_font(s_pw_title, watch_font(20), 0);
    lv_obj_set_style_text_color(s_pw_title, WATCH_COLOR_DIM, 0);
    lv_obj_set_style_text_align(s_pw_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_pw_title, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y - 24);
    s_pw_field = lv_textarea_create(s_pw_page);
    lv_textarea_set_one_line(s_pw_field, true);
    lv_textarea_set_password_mode(s_pw_field, true);
    lv_textarea_set_placeholder_text(s_pw_field, "password");
    lv_obj_set_width(s_pw_field, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X);
    lv_obj_align(s_pw_field, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y + 20);
    lv_obj_t *kb = lv_keyboard_create(s_pw_page);
    lv_keyboard_set_textarea(kb, s_pw_field);
    lv_obj_set_height(kb, lv_pct(55));
    lv_obj_remove_flag(kb, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(kb, pw_ready_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(kb, pw_ready_cb, LV_EVENT_CANCEL, NULL);

    show_view(VIEW_MAIN);
    show_status();
    run_scan(); /* show nearby networks straight away */
    s_timer = lv_timer_create((lv_timer_cb_t)show_status, 2000, NULL);
    s_scan_timer = lv_timer_create(scan_timer_cb, 200, NULL);
}

static void destroy(void)
{
    lv_timer_delete(s_timer);
    lv_timer_delete(s_scan_timer);
    s_timer = s_scan_timer = NULL;
    s_main = s_pw_page = NULL;
}

/* Swiping right in the password view backs out to the list instead of leaving the app. */
static bool on_gesture(lv_dir_t dir)
{
    if (dir == LV_DIR_RIGHT && s_view == VIEW_PASSWORD) {
        show_view(VIEW_MAIN);
        return true;
    }
    return false;
}

const watch_app_t wifi_app = {
    .id = "wifi",
    .name = "Wi-Fi",
    .icon = LV_SYMBOL_WIFI,
    .create = create,
    .destroy = destroy,
    .on_gesture = on_gesture,
};
