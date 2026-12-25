/* Bluetooth: an on/off switch, what is connected, and a way to forget paired phones. */
#include "watch_core.h"

static lv_obj_t *s_toggle, *s_status, *s_hint, *s_forget_label;
static lv_timer_t *s_timer;
static uint32_t s_forgot_at; /* when "Forget" was pressed, to show a word of thanks for a moment */

static void show_status(void)
{
    bool on = watch_bt_is_enabled();
    lv_obj_set_state(s_toggle, LV_STATE_CHECKED, on);
    if (!on) {
        lv_label_set_text(s_status, "Off");
        lv_obj_set_style_text_color(s_status, WATCH_COLOR_DIM, 0);
        lv_label_set_text(s_hint, "Switch on to let a phone find\nthe watch.");
    } else if (watch_bt_is_connected()) {
        lv_label_set_text(s_status, "Connected");
        lv_obj_set_style_text_color(s_status, WATCH_COLOR_GOOD, 0);
        lv_label_set_text(s_hint, "A phone or computer is connected.");
    } else {
        lv_label_set_text(s_status, "On, waiting for a phone");
        lv_obj_set_style_text_color(s_status, WATCH_COLOR_TEXT, 0);
        lv_label_set_text_fmt(s_hint, "Look for \"%s\" on the phone.\nThe watch does not sleep while\nBluetooth is on.", watch_bt_name());
    }
    if (s_forgot_at && lv_tick_elaps(s_forgot_at) > 2500) {
        s_forgot_at = 0;
        lv_label_set_text(s_forget_label, "Forget paired phones");
    }
}

static void timer_cb(lv_timer_t *timer)
{
    show_status();
}

static void toggle_cb(lv_event_t *e)
{
    watch_bt_set_enabled(lv_obj_has_state(s_toggle, LV_STATE_CHECKED));
    show_status();
}

static void forget_cb(lv_event_t *e)
{
    watch_bt_forget_all();
    s_forgot_at = lv_tick_get();
    lv_label_set_text(s_forget_label, "Forgotten");
}

static void create(lv_obj_t *screen)
{
    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "Bluetooth");
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, WATCH_SAFE_PAD_X + 6, WATCH_SAFE_PAD_Y - 4);

    s_toggle = lv_switch_create(screen);
    lv_obj_set_size(s_toggle, 72, 40);
    lv_obj_align(s_toggle, LV_ALIGN_TOP_RIGHT, -(WATCH_SAFE_PAD_X + 6), WATCH_SAFE_PAD_Y - 10);
    lv_obj_set_style_bg_color(s_toggle, lv_color_hex(0x5F6368), 0);
    lv_obj_set_style_bg_color(s_toggle, WATCH_COLOR_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_add_event_cb(s_toggle, toggle_cb, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *icon = lv_label_create(screen);
    lv_label_set_text(icon, LV_SYMBOL_BLUETOOTH);
    lv_obj_set_style_text_font(icon, watch_font(80), 0);
    lv_obj_set_style_text_color(icon, WATCH_COLOR_ACCENT, 0);
    lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 108);

    s_status = lv_label_create(screen);
    lv_obj_set_style_text_font(s_status, watch_font(28), 0);
    lv_obj_align(s_status, LV_ALIGN_TOP_MID, 0, 212);

    s_hint = lv_label_create(screen);
    lv_obj_set_style_text_font(s_hint, watch_font(20), 0);
    lv_obj_set_style_text_color(s_hint, WATCH_COLOR_DIM, 0);
    lv_obj_set_style_text_align(s_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_hint, LV_ALIGN_TOP_MID, 0, 256);

    lv_obj_t *forget = lv_button_create(screen);
    lv_obj_set_size(forget, 280, 64);
    lv_obj_set_style_radius(forget, 32, 0);
    lv_obj_set_style_bg_color(forget, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_shadow_width(forget, 0, 0);
    lv_obj_align(forget, LV_ALIGN_BOTTOM_MID, 0, -(WATCH_SAFE_PAD_Y + 16));
    lv_obj_add_event_cb(forget, forget_cb, LV_EVENT_CLICKED, NULL);
    s_forget_label = lv_label_create(forget);
    lv_label_set_text(s_forget_label, "Forget paired phones");
    lv_obj_set_style_text_font(s_forget_label, watch_font(20), 0);
    lv_obj_center(s_forget_label);

    s_forgot_at = 0;
    s_timer = lv_timer_create(timer_cb, 1000, NULL);
    show_status();
}

static void destroy(void)
{
    lv_timer_delete(s_timer);
    s_timer = NULL;
    s_toggle = s_status = s_hint = s_forget_label = NULL;
}

const watch_app_t bluetooth_app = {
    .id = "bluetooth",
    .name = "Bluetooth",
    .icon = LV_SYMBOL_BLUETOOTH,
    .create = create,
    .destroy = destroy,
};
