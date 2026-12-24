/*
 * Sensors & I/O: a live view of the motion sensor and the watch's inputs.
 *  - a bubble level driven by the accelerometer (how the watch is tilted)
 *  - a scrolling chart of the three accelerometer axes
 *  - numeric accel / gyro / temperature readouts
 *  - the state of the buttons, touch and battery
 */
#include <stdio.h>
#include "watch_core.h"

#define CHART_POINTS 60
#define LEVEL_RING 150 /* diameter of the level circle */
#define LEVEL_DOT 34
#define LEVEL_TRAVEL ((LEVEL_RING - LEVEL_DOT) / 2)
#define LEVEL_GAIN 3.0f /* amplify small tilts: the dot reaches the edge at about 20 degrees */

static lv_obj_t *s_level_dot, *s_chart, *s_readout, *s_io;
static lv_chart_series_t *s_sx, *s_sy, *s_sz;
static lv_timer_t *s_timer;

static int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static void show(void)
{
    board_imu_data_t imu = {0};
    if (!board_imu_present() || board_imu_read(&imu) != ESP_OK) {
        lv_label_set_text(s_readout, "Motion sensor not found");
        return;
    }

    /* Bubble level: the dot slides with the tilt. The sensor sits 90 degrees from the screen, so screen X
       comes from accel Y (roll); screen Y comes from accel X with the sign flipped (pitch). */
    int dx = clampi((int)(imu.accel_g[1] * LEVEL_TRAVEL * LEVEL_GAIN), -LEVEL_TRAVEL, LEVEL_TRAVEL);
    int dy = clampi((int)(-imu.accel_g[0] * LEVEL_TRAVEL * LEVEL_GAIN), -LEVEL_TRAVEL, LEVEL_TRAVEL);
    lv_obj_align(s_level_dot, LV_ALIGN_CENTER, dx, dy);
    bool flat = dx * dx + dy * dy < (LEVEL_TRAVEL / 5) * (LEVEL_TRAVEL / 5);
    lv_obj_set_style_bg_color(s_level_dot, flat ? WATCH_COLOR_GOOD : WATCH_COLOR_ACCENT, 0);

    /* Chart: accelerometer in milli-g, the three axes scrolling left. */
    lv_chart_set_next_value(s_chart, s_sx, (int)(imu.accel_g[0] * 1000));
    lv_chart_set_next_value(s_chart, s_sy, (int)(imu.accel_g[1] * 1000));
    lv_chart_set_next_value(s_chart, s_sz, (int)(imu.accel_g[2] * 1000));

    lv_label_set_text_fmt(s_readout,
                          "accel  %+.2f  %+.2f  %+.2f g\n"
                          "gyro  %+.0f  %+.0f  %+.0f dps\n"
                          "%.1f C   %u steps today",
                          imu.accel_g[0], imu.accel_g[1], imu.accel_g[2], imu.gyro_dps[0], imu.gyro_dps[1],
                          imu.gyro_dps[2], imu.temp_c, (unsigned)watch_steps_today());

    int x, y;
    uint32_t presses = board_touch_stats(&x, &y);
    const board_power_status_t *p = watch_power_status();
    lv_label_set_text_fmt(s_io, "boot %d   pwr %d   touch %u @ %d,%d\nbattery %d%%  %d mV  %s",
                          board_button_pressed(BOARD_BUTTON_BOOT), board_button_pressed(BOARD_BUTTON_PWR),
                          (unsigned)presses, x, y, p->percent, p->millivolts, p->usb_power ? "USB" : "batt");
}

static void timer_cb(lv_timer_t *timer)
{
    show();
}

static lv_obj_t *legend(lv_obj_t *parent, const char *text, lv_color_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, watch_font(20), 0);
    lv_obj_set_style_text_color(label, color, 0);
    return label;
}

