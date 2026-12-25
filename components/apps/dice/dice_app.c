/* Dice: shake the wrist or tap the screen to roll one or two six-sided dice. */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_random.h"
#include "watch_core.h"

#define MAX_DICE 2
#define PIPS 7
#define HISTORY 5

/* Layout, in pixels. Offsets are from the centre of the screen. */
#define ONE_DIE_SIZE 200
#define ONE_DIE_Y (-10)
#define TWO_DICE_SIZE 160
#define TWO_DICE_X 91 /* 22 px between the dice */
#define TWO_DICE_Y (-71)
#define TOTAL_Y 57
#define HISTORY_Y 119

/* Rolling */
#define ROLL_TICK_MS 35
#define ROLL_TICKS 20 /* 700 ms */
#define TICKS_PER_FACE 2
#define JIGGLE_PX 6
#define BUZZ_MS 40

/* A shake is SHAKE_SAMPLES readings this far from 1 g within SHAKE_WINDOW_MS. */
#define SENSOR_POLL_MS 40
#define SHAKE_DEVIATION_G 0.9f
#define SHAKE_SAMPLES 2
#define SHAKE_WINDOW_MS 400
#define SHAKE_QUIET_MS 500 /* ignore shakes this long after a roll */

typedef struct {
    lv_obj_t *body;
    lv_obj_t *pip[PIPS];
    int value; /* 1..6 */
} die_t;

/* Pip places, in units of a quarter die from the centre. */
static const int8_t PIP_POS[PIPS][2] = {{-1, -1}, {1, -1}, {-1, 0}, {1, 0}, {-1, 1}, {1, 1}, {0, 0}};

/* Which pips each value shows: bit n = PIP_POS[n]. */
static const uint8_t FACES[7] = {0, 0x40, 0x21, 0x61, 0x33, 0x73, 0x3F};

static die_t s_dice[MAX_DICE] = {{.value = 5}, {.value = 6}};
static int s_dice_count;
static int s_history[HISTORY]; /* newest first; kept while the watch is on */
static int s_history_count;

static lv_obj_t *s_hint, *s_total, *s_history_label, *s_count_label;
static lv_timer_t *s_sensor_timer, *s_roll_timer, *s_buzz_timer;

static bool s_rolling;
static int s_roll_tick;
static uint32_t s_roll_end; /* lv_tick time */

static uint32_t s_shake_at[SHAKE_SAMPLES]; /* times of the latest strong readings, oldest first */
static int s_shake_count;

/* A fair number from 0 to n - 1: throws away the uneven tail of the 32-bit range. */
static uint32_t random_below(uint32_t n)
{
    uint32_t limit = UINT32_MAX - UINT32_MAX % n;
    uint32_t r;
    do {
        r = esp_random();
    } while (r >= limit);
    return r % n;
}

/* The motor belongs to the alert while one is ringing. */
static void motor(bool on)
{
    if (!watch_alert_active()) {
        board_vibrate(on);
    }
}

static void show_die(die_t *die)
{
    for (int i = 0; i < PIPS; i++) {
        lv_obj_set_flag(die->pip[i], LV_OBJ_FLAG_HIDDEN, !(FACES[die->value] & (1 << i)));
    }
}

static void show_texts(void)
{
    int total = 0;
    for (int i = 0; i < s_dice_count; i++) {
        total += s_dice[i].value;
    }
    if (s_dice_count > 1 && s_history_count > 0 && !s_rolling) {
        lv_label_set_text_fmt(s_total, "%d", total);
    } else {
        lv_label_set_text(s_total, "");
    }

    char text[HISTORY * 5 + 1] = "";
    for (int i = 0; i < s_history_count; i++) {
        size_t used = strlen(text);
        snprintf(text + used, sizeof(text) - used, "%s%d", i ? "  " : "", s_history[i]);
    }
    lv_label_set_text(s_history_label, text);
    lv_label_set_text(s_count_label, s_dice_count > 1 ? "2 dice" : "1 die");
}

