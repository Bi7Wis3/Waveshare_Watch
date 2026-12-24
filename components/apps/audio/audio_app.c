/*
 * Audio panel: a live view of the microphone. A background task reads the mic, computes an oscilloscope
 * trace (the raw waveform), a VU level (recent peak) and a spectrum (FFT magnitudes grouped into bars),
 * and the LVGL timer draws them. Visualisation only: nothing is recorded or played here.
 */
#include <math.h>
#include <string.h>
#include "esp_dsp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "watch_core.h"

#define FFT_N 256               /* FFT size; 128 usable magnitude bins up to 8 kHz */
#define SCOPE_POINTS 128        /* oscilloscope samples drawn */
#define EQ_BARS 20              /* spectrum bars */
#define SCOPE_AMP 9000          /* +/- display range of the scope */

static lv_obj_t *s_scope, *s_eq, *s_vu, *s_vu_label;
static lv_chart_series_t *s_scope_ser, *s_eq_ser;
static lv_timer_t *s_timer;

static TaskHandle_t s_task;
static volatile bool s_run;
static SemaphoreHandle_t s_lock;

/* Shared snapshot, written by the analysis task, read by the LVGL timer. */
static int16_t s_wave[SCOPE_POINTS];
static uint8_t s_eq_val[EQ_BARS];
static int s_vu_val;

static float s_win[FFT_N];                 /* Hann window */
static __attribute__((aligned(16))) float s_cbuf[FFT_N * 2]; /* interleaved complex */
static float s_bar_smooth[EQ_BARS];        /* decay smoothing per bar */

static void analysis_task(void *arg)
{
    board_audio_mic_select(1 /* MIC1 */);
    if (board_audio_mic_start(16000, 1) != ESP_OK) {
        s_run = false;
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    static int16_t raw[FFT_N];
    while (s_run) {
        if (board_audio_mic_read(raw, sizeof(raw)) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        /* VU: peak of this block. */
        int32_t peak = 0;
        for (int i = 0; i < FFT_N; i++) {
            int32_t v = raw[i] < 0 ? -raw[i] : raw[i];
            if (v > peak) peak = v;
        }
        int vu = (int)(peak * 100 / 32768);

        /* FFT: window the samples into the real part of the complex buffer. */
        for (int i = 0; i < FFT_N; i++) {
            s_cbuf[2 * i] = (float)raw[i] * s_win[i];
            s_cbuf[2 * i + 1] = 0.0f;
        }
        dsps_fft2r_fc32(s_cbuf, FFT_N);
        dsps_bit_rev_fc32(s_cbuf, FFT_N);

        /* Group the 128 magnitude bins into EQ_BARS log-spaced bars. */
        uint8_t bars[EQ_BARS];
        int half = FFT_N / 2;
        for (int b = 0; b < EQ_BARS; b++) {
            int lo = (int)powf((float)half, (float)b / EQ_BARS);
            int hi = (int)powf((float)half, (float)(b + 1) / EQ_BARS);
            if (lo < 1) lo = 1;
            if (hi <= lo) hi = lo + 1;
            if (hi > half) hi = half;
            float sum = 0;
            for (int k = lo; k < hi; k++) {
                float re = s_cbuf[2 * k], im = s_cbuf[2 * k + 1];
                sum += sqrtf(re * re + im * im);
            }
            float avg = sum / (hi - lo);
            /* Log magnitude to decibel-ish, mapped to 0..100. Bin magnitudes run roughly 70 dB (quiet
             * room) to ~115 dB (loud tone), so map that window onto the bar height. */
            float db = 20.0f * log10f(avg + 1.0f);
            float val = (db - 74.0f) * 2.4f;
            if (val < 0) val = 0;
            if (val > 100) val = 100;
            /* Smooth: rise fast, fall slow. */
            if (val > s_bar_smooth[b]) {
                s_bar_smooth[b] = val;
            } else {
                s_bar_smooth[b] = s_bar_smooth[b] * 0.72f + val * 0.28f;
            }
            bars[b] = (uint8_t)s_bar_smooth[b];
        }

        /* Waveform downsample for the scope. */
        int16_t wave[SCOPE_POINTS];
        int step = FFT_N / SCOPE_POINTS;
        if (step < 1) step = 1;
        for (int i = 0; i < SCOPE_POINTS; i++) {
            wave[i] = raw[i * step];
        }

        if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
            memcpy(s_wave, wave, sizeof(wave));
            memcpy(s_eq_val, bars, sizeof(bars));
            s_vu_val = vu;
            xSemaphoreGive(s_lock);
        }
    }
    board_audio_mic_stop();
    s_task = NULL;
    vTaskDelete(NULL);
}

static void draw_cb(lv_timer_t *timer)
{
    int16_t wave[SCOPE_POINTS];
    uint8_t bars[EQ_BARS];
    int vu;
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
        return;
    }
    memcpy(wave, s_wave, sizeof(wave));
    memcpy(bars, s_eq_val, sizeof(bars));
    vu = s_vu_val;
    xSemaphoreGive(s_lock);

    int32_t *ya = lv_chart_get_y_array(s_scope, s_scope_ser);
    for (int i = 0; i < SCOPE_POINTS; i++) {
        int v = wave[i];
        if (v > SCOPE_AMP) v = SCOPE_AMP;
        if (v < -SCOPE_AMP) v = -SCOPE_AMP;
        ya[i] = v;
    }
    lv_chart_refresh(s_scope);

    int32_t *ea = lv_chart_get_y_array(s_eq, s_eq_ser);
    for (int b = 0; b < EQ_BARS; b++) {
        ea[b] = bars[b];
    }
    lv_chart_refresh(s_eq);

    lv_bar_set_value(s_vu, vu, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_vu, vu > 85 ? lv_color_hex(0xD93025) : vu > 60 ? lv_color_hex(0xF5A623)
                                                                              : WATCH_COLOR_GOOD,
                              LV_PART_INDICATOR);
    lv_label_set_text_fmt(s_vu_label, "VU %d", vu);
}