static void create(lv_obj_t *screen)
{
    lv_obj_t *page = lv_obj_create(screen);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, lv_pct(100), lv_pct(100));
    lv_obj_set_flex_flow(page, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(page, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(page, WATCH_SAFE_PAD_X - 10, 0);
    lv_obj_set_style_pad_top(page, WATCH_SAFE_PAD_Y - 18, 0);
    lv_obj_set_style_pad_bottom(page, WATCH_SAFE_PAD_Y, 0);
    lv_obj_set_style_pad_row(page, 12, 0);
    lv_obj_set_scroll_dir(page, LV_DIR_VER);

    lv_obj_t *title = lv_label_create(page);
    lv_label_set_text(title, "Sensors & I/O");
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_set_style_text_color(title, WATCH_COLOR_DIM, 0);

    /* Bubble level. */
    lv_obj_t *ring = lv_obj_create(page);
    lv_obj_remove_style_all(ring);
    lv_obj_set_size(ring, LEVEL_RING, LEVEL_RING);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(ring, 3, 0);
    lv_obj_set_style_border_color(ring, WATCH_COLOR_SURFACE, 0);
    lv_obj_remove_flag(ring, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *cross = lv_obj_create(ring); /* a small centre target */
    lv_obj_remove_style_all(cross);
    lv_obj_set_size(cross, LEVEL_DOT + 8, LEVEL_DOT + 8);
    lv_obj_set_style_radius(cross, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(cross, 2, 0);
    lv_obj_set_style_border_color(cross, WATCH_COLOR_SURFACE, 0);
    lv_obj_center(cross);
    s_level_dot = lv_obj_create(ring);
    lv_obj_remove_style_all(s_level_dot);
    lv_obj_set_size(s_level_dot, LEVEL_DOT, LEVEL_DOT);
    lv_obj_set_style_radius(s_level_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_level_dot, WATCH_COLOR_GOOD, 0);
    lv_obj_set_style_bg_opa(s_level_dot, LV_OPA_COVER, 0);
    lv_obj_center(s_level_dot);

    /* Accelerometer chart. */
    s_chart = lv_chart_create(page);
    lv_obj_set_size(s_chart, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X, 150);
    lv_chart_set_type(s_chart, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(s_chart, CHART_POINTS);
    lv_chart_set_range(s_chart, LV_CHART_AXIS_PRIMARY_Y, -1200, 1200);
    lv_chart_set_update_mode(s_chart, LV_CHART_UPDATE_MODE_SHIFT);
    lv_chart_set_div_line_count(s_chart, 3, 0);
    lv_obj_set_style_bg_color(s_chart, WATCH_COLOR_BG, 0);
    lv_obj_set_style_border_width(s_chart, 0, 0);
    lv_obj_set_style_line_color(s_chart, WATCH_COLOR_SURFACE, LV_PART_MAIN);
    lv_obj_set_style_size(s_chart, 0, 0, LV_PART_INDICATOR); /* no point markers */
    lv_obj_set_style_line_width(s_chart, 2, LV_PART_ITEMS);
    s_sx = lv_chart_add_series(s_chart, lv_palette_main(LV_PALETTE_RED), LV_CHART_AXIS_PRIMARY_Y);
    s_sy = lv_chart_add_series(s_chart, lv_palette_main(LV_PALETTE_GREEN), LV_CHART_AXIS_PRIMARY_Y);
    s_sz = lv_chart_add_series(s_chart, lv_palette_main(LV_PALETTE_BLUE), LV_CHART_AXIS_PRIMARY_Y);

    lv_obj_t *legend_row = lv_obj_create(page);
    lv_obj_remove_style_all(legend_row);
    lv_obj_set_size(legend_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(legend_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(legend_row, 18, 0);
    legend(legend_row, "X", lv_palette_main(LV_PALETTE_RED));
    legend(legend_row, "Y", lv_palette_main(LV_PALETTE_GREEN));
    legend(legend_row, "Z", lv_palette_main(LV_PALETTE_BLUE));

    s_readout = lv_label_create(page);
    lv_obj_set_style_text_font(s_readout, watch_font(20), 0);
    lv_obj_set_style_text_align(s_readout, LV_TEXT_ALIGN_CENTER, 0);

    s_io = lv_label_create(page);
    lv_obj_set_style_text_font(s_io, watch_font(20), 0);
    lv_obj_set_style_text_color(s_io, WATCH_COLOR_DIM, 0);
    lv_obj_set_style_text_align(s_io, LV_TEXT_ALIGN_CENTER, 0);

    show();
    s_timer = lv_timer_create(timer_cb, 100, NULL);
}

static void destroy(void)
{
    lv_timer_delete(s_timer);
    s_timer = NULL;
    s_level_dot = s_chart = s_readout = s_io = NULL;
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
