/*
 * Voice recorder: tap to record from the microphone to a WAV file on the SD card, with a level meter.
 * A second view lists the recordings on the card; tapping one plays it back through the speaker, with a
 * progress bar and a Stop button.
 */
#include <stdio.h>
#include <string.h>
#include "watch_core.h"

#define MAX_RECS 32

/* Record view */
static lv_obj_t *s_rec_view, *s_time, *s_meter, *s_status, *s_btn, *s_btn_label, *s_icon;
/* List / playback view */
static lv_obj_t *s_list_view, *s_list, *s_play_panel, *s_play_name, *s_play_bar, *s_play_time;
/* Action sheet + rename keyboard */
static lv_obj_t *s_action, *s_action_name, *s_kb_view, *s_kb_ta, *s_kb;
static lv_timer_t *s_timer;

static char s_names[MAX_RECS][WATCH_REC_NAME_MAX];
static int s_count;
static int s_sel = -1;

static void fmt_mmss(char *out, size_t n, uint32_t ms)
{
    uint32_t s = ms / 1000;
    snprintf(out, n, "%02u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
}

/* ---- Record view ------------------------------------------------------- */

static void show_record(void)
{
    bool rec = watch_recorder_state() == WATCH_REC_RECORDING;
    char t[8];
    fmt_mmss(t, sizeof(t), watch_recorder_elapsed_ms());
    lv_label_set_text(s_time, t);
    lv_bar_set_value(s_meter, rec ? watch_recorder_level() : 0, LV_ANIM_OFF);

    lv_label_set_text(s_btn_label, rec ? "Stop" : "Record");
    lv_obj_set_style_bg_color(s_btn, rec ? lv_color_hex(0xD93025) : WATCH_COLOR_GOOD, 0);
    lv_obj_set_style_text_color(s_icon, rec ? lv_color_hex(0xD93025) : WATCH_COLOR_DIM, 0);

    if (!rec) {
        const char *last = watch_recorder_last_file();
        if (last) {
            const char *slash = strrchr(last, '/');
            lv_label_set_text_fmt(s_status, "Saved %s", slash ? slash + 1 : last);
        }
    }
}

static void rec_btn_cb(lv_event_t *e)
{
    if (watch_recorder_state() == WATCH_REC_RECORDING) {
        lv_label_set_text(s_status, "Saving...");
        watch_recorder_stop();
    } else {
        esp_err_t err = watch_recorder_start();
        if (err == ESP_ERR_NOT_FOUND) {
            lv_label_set_text(s_status, "No SD card inserted");
        } else if (err != ESP_OK) {
            lv_label_set_text(s_status, "Microphone unavailable");
        } else {
            lv_label_set_text(s_status, "Recording to /sdcard");
        }
    }
    show_record();
}

/* ---- List / playback view --------------------------------------------- */

static void select_item_cb(lv_event_t *e);

static void populate_list(void)
{
    lv_obj_clean(s_list);
    s_count = watch_recordings_list(s_names, MAX_RECS);
    if (s_count == 0) {
        lv_obj_t *empty = lv_list_add_text(s_list, "No recordings yet");
        lv_obj_set_style_text_color(empty, WATCH_COLOR_DIM, 0);
        return;
    }
    for (int i = 0; i < s_count; i++) {
        lv_obj_t *btn = lv_list_add_button(s_list, LV_SYMBOL_AUDIO, s_names[i]);
        lv_obj_set_style_bg_color(btn, WATCH_COLOR_SURFACE, 0);
        lv_obj_set_style_text_color(btn, lv_color_white(), 0);
        lv_obj_set_style_text_font(btn, watch_font(20), 0);
        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(btn, select_item_cb, LV_EVENT_CLICKED, NULL);
    }
}

static void open_list(lv_event_t *e)
{
    populate_list();
    lv_obj_add_flag(s_rec_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_list_view, LV_OBJ_FLAG_HIDDEN);
}

static void close_list(lv_event_t *e)
{
    watch_player_stop();
    lv_obj_add_flag(s_list_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_action, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_kb_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_rec_view, LV_OBJ_FLAG_HIDDEN);
    show_record();
}

/* Tapping a recording opens an action sheet for it. */
static void select_item_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(btn);
    if (idx < 0 || idx >= s_count) {
        return;
    }
    s_sel = idx;
    lv_label_set_text(s_action_name, s_names[idx]);
    lv_obj_remove_flag(s_action, LV_OBJ_FLAG_HIDDEN);
}

static void act_close_cb(lv_event_t *e)
{
    lv_obj_add_flag(s_action, LV_OBJ_FLAG_HIDDEN);
}

