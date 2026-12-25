/*
 * Metronome: clicks, vibrates or both. A task of its own writes one endless stream of silence and clicks to
 * the speaker and counts samples, so the beat does not drift. That task never touches LVGL: it publishes the
 * beat in s_beat and the UI timer picks it up. Stops when the app closes or the screen goes dark.
 */
#include <math.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "watch_core.h"

#define BPM_MIN 30
#define BPM_MAX 240
#define MAX_BEATS 6

#define SAMPLE_RATE 16000
#define CHUNK 160               /* samples per write: 10 ms */
#define CLICK_LEN 400           /* 25 ms */
#define CLICK_AMPLITUDE 13107   /* 40% of full scale */
#define LEAD_IN_MS 100          /* silence before the first beat, while the amplifier wakes up */
#define SPK_DELAY_SAMPLES 1200  /* about what waits in the I2S buffers (6 x 240) before it is heard */

#define PULSE_FIRST_US 80000
#define PULSE_US 40000

#define UI_PERIOD_MS 20
#define MSG_MS 4000
#define TAP_GAP_US 2000000
#define TAP_MAX 5 /* 5 taps = 4 intervals */

static const char *TAG = "metronome";

enum { MODE_SOUND, MODE_BUZZ, MODE_BOTH, MODE_COUNT };
static const char *const MODE_NAMES[MODE_COUNT] = {"Sound", "Buzz", "Both"};
static const uint8_t BARS[] = {2, 3, 4, 6};
#define BAR_COUNT ((int)(sizeof(BARS) / sizeof(BARS[0])))

/* ---- Shared between the UI and the beat task --------------------------- */

static volatile int s_bpm = 120;
static volatile int s_bar = 4;
static int s_mode;                /* read by the task once, when it starts */
static volatile bool s_running;   /* cleared by the task, last thing, once speaker and motor are off */
static volatile bool s_stop_request;
static volatile bool s_spk_failed;
static volatile uint32_t s_beat;  /* beat count << 8 | place in the bar; 0 = no beat yet */

/* ---- Beat task --------------------------------------------------------- */

static int16_t s_click[2][CLICK_LEN]; /* [0] first beat of the bar, [1] the others */
static int64_t s_motor_off_us;        /* when the running pulse ends; 0 = motor off */
static int s_beat_index;              /* place in the bar of the last beat */

static void make_clicks(void)
{
    static const float freq[2] = {1760.0f, 1175.0f};
    for (int c = 0; c < 2; c++) {
        for (int i = 0; i < CLICK_LEN; i++) {
            float t = (float)i / SAMPLE_RATE;
            s_click[c][i] = (int16_t)(CLICK_AMPLITUDE * expf(-t / 0.005f) * sinf(2.0f * (float)M_PI * freq[c] * t));
        }
    }
}

/* The motor is shared with alarms: while an alert is up, it alone drives the motor. */
static void motor_pulse(bool first)
{
    if (watch_alert_active()) {
        return;
    }
    s_motor_off_us = esp_timer_get_time() + (first ? PULSE_FIRST_US : PULSE_US);
    board_vibrate(true);
}

static void motor_off(void)
{
    if (s_motor_off_us) {
        s_motor_off_us = 0;
        if (!watch_alert_active()) {
            board_vibrate(false);
        }
    }
}

static void motor_poll(void)
{
    if (s_motor_off_us && esp_timer_get_time() >= s_motor_off_us) {
        motor_off();
    }
}

static void next_beat_index(void)
{
    s_beat_index = s_beat_index + 1 >= s_bar ? 0 : s_beat_index + 1;
}

/* The beat happens now: show it and, if wanted, feel it. */
static void beat_now(bool buzz)
{
    s_beat = ((s_beat >> 8) + 1) << 8 | (uint32_t)s_beat_index;
    if (buzz) {
        motor_pulse(s_beat_index == 0);
    }
}

/* Length of one beat in 1/65536 of a unit, with `per_second` units in a second. */
static uint64_t beat_length(uint32_t per_second)
{
    return ((uint64_t)per_second * 60 << 16) / (uint32_t)s_bpm;
}