/* Sizes and places the dice for the current count. */
static void layout_dice(void)
{
    bool two = s_dice_count > 1;
    int size = two ? TWO_DICE_SIZE : ONE_DIE_SIZE;
    int pip_size = size * 18 / 100;
    for (int d = 0; d < MAX_DICE; d++) {
        die_t *die = &s_dice[d];
        lv_obj_set_flag(die->body, LV_OBJ_FLAG_HIDDEN, d >= s_dice_count);
        lv_obj_set_size(die->body, size, size);
        lv_obj_set_style_radius(die->body, size * 22 / 100, 0);
        int x = two ? (d == 0 ? -TWO_DICE_X : TWO_DICE_X) : 0;
        lv_obj_align(die->body, LV_ALIGN_CENTER, x, two ? TWO_DICE_Y : ONE_DIE_Y);
        for (int i = 0; i < PIPS; i++) {
            lv_obj_set_size(die->pip[i], pip_size, pip_size);
            lv_obj_align(die->pip[i], LV_ALIGN_CENTER, PIP_POS[i][0] * size / 4, PIP_POS[i][1] * size / 4);
        }
        show_die(die);
    }
}

static void nudge(die_t *die, int x, int y)
{
    lv_obj_set_style_translate_x(die->body, x, 0);
    lv_obj_set_style_translate_y(die->body, y, 0);
}

static void start_roll(void)
{
    if (s_rolling) {
        return;
    }
    s_rolling = true;
    s_roll_tick = 0;
    lv_obj_add_flag(s_hint, LV_OBJ_FLAG_HIDDEN);
    show_texts();
    lv_timer_reset(s_roll_timer);
    lv_timer_resume(s_roll_timer);
}

static void finish_roll(void)
{
    lv_timer_pause(s_roll_timer);
    s_rolling = false;
    s_roll_end = lv_tick_get();
    s_shake_count = 0;

    int total = 0;
    for (int i = 0; i < s_dice_count; i++) {
        s_dice[i].value = 1 + random_below(6);
        total += s_dice[i].value;
        nudge(&s_dice[i], 0, 0);
        show_die(&s_dice[i]);
    }
    memmove(&s_history[1], &s_history[0], sizeof(s_history) - sizeof(s_history[0]));
    s_history[0] = total;
    if (s_history_count < HISTORY) {
        s_history_count++;
    }
    show_texts();
}

static void roll_cb(lv_timer_t *timer)
{
    if (++s_roll_tick >= ROLL_TICKS) {
        finish_roll();
        motor(true);
        lv_timer_reset(s_buzz_timer);
        lv_timer_resume(s_buzz_timer);
        return;
    }
    for (int i = 0; i < s_dice_count; i++) {
        die_t *die = &s_dice[i];
        nudge(die, (int)random_below(2 * JIGGLE_PX + 1) - JIGGLE_PX,
              (int)random_below(2 * JIGGLE_PX + 1) - JIGGLE_PX);
        if (s_roll_tick % TICKS_PER_FACE == 0) {
            die->value = (die->value + random_below(5)) % 6 + 1; /* always a different face */
            show_die(die);
        }
    }
}

static void buzz_cb(lv_timer_t *timer)
{
    motor(false);
    lv_timer_pause(timer);
}

static void sensor_cb(lv_timer_t *timer)
{
    if (s_rolling || watch_alert_active() || lv_tick_elaps(s_roll_end) < SHAKE_QUIET_MS) {
        return;
    }
    board_imu_data_t imu;
    if (board_imu_read(&imu) != ESP_OK) {
        return;
    }
    const float *a = imu.accel_g;
    float g = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    if (fabsf(g - 1.0f) <= SHAKE_DEVIATION_G) {
        return;
    }

    memmove(&s_shake_at[0], &s_shake_at[1], sizeof(s_shake_at) - sizeof(s_shake_at[0]));
    s_shake_at[SHAKE_SAMPLES - 1] = lv_tick_get();
    if (s_shake_count < SHAKE_SAMPLES) {
        s_shake_count++;
    }
    if (s_shake_count == SHAKE_SAMPLES && lv_tick_elaps(s_shake_at[0]) <= SHAKE_WINDOW_MS) {
        lv_display_trigger_activity(NULL); /* like a touch: restarts the normal screen timeout, once per roll */
        start_roll();
    }
}

static void tap_cb(lv_event_t *e)
{
    /* A swipe also ends in a click; only a real tap rolls. */
    lv_indev_t *indev = lv_indev_active();
    if (indev && lv_indev_get_gesture_dir(indev) != LV_DIR_NONE) {
        return;
    }
    start_roll();
}

static void count_cb(lv_event_t *e)
{
    if (s_rolling) {
        return;
    }
    s_dice_count = s_dice_count > 1 ? 1 : 2;
    settings_set_int("dice_n", s_dice_count);
    s_history_count = 0; /* totals of one and two dice do not compare */
    layout_dice();
    show_texts();
}