static void act_play_cb(lv_event_t *e)
{
    if (s_sel < 0 || s_sel >= s_count) {
        return;
    }
    char path[300];
    snprintf(path, sizeof(path), "%s/%s", BOARD_SD_MOUNT, s_names[s_sel]);
    watch_player_play(path);
    lv_label_set_text(s_play_name, s_names[s_sel]);
    lv_obj_add_flag(s_action, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_play_panel, LV_OBJ_FLAG_HIDDEN);
}

static void act_delete_cb(lv_event_t *e)
{
    if (s_sel >= 0 && s_sel < s_count) {
        watch_recording_delete(s_names[s_sel]);
    }
    s_sel = -1;
    lv_obj_add_flag(s_action, LV_OBJ_FLAG_HIDDEN);
    populate_list();
}

static void act_rename_cb(lv_event_t *e)
{
    if (s_sel < 0 || s_sel >= s_count) {
        return;
    }
    /* Pre-fill the field with the name minus the .wav extension. */
    char base[WATCH_REC_NAME_MAX];
    strncpy(base, s_names[s_sel], sizeof(base) - 1);
    base[sizeof(base) - 1] = '\0';
    char *dot = strrchr(base, '.');
    if (dot) {
        *dot = '\0';
    }
    lv_textarea_set_text(s_kb_ta, base);
    lv_obj_add_flag(s_action, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_kb_view, LV_OBJ_FLAG_HIDDEN);
    lv_keyboard_set_textarea(s_kb, s_kb_ta);
}

static void kb_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        const char *txt = lv_textarea_get_text(s_kb_ta);
        if (txt && txt[0] && s_sel >= 0 && s_sel < s_count) {
            char newname[WATCH_REC_NAME_MAX];
            size_t len = strlen(txt);
            /* Ensure a .wav extension. */
            if (len > 4 && strcasecmp(txt + len - 4, ".wav") == 0) {
                snprintf(newname, sizeof(newname), "%s", txt);
            } else {
                snprintf(newname, sizeof(newname), "%.*s.wav", (int)(sizeof(newname) - 5), txt);
            }
            watch_recording_rename(s_names[s_sel], newname);
        }
        lv_obj_add_flag(s_kb_view, LV_OBJ_FLAG_HIDDEN);
        populate_list();
    } else if (code == LV_EVENT_CANCEL) {
        lv_obj_add_flag(s_kb_view, LV_OBJ_FLAG_HIDDEN);
    }
}

static void play_stop_cb(lv_event_t *e)
{
    watch_player_stop();
}