/* Returns when asked to stop, or when the speaker fails. */
static void run_sound(bool buzz)
{
    static int16_t buf[CHUNK];
    uint64_t pos = 0; /* samples written so far */
    uint64_t next = (uint64_t)(SAMPLE_RATE * LEAD_IN_MS / 1000) << 16;
    const int16_t *click = s_click[0];
    int click_pos = CLICK_LEN;
    uint64_t heard_at = 0; /* when the last written click leaves the speaker; 0 = already reported */

    while (!s_stop_request) {
        for (int i = 0; i < CHUNK; i++) {
            if (pos + i >= next >> 16) {
                next_beat_index();
                click = s_click[s_beat_index ? 1 : 0];
                click_pos = 0;
                heard_at = pos + i + SPK_DELAY_SAMPLES;
                next += beat_length(SAMPLE_RATE);
            }
            buf[i] = click_pos < CLICK_LEN ? click[click_pos++] : 0;
        }
        if (board_audio_spk_write(buf, sizeof(buf)) != ESP_OK) {
            ESP_LOGE(TAG, "speaker write failed");
            s_spk_failed = true;
            return;
        }
        pos += CHUNK;
        if (heard_at && pos >= heard_at) {
            heard_at = 0;
            beat_now(buzz);
        }
        motor_poll();
    }
}

static void run_buzz(void)
{
    int64_t start = esp_timer_get_time();
    uint64_t next = (uint64_t)(LEAD_IN_MS * 1000) << 16;

    while (!s_stop_request) {
        int64_t wait_us = start + (int64_t)(next >> 16) - esp_timer_get_time();
        if (wait_us <= 0) {
            next_beat_index();
            next += beat_length(1000000);
            beat_now(true);
        }
        motor_poll();
        /* Short naps, so a stop and the end of a pulse are noticed in time. */
        vTaskDelay(pdMS_TO_TICKS(wait_us > 10000 ? 5 : 1));
    }
}

static void beat_task(void *arg)
{
    int mode = s_mode;
    if (mode != MODE_BUZZ) {
        if (board_audio_spk_start(SAMPLE_RATE, 1) == ESP_OK) {
            run_sound(mode == MODE_BOTH);
        } else {
            ESP_LOGE(TAG, "speaker start failed");
            s_spk_failed = true;
        }
        board_audio_spk_stop(); /* also cleans up after a failed start */
    }
    if (mode == MODE_BUZZ || s_spk_failed) {
        run_buzz();
    }
    motor_off();
    s_running = false;
    vTaskDelete(NULL);
}

/* ---- UI ---------------------------------------------------------------- */

static lv_obj_t *s_dot[MAX_BEATS];
static lv_obj_t *s_bpm_label, *s_mode_label, *s_msg_label, *s_start_btn, *s_start_label;
static lv_timer_t *s_timer;
static uint32_t s_shown_beat;
static int64_t s_msg_until_us;
static bool s_bpm_unsaved;
static int64_t s_bpm_changed_us;
static int64_t s_taps[TAP_MAX];
static int s_tap_count;

static void show_message(const char *text)
{
    lv_label_set_text(s_msg_label, text);
    s_msg_until_us = esp_timer_get_time() + MSG_MS * 1000;
}

static void show_dots(void)
{
    uint32_t beat = s_beat;
    int lit = s_running && beat ? (int)(beat & 0xFF) : -1;
    s_shown_beat = beat;
    for (int i = 0; i < MAX_BEATS; i++) {
        lv_obj_set_flag(s_dot[i], LV_OBJ_FLAG_HIDDEN, i >= s_bar);
        lv_obj_set_style_bg_color(s_dot[i], i == lit ? (i == 0 ? WATCH_COLOR_ACCENT : WATCH_COLOR_TEXT)
                                                     : lv_color_hex(0x3C4043), 0);
    }
}

static void show_controls(void)
{
    lv_label_set_text(s_start_label, s_running ? "Stop" : "Start");
    lv_obj_set_style_bg_color(s_start_btn, s_running ? lv_color_hex(0xD93025) : WATCH_COLOR_GOOD, 0);
    lv_label_set_text(s_mode_label, MODE_NAMES[s_mode]);
    show_dots();
}

static void stop(void)
{
    if (!s_running) {
        return;
    }
    s_stop_request = true;
    /* The task clears s_running once it has let go of the speaker and the motor. */
    for (int i = 0; i < 300 && s_running; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_running) {
        ESP_LOGE(TAG, "beat task did not stop");
    }
}

static void start(void)
{
    if (s_running) {
        return;
    }
    if (s_mode != MODE_BUZZ) {
        if (watch_recorder_state() == WATCH_REC_RECORDING) {
            show_message("Recording in progress");
            return;
        }
        watch_player_stop();
        if (watch_player_state() == WATCH_PLAY_PLAYING) {
            show_message("Speaker is busy");
            return;
        }
    }
    lv_label_set_text(s_msg_label, "");
    s_stop_request = false;
    s_spk_failed = false;
    s_beat = 0;
    s_beat_index = MAX_BEATS; /* so the first beat is beat one */
    s_motor_off_us = 0;
    s_running = true;
    if (xTaskCreate(beat_task, "metronome", 4096, NULL, 5, NULL) != pdPASS) {
        s_running = false;
        show_message("Could not start");
    }
}