/* A plain filled shape that lets touches through to the screen. */
static lv_obj_t *shape(lv_obj_t *parent, lv_color_t color)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(obj, color, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    return obj;
}

static lv_obj_t *text_label(lv_obj_t *parent, int font_size, lv_color_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, "");
    lv_obj_set_style_text_font(label, watch_font(font_size), 0);
    lv_obj_set_style_text_color(label, color, 0);
    return label;
}

static void create(lv_obj_t *screen)
{
    s_dice_count = settings_get_int("dice_n", 2) == 1 ? 1 : 2;
    s_rolling = false;
    s_shake_count = 0;
    s_roll_end = lv_tick_get();

    lv_obj_add_event_cb(screen, tap_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *title = text_label(screen, 28, WATCH_COLOR_DIM);
    lv_label_set_text(title, "Dice");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y - 14);

    s_hint = text_label(screen, 20, WATCH_COLOR_DIM);
    lv_label_set_text(s_hint, board_imu_present() ? "Shake or tap" : "Tap to roll");
    lv_obj_align(s_hint, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y + 22);
    lv_obj_set_flag(s_hint, LV_OBJ_FLAG_HIDDEN, s_history_count > 0);

    for (int d = 0; d < MAX_DICE; d++) {
        s_dice[d].body = shape(screen, lv_color_white());
        for (int i = 0; i < PIPS; i++) {
            s_dice[d].pip[i] = shape(s_dice[d].body, lv_color_black());
            lv_obj_set_style_radius(s_dice[d].pip[i], LV_RADIUS_CIRCLE, 0);
        }
    }

    s_total = text_label(screen, 80, WATCH_COLOR_TEXT);
    lv_obj_align(s_total, LV_ALIGN_CENTER, 0, TOTAL_Y);
    s_history_label = text_label(screen, 20, WATCH_COLOR_DIM);
    lv_obj_align(s_history_label, LV_ALIGN_CENTER, 0, HISTORY_Y);

    lv_obj_t *btn = lv_button_create(screen);
    lv_obj_set_size(btn, 150, 64);
    lv_obj_set_style_radius(btn, 32, 0);
    lv_obj_set_style_bg_color(btn, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -WATCH_SAFE_PAD_Y);
    lv_obj_add_event_cb(btn, count_cb, LV_EVENT_CLICKED, NULL);
    s_count_label = text_label(btn, 28, WATCH_COLOR_TEXT);
    lv_obj_center(s_count_label);

    s_roll_timer = lv_timer_create(roll_cb, ROLL_TICK_MS, NULL);
    lv_timer_pause(s_roll_timer);
    s_buzz_timer = lv_timer_create(buzz_cb, BUZZ_MS, NULL);
    lv_timer_pause(s_buzz_timer);
    if (board_imu_present()) {
        s_sensor_timer = lv_timer_create(sensor_cb, SENSOR_POLL_MS, NULL);
    }

    layout_dice();
    show_texts();
}

static void destroy(void)
{
    motor(false);
    lv_timer_delete(s_roll_timer);
    lv_timer_delete(s_buzz_timer);
    if (s_sensor_timer) {
        lv_timer_delete(s_sensor_timer);
    }
    s_roll_timer = s_buzz_timer = s_sensor_timer = NULL;
    s_rolling = false;
    s_hint = s_total = s_history_label = s_count_label = NULL;
    for (int d = 0; d < MAX_DICE; d++) {
        s_dice[d].body = NULL;
        memset(s_dice[d].pip, 0, sizeof(s_dice[d].pip));
    }
}

static void pause(void)
{
    if (s_rolling) {
        finish_roll(); /* no animation in the dark: go straight to the result */
    }
    motor(false);
    lv_timer_pause(s_buzz_timer);
    if (s_sensor_timer) {
        lv_timer_pause(s_sensor_timer);
    }
}

static void resume(void)
{
    s_shake_count = 0;
    if (s_sensor_timer) {
        lv_timer_resume(s_sensor_timer);
    }
}

const watch_app_t dice_app = {
    .id = "dice",
    .name = "Dice",
    .icon = LV_SYMBOL_SHUFFLE,
    .create = create,
    .destroy = destroy,
    .pause = pause,
    .resume = resume,
};
