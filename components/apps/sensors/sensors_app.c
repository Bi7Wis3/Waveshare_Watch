/* Sensors & I/O: live motion-sensor readings and the state of the buttons, touch and battery. */
#include <stdio.h>
#include "watch_core.h"

static lv_obj_t *s_accel, *s_gyro, *s_temp, *s_io;
static lv_timer_t *s_timer;

static void show(void)
{
    board_imu_data_t imu = {0};
    if (board_imu_present() && board_imu_read(&imu) == ESP_OK) {
        lv_label_set_text_fmt(s_accel, "Accel  x % .2f  y % .2f  z % .2f  g", imu.accel_g[0], imu.accel_g[1],
                              imu.accel_g[2]);
        lv_label_set_text_fmt(s_gyro, "Gyro  x % .0f  y % .0f  z % .0f  dps", imu.gyro_dps[0], imu.gyro_dps[1],
                              imu.gyro_dps[2]);
        lv_label_set_text_fmt(s_temp, "Sensor %.1f C   Steps today %u", imu.temp_c,
                              (unsigned)watch_steps_today());
    } else {
        lv_label_set_text(s_accel, "Motion sensor not found");
        lv_label_set_text(s_gyro, "");
        lv_label_set_text(s_temp, "");
    }

    int x, y;
    uint32_t presses = board_touch_stats(&x, &y);
    const board_power_status_t *p = watch_power_status();
    lv_label_set_text_fmt(s_io, "Button boot %d   pwr %d\nTouch %s   %u presses\nlast at %d, %d\nBattery %d%%  %d mV  %s",
                          board_button_pressed(BOARD_BUTTON_BOOT), board_button_pressed(BOARD_BUTTON_PWR),
                          board_touch_name(), (unsigned)presses, x, y, p->percent, p->millivolts,
                          p->usb_power ? "USB" : "battery");
}

static void timer_cb(lv_timer_t *timer)
{
    show();
}

static lv_obj_t *line(lv_obj_t *parent, int size, lv_color_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, watch_font(size), 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(label, lv_pct(100));
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    return label;
}

static void create(lv_obj_t *screen)
{
    lv_obj_t *page = lv_obj_create(screen);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, lv_pct(100), lv_pct(100));
    lv_obj_set_flex_flow(page, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(page, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(page, WATCH_SAFE_PAD_X - 6, 0);
    lv_obj_set_style_pad_top(page, WATCH_SAFE_PAD_Y - 14, 0);
    lv_obj_set_style_pad_bottom(page, WATCH_SAFE_PAD_Y, 0);
    lv_obj_set_style_pad_row(page, 14, 0);
    lv_obj_set_scroll_dir(page, LV_DIR_VER);

    lv_obj_t *title = lv_label_create(page);
    lv_label_set_text(title, "Sensors & I/O");
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_set_style_text_color(title, WATCH_COLOR_DIM, 0);

    s_accel = line(page, 20, WATCH_COLOR_TEXT);
    s_gyro = line(page, 20, WATCH_COLOR_TEXT);
    s_temp = line(page, 20, WATCH_COLOR_ACCENT);
    s_io = line(page, 20, WATCH_COLOR_DIM);

    show();
    s_timer = lv_timer_create(timer_cb, 200, NULL);
}

static void destroy(void)
{
    lv_timer_delete(s_timer);
    s_timer = NULL;
    s_accel = s_gyro = s_temp = s_io = NULL;
}

static void pause(void)
{
    lv_timer_pause(s_timer);
}

static void resume(void)
{
    lv_timer_resume(s_timer);
}

const watch_app_t sensors_app = {
    .id = "sensors",
    .name = "Sensors & I/O",
    .icon = LV_SYMBOL_EYE_OPEN,
    .create = create,
    .destroy = destroy,
    .pause = pause,
    .resume = resume,
};