static void update_playback(void)
{
    bool playing = watch_player_state() == WATCH_PLAY_PLAYING;
    if (!playing) {
        lv_obj_add_flag(s_play_panel, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    uint32_t pos = watch_player_elapsed_ms(), total = watch_player_total_ms();
    lv_bar_set_range(s_play_bar, 0, total > 0 ? (int)total : 1);
    lv_bar_set_value(s_play_bar, (int)pos, LV_ANIM_OFF);
    char a[8], b[8];
    fmt_mmss(a, sizeof(a), pos);
    fmt_mmss(b, sizeof(b), total);
    lv_label_set_text_fmt(s_play_time, "%s / %s", a, b);
}

static void timer_cb(lv_timer_t *timer)
{
    if (!lv_obj_has_flag(s_rec_view, LV_OBJ_FLAG_HIDDEN)) {
        show_record();
    } else {
        update_playback();
    }
}

/* ---- Build ------------------------------------------------------------- */

static lv_obj_t *sheet_button(lv_obj_t *parent, const char *text, lv_color_t color, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, lv_pct(90), 52);
    lv_obj_set_style_radius(b, 26, 0);
    lv_obj_set_style_bg_color(b, color, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, watch_font(22), 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_center(l);
    return b;
}

static void build_action_sheet(lv_obj_t *parent)
{
    s_action = lv_obj_create(parent);
    lv_obj_set_size(s_action, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X, 330);
    lv_obj_align(s_action, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_action, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_radius(s_action, 22, 0);
    lv_obj_set_style_border_width(s_action, 0, 0);
    lv_obj_set_flex_flow(s_action, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_action, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_action, 12, 0);
    lv_obj_add_flag(s_action, LV_OBJ_FLAG_HIDDEN);

    s_action_name = lv_label_create(s_action);
    lv_obj_set_style_text_font(s_action_name, watch_font(20), 0);
    lv_obj_set_style_text_color(s_action_name, lv_color_white(), 0);
    lv_label_set_long_mode(s_action_name, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_action_name, lv_pct(90));
    lv_obj_set_style_text_align(s_action_name, LV_TEXT_ALIGN_CENTER, 0);

    sheet_button(s_action, LV_SYMBOL_PLAY "  Play", WATCH_COLOR_GOOD, act_play_cb);
    sheet_button(s_action, LV_SYMBOL_EDIT "  Rename", WATCH_COLOR_ACCENT, act_rename_cb);
    sheet_button(s_action, LV_SYMBOL_TRASH "  Delete", lv_color_hex(0xD93025), act_delete_cb);
    sheet_button(s_action, LV_SYMBOL_CLOSE "  Cancel", lv_color_hex(0x444444), act_close_cb);
}

static void build_rename_keyboard(lv_obj_t *parent)
{
    s_kb_view = lv_obj_create(parent);
    lv_obj_remove_style_all(s_kb_view);
    lv_obj_set_size(s_kb_view, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_kb_view, WATCH_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(s_kb_view, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_kb_view, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_kb_view, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *lbl = lv_label_create(s_kb_view);
    lv_label_set_text(lbl, "Rename recording");
    lv_obj_set_style_text_font(lbl, watch_font(22), 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y - 10);

    s_kb_ta = lv_textarea_create(s_kb_view);
    lv_textarea_set_one_line(s_kb_ta, true);
    lv_obj_set_width(s_kb_ta, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X);
    lv_obj_align(s_kb_ta, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y + 24);

    s_kb = lv_keyboard_create(s_kb_view);
    lv_keyboard_set_textarea(s_kb, s_kb_ta);
    lv_obj_add_event_cb(s_kb, kb_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_kb, kb_cb, LV_EVENT_CANCEL, NULL);
}

static void build_record_view(lv_obj_t *parent)
{
    s_rec_view = lv_obj_create(parent);
    lv_obj_remove_style_all(s_rec_view);
    lv_obj_set_size(s_rec_view, lv_pct(100), lv_pct(100));
    lv_obj_clear_flag(s_rec_view, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(s_rec_view);
    lv_label_set_text(title, "Recorder");
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_set_style_text_color(title, WATCH_COLOR_DIM, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y - 14);

    s_icon = lv_label_create(s_rec_view);
    lv_label_set_text(s_icon, LV_SYMBOL_AUDIO);
    lv_obj_set_style_text_font(s_icon, watch_font(40), 0);
    lv_obj_set_style_text_color(s_icon, WATCH_COLOR_DIM, 0);
    lv_obj_align(s_icon, LV_ALIGN_CENTER, 0, -140);

    s_time = lv_label_create(s_rec_view);
    lv_obj_set_style_text_font(s_time, watch_font(96), 0);
    lv_obj_align(s_time, LV_ALIGN_CENTER, 0, -64);

    s_meter = lv_bar_create(s_rec_view);
    lv_obj_set_size(s_meter, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X - 20, 16);
    lv_bar_set_range(s_meter, 0, 100);
    lv_obj_set_style_bg_color(s_meter, WATCH_COLOR_SURFACE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_meter, WATCH_COLOR_GOOD, LV_PART_INDICATOR);
    lv_obj_align(s_meter, LV_ALIGN_CENTER, 0, 8);

    s_status = lv_label_create(s_rec_view);
    lv_obj_set_style_text_font(s_status, watch_font(20), 0);
    lv_obj_set_style_text_color(s_status, WATCH_COLOR_DIM, 0);
    lv_obj_set_width(s_status, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_status, "Tap to record");
    lv_obj_align(s_status, LV_ALIGN_CENTER, 0, 44);

    s_btn = lv_button_create(s_rec_view);
    lv_obj_set_size(s_btn, 220, 84);
    lv_obj_set_style_radius(s_btn, 42, 0);
    lv_obj_set_style_bg_color(s_btn, WATCH_COLOR_GOOD, 0);
    lv_obj_set_style_shadow_width(s_btn, 0, 0);
    lv_obj_align(s_btn, LV_ALIGN_BOTTOM_MID, 0, -(WATCH_SAFE_PAD_Y + 64));
    lv_obj_add_event_cb(s_btn, rec_btn_cb, LV_EVENT_CLICKED, NULL);
    s_btn_label = lv_label_create(s_btn);
    lv_obj_set_style_text_font(s_btn_label, watch_font(28), 0);
    lv_obj_set_style_text_color(s_btn_label, lv_color_black(), 0);
    lv_obj_center(s_btn_label);

    lv_obj_t *list_btn = lv_button_create(s_rec_view);
    lv_obj_set_size(list_btn, 220, 50);
    lv_obj_set_style_radius(list_btn, 25, 0);
    lv_obj_set_style_bg_color(list_btn, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_shadow_width(list_btn, 0, 0);
    lv_obj_align(list_btn, LV_ALIGN_BOTTOM_MID, 0, -(WATCH_SAFE_PAD_Y + 4));
    lv_obj_add_event_cb(list_btn, open_list, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl = lv_label_create(list_btn);
    lv_label_set_text(lbl, LV_SYMBOL_LIST "  Recordings");
    lv_obj_set_style_text_font(lbl, watch_font(20), 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_obj_center(lbl);
}

static void build_list_view(lv_obj_t *parent)
{
    s_list_view = lv_obj_create(parent);
    lv_obj_remove_style_all(s_list_view);
    lv_obj_set_size(s_list_view, lv_pct(100), lv_pct(100));
    lv_obj_clear_flag(s_list_view, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_list_view, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *back = lv_button_create(s_list_view);
    lv_obj_set_size(back, 90, 44);
    lv_obj_set_style_radius(back, 22, 0);
    lv_obj_set_style_bg_color(back, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, WATCH_SAFE_PAD_X, WATCH_SAFE_PAD_Y - 18);
    lv_obj_add_event_cb(back, close_list, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(back);
    lv_label_set_text(bl, LV_SYMBOL_LEFT " Back");
    lv_obj_set_style_text_color(bl, lv_color_white(), 0);
    lv_obj_center(bl);

    lv_obj_t *title = lv_label_create(s_list_view);
    lv_label_set_text(title, "Recordings");
    lv_obj_set_style_text_font(title, watch_font(24), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y - 14);

    s_list = lv_list_create(s_list_view);
    lv_obj_set_size(s_list, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X, 250);
    lv_obj_align(s_list, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y + 30);
    lv_obj_set_style_bg_color(s_list, WATCH_COLOR_BG, 0);
    lv_obj_set_style_border_width(s_list, 0, 0);
    lv_obj_set_style_pad_row(s_list, 6, 0);

    /* Now-playing panel (hidden until a file is tapped). */
    s_play_panel = lv_obj_create(s_list_view);
    lv_obj_remove_style_all(s_play_panel);
    lv_obj_set_size(s_play_panel, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X, 120);
    lv_obj_align(s_play_panel, LV_ALIGN_BOTTOM_MID, 0, -(WATCH_SAFE_PAD_Y - 6));
    lv_obj_set_style_bg_color(s_play_panel, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(s_play_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_play_panel, 18, 0);
    lv_obj_clear_flag(s_play_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_play_panel, LV_OBJ_FLAG_HIDDEN);

    s_play_name = lv_label_create(s_play_panel);
    lv_obj_set_style_text_font(s_play_name, watch_font(20), 0);
    lv_obj_set_style_text_color(s_play_name, lv_color_white(), 0);
    lv_obj_align(s_play_name, LV_ALIGN_TOP_LEFT, 14, 10);

    s_play_bar = lv_bar_create(s_play_panel);
    lv_obj_set_size(s_play_bar, lv_pct(90), 10);
    lv_obj_align(s_play_bar, LV_ALIGN_CENTER, 0, 6);
    lv_obj_set_style_bg_color(s_play_bar, WATCH_COLOR_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_play_bar, WATCH_COLOR_ACCENT, LV_PART_INDICATOR);

    s_play_time = lv_label_create(s_play_panel);
    lv_obj_set_style_text_font(s_play_time, watch_font(18), 0);
    lv_obj_set_style_text_color(s_play_time, WATCH_COLOR_DIM, 0);
    lv_obj_align(s_play_time, LV_ALIGN_BOTTOM_LEFT, 14, -10);

    lv_obj_t *stop = lv_button_create(s_play_panel);
    lv_obj_set_size(stop, 90, 44);
    lv_obj_set_style_radius(stop, 22, 0);
    lv_obj_set_style_bg_color(stop, lv_color_hex(0xD93025), 0);
    lv_obj_set_style_shadow_width(stop, 0, 0);
    lv_obj_align(stop, LV_ALIGN_BOTTOM_RIGHT, -12, -8);
    lv_obj_add_event_cb(stop, play_stop_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sl = lv_label_create(stop);
    lv_label_set_text(sl, "Stop");
    lv_obj_set_style_text_color(sl, lv_color_white(), 0);
    lv_obj_center(sl);

    build_action_sheet(parent);
    build_rename_keyboard(parent);
}

static void create(lv_obj_t *screen)
{
    build_record_view(screen);
    build_list_view(screen);
    show_record();
    s_timer = lv_timer_create(timer_cb, 120, NULL);
}

static void destroy(void)
{
    watch_player_stop();
    lv_timer_delete(s_timer);
    s_timer = NULL;
    s_rec_view = s_time = s_meter = s_status = s_btn = s_btn_label = s_icon = NULL;
    s_list_view = s_list = s_play_panel = s_play_name = s_play_bar = s_play_time = NULL;
    s_action = s_action_name = s_kb_view = s_kb_ta = s_kb = NULL;
    s_count = 0;
    s_sel = -1;
}

const watch_app_t recorder_app = {
    .id = "recorder",
    .name = "Recorder",
    .icon = LV_SYMBOL_AUDIO,
    .create = create,
    .destroy = destroy,
};