/* Saved a little later, so holding a button does not write to flash for every step. */
static void save_bpm(void)
{
    if (s_bpm_unsaved) {
        s_bpm_unsaved = false;
        settings_set_int("met_bpm", s_bpm);
    }
}

static void set_bpm(int bpm)
{
    s_bpm = LV_CLAMP(BPM_MIN, bpm, BPM_MAX);
    s_bpm_unsaved = true;
    s_bpm_changed_us = esp_timer_get_time();
    lv_label_set_text_fmt(s_bpm_label, "%d", s_bpm);
}

static void timer_cb(lv_timer_t *timer)
{
    int64_t now = esp_timer_get_time();
    if (s_running) {
        if (watch_alert_active()) {
            stop(); /* an alarm or the countdown rings: let it be heard */
            show_controls();
        } else if (lv_display_get_inactive_time(NULL) > 1000) {
            lv_display_trigger_activity(NULL); /* keep the screen on */
        }
    }
    if (s_beat != s_shown_beat) {
        show_dots();
    }
    if (s_running && s_spk_failed) {
        /* Stays up while buzzing instead of clicking. */
        if (lv_label_get_text(s_msg_label)[0] == '\0') {
            show_message("No speaker, buzz only");
        }
    } else if (s_msg_until_us && now >= s_msg_until_us) {
        s_msg_until_us = 0;
        lv_label_set_text(s_msg_label, "");
    }
    if (now - s_bpm_changed_us > 1000000) {
        save_bpm();
    }
}

static void start_cb(lv_event_t *e)
{
    if (s_running) {
        stop();
    } else {
        start();
    }
    show_controls();
}

static void mode_cb(lv_event_t *e)
{
    bool was_running = s_running;
    stop();
    s_mode = (s_mode + 1) % MODE_COUNT;
    settings_set_int("met_mode", s_mode);
    if (was_running) {
        start();
    }
    show_controls();
}

static void bar_cb(lv_event_t *e)
{
    int i = 0;
    while (i < BAR_COUNT && BARS[i] != s_bar) {
        i++;
    }
    s_bar = BARS[(i + 1) % BAR_COUNT];
    settings_set_int("met_bar", s_bar);
    show_dots();
}

/* The button's user data is -1 or 1. A short tap steps by 1, holding by 5. */
static void adjust_cb(lv_event_t *e)
{
    int step = (int)(intptr_t)lv_event_get_user_data(e);
    s_tap_count = 0;
    set_bpm(s_bpm + (lv_event_get_code(e) == LV_EVENT_LONG_PRESSED_REPEAT ? 5 * step : step));
}

/* Tap tempo: the average of the last four intervals. */
static void tap_cb(lv_event_t *e)
{
    int64_t now = esp_timer_get_time();
    if (s_tap_count > 0 && now - s_taps[s_tap_count - 1] > TAP_GAP_US) {
        s_tap_count = 0;
    }
    if (s_tap_count == TAP_MAX) {
        for (int i = 1; i < TAP_MAX; i++) {
            s_taps[i - 1] = s_taps[i];
        }
        s_tap_count--;
    }
    s_taps[s_tap_count++] = now;
    int64_t span = now - s_taps[0];
    if (s_tap_count > 1 && span > 0) {
        set_bpm((int)((60000000LL * (s_tap_count - 1) + span / 2) / span));
    }
}

static lv_obj_t *pill(lv_obj_t *parent, int w, int h, const char *text)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_radius(btn, h / 2, 0);
    lv_obj_set_style_bg_color(btn, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_t *label = lv_label_create(btn);
    lv_obj_set_style_text_font(label, watch_font(28), 0);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    return btn;
}

static void step_button(lv_obj_t *parent, int x, const char *text, int step)
{
    lv_obj_t *btn = pill(parent, 76, 76, text);
    lv_obj_align(btn, LV_ALIGN_TOP_MID, x, 162);
    /* Not CLICKED: that also comes when a long press ends. */
    lv_obj_add_event_cb(btn, adjust_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)step);
    lv_obj_add_event_cb(btn, adjust_cb, LV_EVENT_LONG_PRESSED_REPEAT, (void *)(intptr_t)step);
}

