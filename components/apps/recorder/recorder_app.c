/* Voice recorder: tap to record from the microphone to a WAV file on the SD card, with a level meter. */
#include <stdio.h>
#include <string.h>
#include "watch_core.h"

static lv_obj_t *s_time, *s_meter, *s_status, *s_btn, *s_btn_label, *s_icon;
static lv_timer_t *s_timer;

static void show(void)
{
    bool rec = watch_recorder_state() == WATCH_REC_RECORDING;
    uint32_t s = watch_recorder_elapsed_ms() / 1000;
    lv_label_set_text_fmt(s_time, "%02u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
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

static void timer_cb(lv_timer_t *timer)
{
    show();
}

static void btn_cb(lv_event_t *e)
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
    show();
}

static void create(lv_obj_t *screen)
{
    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "Recorder");
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_set_style_text_color(title, WATCH_COLOR_DIM, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y - 14);

    s_icon = lv_label_create(screen);
    lv_label_set_text(s_icon, LV_SYMBOL_AUDIO);
    lv_obj_set_style_text_font(s_icon, watch_font(40), 0);
    lv_obj_set_style_text_color(s_icon, WATCH_COLOR_DIM, 0);
    lv_obj_align(s_icon, LV_ALIGN_CENTER, 0, -120);

    s_time = lv_label_create(screen);
    lv_obj_set_style_text_font(s_time, watch_font(96), 0);
    lv_obj_align(s_time, LV_ALIGN_CENTER, 0, -40);

    s_meter = lv_bar_create(screen);
    lv_obj_set_size(s_meter, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X - 20, 16);
    lv_bar_set_range(s_meter, 0, 100);
    lv_obj_set_style_bg_color(s_meter, WATCH_COLOR_SURFACE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_meter, WATCH_COLOR_GOOD, LV_PART_INDICATOR);
    lv_obj_align(s_meter, LV_ALIGN_CENTER, 0, 36);

    s_status = lv_label_create(screen);
    lv_obj_set_style_text_font(s_status, watch_font(20), 0);
    lv_obj_set_style_text_color(s_status, WATCH_COLOR_DIM, 0);
    lv_obj_set_width(s_status, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_WRAP);
    lv_obj_align(s_status, LV_ALIGN_CENTER, 0, 76);

    s_btn = lv_button_create(screen);
    lv_obj_set_size(s_btn, 220, 88);
    lv_obj_set_style_radius(s_btn, 44, 0);
    lv_obj_set_style_bg_color(s_btn, WATCH_COLOR_GOOD, 0);
    lv_obj_set_style_shadow_width(s_btn, 0, 0);
    lv_obj_align(s_btn, LV_ALIGN_BOTTOM_MID, 0, -(WATCH_SAFE_PAD_Y + 10));
    lv_obj_add_event_cb(s_btn, btn_cb, LV_EVENT_CLICKED, NULL);
    s_btn_label = lv_label_create(s_btn);
    lv_obj_set_style_text_font(s_btn_label, watch_font(28), 0);
    lv_obj_set_style_text_color(s_btn_label, lv_color_black(), 0);
    lv_obj_center(s_btn_label);

    show();
    s_timer = lv_timer_create(timer_cb, 120, NULL);
}

static void destroy(void)
{
    lv_timer_delete(s_timer);
    s_timer = NULL;
    s_time = s_meter = s_status = s_btn = s_btn_label = s_icon = NULL;
}

const watch_app_t recorder_app = {
    .id = "recorder",
    .name = "Recorder",
    .icon = LV_SYMBOL_AUDIO,
    .create = create,
    .destroy = destroy,
};
