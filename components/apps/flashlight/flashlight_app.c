/* Screen torch: the whole screen as a light, at full brightness. Tap for off/on, swipe up/down for the mode. */
#include "watch_core.h"

#define LABEL_MS 1500
#define AWAKE_MS 1000 /* well below the shortest screen timeout */
#define MORSE_UNIT_MS 200
#define MORSE_POLL_MS 20

enum { MODE_WHITE, MODE_RED, MODE_WARM, MODE_SOS, MODE_COUNT };

static const struct {
    const char *name;
    uint32_t color;
} s_modes[MODE_COUNT] = {
    [MODE_WHITE] = {"White", 0xFFFFFF},
    [MODE_RED] = {"Red", 0xFF0000},
    [MODE_WARM] = {"Warm", 0xFFB060},
    [MODE_SOS] = {"SOS", 0xFFFFFF},
};

/* One character per unit: dot 1, dash 3, gap in a letter 1, between letters 3, before the repeat 7. */
static const char s_morse[] = "10101" "000" "11101110111" "000" "10101" "0000000";
#define MORSE_UNITS (sizeof(s_morse) - 1)

static int s_mode;
static bool s_on;      /* the light is switched on */
static bool s_boosted; /* the brightness is ours; the user's is in s_user_brightness */
static uint8_t s_user_brightness;
static bool s_painted; /* the screen shows the light colour, not black */
static uint32_t s_morse_start;

static lv_obj_t *s_screen, *s_label;
static lv_timer_t *s_awake_timer, *s_morse_timer, *s_label_timer;

static void boost(bool on)
{
    if (on == s_boosted) {
        return;
    }
    if (on) {
        s_user_brightness = watch_brightness_get();
    }
    s_boosted = on;
    watch_brightness_set(on ? 255 : s_user_brightness, false);
}

static void paint(bool lit)
{
    s_painted = lit;
    lv_obj_set_style_bg_color(s_screen, lit ? lv_color_hex(s_modes[s_mode].color) : WATCH_COLOR_BG, 0);
    lv_color_t text = lit ? lv_color_black() : s_on ? WATCH_COLOR_TEXT : WATCH_COLOR_DIM;
    lv_obj_set_style_text_color(s_label, text, 0);
}

/* Brightness and timers that belong to the light; all of it stops while the screen is dark. */
static void run(bool lit)
{
    boost(lit);
    if (lit) {
        lv_display_trigger_activity(NULL);
        lv_timer_resume(s_awake_timer);
    } else {
        lv_timer_pause(s_awake_timer);
    }
    if (lit && s_mode == MODE_SOS) {
        s_morse_start = lv_tick_get();
        lv_timer_resume(s_morse_timer);
    } else {
        lv_timer_pause(s_morse_timer);
    }
}

static void show_light(bool on)
{
    s_on = on;
    paint(on);
    run(on);
    lv_timer_pause(s_label_timer);
    lv_label_set_text(s_label, "Tap for light");
    lv_obj_set_flag(s_label, LV_OBJ_FLAG_HIDDEN, on);
}

static void set_mode(int mode)
{
    s_mode = mode;
    settings_set_int("torch_mode", mode);
    show_light(true);
    lv_label_set_text(s_label, s_modes[mode].name);
    lv_obj_remove_flag(s_label, LV_OBJ_FLAG_HIDDEN);
    lv_timer_reset(s_label_timer);
    lv_timer_resume(s_label_timer);
}

static void awake_cb(lv_timer_t *timer)
{
    lv_display_trigger_activity(NULL);
}

/* Follows the clock instead of counting calls, so slow redraws do not stretch the signal. */
static void morse_cb(lv_timer_t *timer)
{
    bool lit = s_morse[lv_tick_elaps(s_morse_start) / MORSE_UNIT_MS % MORSE_UNITS] == '1';
    if (lit != s_painted) {
        paint(lit);
    }
}

static void label_cb(lv_timer_t *timer)
{
    lv_obj_add_flag(s_label, LV_OBJ_FLAG_HIDDEN);
    lv_timer_pause(timer);
}

static void tap_cb(lv_event_t *e)
{
    /* A swipe nobody used (to the left) also ends in a click. */
    lv_indev_t *indev = lv_indev_active();
    if (!s_screen || (indev && lv_indev_get_gesture_dir(indev) != LV_DIR_NONE)) {
        return;
    }
    show_light(!s_on);
}

static void create(lv_obj_t *screen)
{
    s_mode = settings_get_int("torch_mode", MODE_WHITE);
    if (s_mode < 0 || s_mode >= MODE_COUNT) {
        s_mode = MODE_WHITE;
    }

    /* The screen itself is the light and the button, so swipes need no bubbling. */
    s_screen = screen;
    lv_obj_set_style_bg_grad_dir(screen, LV_GRAD_DIR_NONE, 0); /* a plain colour, whatever the background is */
    lv_obj_add_flag(screen, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(screen, tap_cb, LV_EVENT_CLICKED, NULL);

    s_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s_label, watch_font(28), 0);
    lv_obj_center(s_label);

    s_awake_timer = lv_timer_create(awake_cb, AWAKE_MS, NULL);
    s_morse_timer = lv_timer_create(morse_cb, MORSE_POLL_MS, NULL);
    s_label_timer = lv_timer_create(label_cb, LABEL_MS, NULL);
    show_light(true);
}

static void destroy(void)
{
    boost(false);
    lv_timer_delete(s_awake_timer);
    lv_timer_delete(s_morse_timer);
    lv_timer_delete(s_label_timer);
    s_awake_timer = s_morse_timer = s_label_timer = NULL;
    s_screen = s_label = NULL;
}

static void pause(void)
{
    run(false);
}

static void resume(void)
{
    if (s_on) {
        paint(true);
        run(true);
    }
}

static bool on_gesture(lv_dir_t dir)
{
    if (dir != LV_DIR_TOP && dir != LV_DIR_BOTTOM) {
        return false;
    }
    int step = dir == LV_DIR_TOP ? 1 : MODE_COUNT - 1;
    set_mode((s_mode + step) % MODE_COUNT);
    return true;
}

const watch_app_t flashlight_app = {
    .id = "flashlight",
    .name = "Flashlight",
    .icon = LV_SYMBOL_CHARGE,
    .create = create,
    .destroy = destroy,
    .pause = pause,
    .resume = resume,
    .on_gesture = on_gesture,
};
