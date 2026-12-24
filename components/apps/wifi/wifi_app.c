/*
 * Wi-Fi: an on/off switch, a live status panel when connected, a scan of nearby networks, and an on-screen
 * keyboard to type a password. The connection itself lives in watch_core, so it survives leaving this app.
 */
#include <stdio.h>
#include <string.h>
#include "watch_core.h"

#define MAX_APS 16

enum { VIEW_MAIN, VIEW_SCAN, VIEW_PASSWORD };

static lv_obj_t *s_main, *s_scan_page, *s_pw_page;
static lv_obj_t *s_toggle, *s_status_box, *s_scan_list, *s_pw_field, *s_pw_title;
static lv_timer_t *s_timer;
static int s_view;
static char s_pending_ssid[33];

static const char *state_word(watch_wifi_state_t s)
{
    switch (s) {
    case WATCH_WIFI_CONNECTING: return "Connecting...";
    case WATCH_WIFI_CONNECTED:  return "Connected";
    case WATCH_WIFI_FAILED:     return "Not connected";
    case WATCH_WIFI_IDLE:       return "No network chosen";
    default:                    return "Off";
    }
}

/* Four bars' worth of label from an RSSI in dBm. */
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
    char text[200];
    if (st.state == WATCH_WIFI_CONNECTED) {
        snprintf(text, sizeof(text),
                 "%s\n\n" LV_SYMBOL_WIFI "  %s\nIP   %s\nSignal   %d dBm (%s)\nChannel   %d\nClock   %s",
                 st.ssid, state_word(st.state), st.ip, st.rssi, signal_word(st.rssi), st.channel,
                 st.time_synced ? "set from network" : "not yet synced");
    } else if (st.state == WATCH_WIFI_CONNECTING) {
        snprintf(text, sizeof(text), "%s\n\n%s", st.ssid[0] ? st.ssid : "", state_word(st.state));
    } else {
        snprintf(text, sizeof(text), "%s", state_word(st.state));
    }
    lv_label_set_text(lv_obj_get_child(s_status_box, 0), text);
}

static void toggle_cb(lv_event_t *e)
{
    watch_wifi_set_enabled(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
    show_status();
}

/* ---- Password entry ---------------------------------------------------- */

static void show_view(int view);

static void pw_ready_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        watch_wifi_set_credentials(s_pending_ssid, lv_textarea_get_text(s_pw_field));
        watch_wifi_set_enabled(true);
        lv_obj_add_state(s_toggle, LV_STATE_CHECKED);
        show_view(VIEW_MAIN);
    } else if (code == LV_EVENT_CANCEL) {
        show_view(VIEW_SCAN);
    }
}

static void ask_password(const char *ssid, bool open)
{
    strlcpy(s_pending_ssid, ssid, sizeof(s_pending_ssid));
    if (open) {
        watch_wifi_set_credentials(ssid, "");
        watch_wifi_set_enabled(true);
        lv_obj_add_state(s_toggle, LV_STATE_CHECKED);
        show_view(VIEW_MAIN);
        return;
    }
    lv_label_set_text_fmt(s_pw_title, "Password for\n%s", ssid);
    lv_textarea_set_text(s_pw_field, "");
    show_view(VIEW_PASSWORD);
}

/* ---- Scan -------------------------------------------------------------- */

static void pick_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    bool open = (bool)(intptr_t)lv_event_get_user_data(e);
    const char *ssid = lv_label_get_text(lv_obj_get_child(btn, 0));
    ask_password(ssid, open);
}