static void create(lv_obj_t *screen)
{
    for (int i = 0; i < FFT_N; i++) {
        s_win[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * i / (FFT_N - 1))); /* Hann */
    }
    memset(s_bar_smooth, 0, sizeof(s_bar_smooth));
    dsps_fft2r_init_fc32(NULL, FFT_N);

    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "Audio");
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_set_style_text_color(title, WATCH_COLOR_DIM, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y - 16);

    int w = BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X;

    /* Scope */
    lv_obj_t *scope_lbl = lv_label_create(screen);
    lv_label_set_text(scope_lbl, "Scope");
    lv_obj_set_style_text_font(scope_lbl, watch_font(16), 0);
    lv_obj_set_style_text_color(scope_lbl, WATCH_COLOR_DIM, 0);
    lv_obj_align(scope_lbl, LV_ALIGN_TOP_LEFT, WATCH_SAFE_PAD_X, WATCH_SAFE_PAD_Y + 28);

    s_scope = lv_chart_create(screen);
    lv_obj_set_size(s_scope, w, 110);
    lv_obj_align(s_scope, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y + 48);
    lv_chart_set_type(s_scope, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(s_scope, SCOPE_POINTS);
    lv_chart_set_range(s_scope, LV_CHART_AXIS_PRIMARY_Y, -SCOPE_AMP, SCOPE_AMP);
    lv_chart_set_div_line_count(s_scope, 3, 0);
    lv_chart_set_update_mode(s_scope, LV_CHART_UPDATE_MODE_CIRCULAR);
    lv_obj_set_style_bg_color(s_scope, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_border_width(s_scope, 0, 0);
    lv_obj_set_style_radius(s_scope, 10, 0);
    lv_obj_set_style_size(s_scope, 0, 0, LV_PART_INDICATOR); /* hide point markers */
    s_scope_ser = lv_chart_add_series(s_scope, WATCH_COLOR_ACCENT, LV_CHART_AXIS_PRIMARY_Y);

    /* Spectrum */
    lv_obj_t *eq_lbl = lv_label_create(screen);
    lv_label_set_text(eq_lbl, "Spectrum");
    lv_obj_set_style_text_font(eq_lbl, watch_font(16), 0);
    lv_obj_set_style_text_color(eq_lbl, WATCH_COLOR_DIM, 0);
    lv_obj_align(eq_lbl, LV_ALIGN_TOP_LEFT, WATCH_SAFE_PAD_X, WATCH_SAFE_PAD_Y + 168);

    s_eq = lv_chart_create(screen);
    lv_obj_set_size(s_eq, w, 150);
    lv_obj_align(s_eq, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y + 188);
    lv_chart_set_type(s_eq, LV_CHART_TYPE_BAR);
    lv_chart_set_point_count(s_eq, EQ_BARS);
    lv_chart_set_range(s_eq, LV_CHART_AXIS_PRIMARY_Y, 0, 100);
    lv_chart_set_div_line_count(s_eq, 0, 0);
    lv_obj_set_style_bg_color(s_eq, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_border_width(s_eq, 0, 0);
    lv_obj_set_style_radius(s_eq, 10, 0);
    lv_obj_set_style_pad_column(s_eq, 2, 0);
    s_eq_ser = lv_chart_add_series(s_eq, WATCH_COLOR_GOOD, LV_CHART_AXIS_PRIMARY_Y);

    /* VU meter */
    s_vu = lv_bar_create(screen);
    lv_obj_set_size(s_vu, w, 26);
    lv_bar_set_range(s_vu, 0, 100);
    lv_obj_align(s_vu, LV_ALIGN_BOTTOM_MID, 0, -(WATCH_SAFE_PAD_Y + 8));
    lv_obj_set_style_bg_color(s_vu, WATCH_COLOR_SURFACE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_vu, WATCH_COLOR_GOOD, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_vu, 13, LV_PART_MAIN);
    lv_obj_set_style_radius(s_vu, 13, LV_PART_INDICATOR);

    s_vu_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s_vu_label, watch_font(16), 0);
    lv_obj_set_style_text_color(s_vu_label, WATCH_COLOR_DIM, 0);
    lv_obj_align(s_vu_label, LV_ALIGN_BOTTOM_MID, 0, -(WATCH_SAFE_PAD_Y + 40));
    lv_label_set_text(s_vu_label, "VU 0");

    /* Guard against a leaked task from a previous session. */
    if (s_task) {
        s_run = false;
        for (int i = 0; i < 50 && s_task; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    s_run = true;
    xTaskCreate(analysis_task, "audio_viz", 4096, NULL, 4, &s_task);
    s_timer = lv_timer_create(draw_cb, 40, NULL);
}

static void destroy(void)
{
    s_run = false;
    for (int i = 0; i < 50 && s_task; i++) {
        vTaskDelay(pdMS_TO_TICKS(10)); /* let the analysis task finish its current read and stop the mic */
    }
    if (s_timer) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    /* s_lock is kept for the program's life so it survives re-entry into the app. */
    s_scope = s_eq = s_vu = s_vu_label = NULL;
    s_scope_ser = s_eq_ser = NULL;
}

const watch_app_t audio_app = {
    .id = "audio",
    .name = "Audio",
    .icon = LV_SYMBOL_VOLUME_MAX,
    .create = create,
    .destroy = destroy,
};