/* An invisible area that takes touches for what is drawn in it. */
static lv_obj_t *touch_area(lv_obj_t *parent, int y, int w, int h)
{
    lv_obj_t *area = lv_obj_create(parent);
    lv_obj_remove_style_all(area);
    lv_obj_remove_flag(area, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(area, w, h);
    lv_obj_align(area, LV_ALIGN_TOP_MID, 0, y);
    return area;
}

static void load_settings(void)
{
    int bpm = settings_get_int("met_bpm", 120);
    s_bpm = LV_CLAMP(BPM_MIN, bpm, BPM_MAX);
    int bar = settings_get_int("met_bar", 4);
    s_bar = 4;
    for (int i = 0; i < BAR_COUNT; i++) {
        if (BARS[i] == bar) {
            s_bar = bar;
        }
    }
    int mode = settings_get_int("met_mode", MODE_SOUND);
    s_mode = mode >= 0 && mode < MODE_COUNT ? mode : MODE_SOUND;
}

static void create(lv_obj_t *screen)
{
    load_settings();
    make_clicks();
    s_tap_count = 0;
    s_msg_until_us = 0;
    s_bpm_unsaved = false;
    s_spk_failed = false;

    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "Metronome");
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_set_style_text_color(title, WATCH_COLOR_DIM, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y - 14);

    lv_obj_t *dots = touch_area(screen, 72, 270, 62);
    lv_obj_set_flex_flow(dots, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(dots, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(dots, 16, 0);
    lv_obj_add_event_cb(dots, bar_cb, LV_EVENT_CLICKED, NULL);
    for (int i = 0; i < MAX_BEATS; i++) {
        s_dot[i] = lv_obj_create(dots);
        lv_obj_remove_style_all(s_dot[i]);
        lv_obj_remove_flag(s_dot[i], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(s_dot[i], 24, 24);
        lv_obj_set_style_radius(s_dot[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(s_dot[i], LV_OPA_COVER, 0);
    }

    lv_obj_t *tap = touch_area(screen, 138, 190, 134);
    lv_obj_add_event_cb(tap, tap_cb, LV_EVENT_PRESSED, NULL); /* the press is the beat, not the release */
    s_bpm_label = lv_label_create(tap);
    lv_obj_set_style_text_font(s_bpm_label, watch_font(80), 0);
    lv_label_set_text_fmt(s_bpm_label, "%d", s_bpm);
    lv_obj_align(s_bpm_label, LV_ALIGN_TOP_MID, 0, 4);
    lv_obj_t *unit = lv_label_create(tap);
    lv_label_set_text(unit, "BPM");
    lv_obj_set_style_text_font(unit, watch_font(28), 0);
    lv_obj_set_style_text_color(unit, WATCH_COLOR_DIM, 0);
    lv_obj_align(unit, LV_ALIGN_BOTTOM_MID, 0, 0);

    step_button(screen, -139, LV_SYMBOL_MINUS, -1);
    step_button(screen, 139, LV_SYMBOL_PLUS, 1);

    lv_obj_t *mode = pill(screen, 160, 56, "");
    lv_obj_align(mode, LV_ALIGN_TOP_MID, 0, 284);
    lv_obj_add_event_cb(mode, mode_cb, LV_EVENT_CLICKED, NULL);
    s_mode_label = lv_obj_get_child(mode, 0);

    s_msg_label = lv_label_create(screen);
    lv_label_set_text(s_msg_label, "");
    lv_obj_set_style_text_font(s_msg_label, watch_font(20), 0);
    lv_obj_set_style_text_color(s_msg_label, WATCH_COLOR_DIM, 0);
    lv_obj_align(s_msg_label, LV_ALIGN_TOP_MID, 0, 345);

    s_start_btn = pill(screen, 230, 80, "");
    lv_obj_align(s_start_btn, LV_ALIGN_BOTTOM_MID, 0, -50);
    lv_obj_add_event_cb(s_start_btn, start_cb, LV_EVENT_CLICKED, NULL);
    s_start_label = lv_obj_get_child(s_start_btn, 0);

    s_timer = lv_timer_create(timer_cb, UI_PERIOD_MS, NULL);
    show_controls();
}

static void destroy(void)
{
    stop();
    save_bpm();
    lv_timer_delete(s_timer);
    s_timer = NULL;
    for (int i = 0; i < MAX_BEATS; i++) {
        s_dot[i] = NULL;
    }
    s_bpm_label = s_mode_label = s_msg_label = s_start_btn = s_start_label = NULL;
}

/* The processor sleeps while the screen is dark, so there is no beat to keep. */
static void pause(void)
{
    stop();
    save_bpm();
    lv_timer_pause(s_timer);
    show_controls();
}

static void resume(void)
{
    lv_timer_resume(s_timer);
}

const watch_app_t metronome_app = {
    .id = "metronome",
    .name = "Metronome",
    .icon = LV_SYMBOL_PLAY,
    .create = create,
    .destroy = destroy,
    .pause = pause,
    .resume = resume,
};