static void run_scan(void)
{
    lv_obj_clean(s_scan_list);
    lv_obj_t *busy = lv_label_create(s_scan_list);
    lv_label_set_text(busy, "Scanning...");
    lv_obj_set_style_text_color(busy, WATCH_COLOR_DIM, 0);
    lv_refr_now(NULL); /* paint "Scanning..." before the blocking scan */

    static watch_wifi_ap_t aps[MAX_APS];
    int n = watch_wifi_scan(aps, MAX_APS);
    lv_obj_clean(s_scan_list);
    if (n == 0) {
        lv_obj_t *none = lv_label_create(s_scan_list);
        lv_label_set_text(none, "No networks found");
        lv_obj_set_style_text_color(none, WATCH_COLOR_DIM, 0);
        return;
    }
    for (int i = 0; i < n; i++) {
        lv_obj_t *row = lv_button_create(s_scan_list);
        lv_obj_set_width(row, lv_pct(100));
        lv_obj_set_style_radius(row, 36, 0);
        lv_obj_set_style_bg_color(row, WATCH_COLOR_SURFACE, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_add_event_cb(row, pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)aps[i].open);
        lv_obj_t *name = lv_label_create(row);
        lv_label_set_text(name, aps[i].ssid);
        lv_obj_set_style_text_font(name, watch_font(20), 0);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 4, 0);
        lv_obj_t *icon = lv_label_create(row);
        lv_label_set_text(icon, aps[i].open ? signal_word(aps[i].rssi) : LV_SYMBOL_WIFI);
        lv_obj_set_style_text_font(icon, watch_font(20), 0);
        lv_obj_set_style_text_color(icon, WATCH_COLOR_DIM, 0);
        lv_obj_align(icon, LV_ALIGN_RIGHT_MID, -4, 0);
    }
}

static void scan_cb(lv_event_t *e)
{
    show_view(VIEW_SCAN);
    run_scan();
}

/* ---- Layout ------------------------------------------------------------ */

static void show_view(int view)
{
    s_view = view;
    lv_obj_t *views[] = {s_main, s_scan_page, s_pw_page};
    for (int i = 0; i < 3; i++) {
        if (i == view) {
            lv_obj_remove_flag(views[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(views[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (view == VIEW_MAIN) {
        show_status();
    }
}

static lv_obj_t *column(lv_obj_t *screen, const char *title_text)
{
    lv_obj_t *box = lv_obj_create(screen);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, lv_pct(100), lv_pct(100));
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(box, WATCH_SAFE_PAD_X, 0);
    lv_obj_set_style_pad_top(box, WATCH_SAFE_PAD_Y - 14, 0);
    lv_obj_set_style_pad_bottom(box, WATCH_SAFE_PAD_Y, 0);
    lv_obj_set_style_pad_row(box, 16, 0);
    lv_obj_set_scroll_dir(box, LV_DIR_VER);
    lv_obj_t *title = lv_label_create(box);
    lv_label_set_text(title, title_text);
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_set_style_text_color(title, WATCH_COLOR_DIM, 0);
    return box;
}

static lv_obj_t *pill(lv_obj_t *parent, const char *text, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_width(btn, lv_pct(100));
    lv_obj_set_height(btn, 68);
    lv_obj_set_style_radius(btn, 34, 0);
    lv_obj_set_style_bg_color(btn, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, watch_font(20), 0);
    lv_obj_center(label);
    return btn;
}

static void create(lv_obj_t *screen)
{
    /* Main view: switch, status, scan button. */
    s_main = column(screen, "Wi-Fi");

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

    s_status_box = lv_obj_create(s_main);
    lv_obj_remove_style_all(s_status_box);
    lv_obj_set_size(s_status_box, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_t *status_label = lv_label_create(s_status_box);
    lv_obj_set_style_text_font(status_label, watch_font(20), 0);
    lv_obj_set_width(status_label, lv_pct(100));
    lv_label_set_long_mode(status_label, LV_LABEL_LONG_WRAP);

    pill(s_main, "Choose a network", scan_cb);

    /* Scan view. */
    s_scan_page = column(screen, "Networks");
    s_scan_list = lv_obj_create(s_scan_page);
    lv_obj_remove_style_all(s_scan_list);
    lv_obj_set_size(s_scan_list, lv_pct(100), lv_pct(100));
    lv_obj_set_flex_flow(s_scan_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_scan_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_scan_list, 10, 0);
    lv_obj_set_scroll_dir(s_scan_list, LV_DIR_VER);

    /* Password view: a field and a keyboard. */
    s_pw_page = lv_obj_create(screen);
    lv_obj_remove_style_all(s_pw_page);
    lv_obj_set_size(s_pw_page, lv_pct(100), lv_pct(100));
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
    s_timer = lv_timer_create((lv_timer_cb_t)show_status, 2000, NULL);
}

static void destroy(void)
{
    lv_timer_delete(s_timer);
    s_timer = NULL;
    s_main = s_scan_page = s_pw_page = NULL;
}

/* Swiping right backs out of a sub-view instead of leaving the app. */
static bool on_gesture(lv_dir_t dir)
{
    if (dir == LV_DIR_RIGHT && s_view != VIEW_MAIN) {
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
