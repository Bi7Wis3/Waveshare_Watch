/* Guided breathing: a circle that grows and shrinks, with a buzz at the start of each breath in and out. */
#include "esp_timer.h"
#include "watch_core.h"

#define PHASES 4
#define FRAME_MS 30
#define BUZZ_ON_MS 60
#define BUZZ_GAP_MS 120
#define CIRCLE_MIN 110
#define CIRCLE_MAX 300
#define CIRCLE_Y (-30) /* from the middle of the screen */

/* Solid shades instead of transparency: on black they look the same and draw faster. */
#define COLOR_RING lv_color_hex(0x2BB3C0)
#define COLOR_OUTER lv_color_hex(0x0A3338)
#define COLOR_MIDDLE lv_color_hex(0x10525A)
#define COLOR_INNER lv_color_hex(0x17707A)

enum { PHASE_IN, PHASE_HOLD_FULL, PHASE_OUT, PHASE_HOLD_EMPTY };

typedef struct {
    const char *name;
    const char *detail;
    uint8_t seconds[PHASES]; /* 0 = phase not used */
} pattern_t;

static const pattern_t PATTERNS[] = {
    {"Calm 4-6", "in 4, out 6", {4, 0, 6, 0}},
    {"Box 4-4-4-4", "in 4, hold 4, out 4, hold 4", {4, 4, 4, 4}},
    {"Relax 4-7-8", "in 4, hold 7, out 8", {4, 7, 8, 0}},
};
#define PATTERN_COUNT ((int)(sizeof(PATTERNS) / sizeof(PATTERNS[0])))

static const uint8_t MINUTES[] = {1, 2, 3, 5, 10};
#define MINUTES_COUNT ((int)(sizeof(MINUTES) / sizeof(MINUTES[0])))
#define DEFAULT_MINUTES_INDEX 2

static int s_pattern, s_minutes; /* places in the lists above */

static bool s_running;       /* a session is on screen and not paused */
static int64_t s_started_us; /* when the current run began */
static int64_t s_banked_us;  /* time from before the last pause */
static int s_shown_step, s_shown_count, s_shown_left, s_shown_size;

static lv_obj_t *s_setup, *s_session, *s_done; /* one full-screen layer each, one visible */
static lv_obj_t *s_pattern_label, *s_pattern_detail, *s_minutes_label;
static lv_obj_t *s_outer, *s_middle, *s_inner;
static lv_obj_t *s_count_label, *s_phase_label, *s_left_label;
static lv_obj_t *s_done_number, *s_done_text;
static lv_timer_t *s_timer, *s_buzz_timer;
static int s_buzz_edges; /* motor switches still to come */

/* ---- Vibration --------------------------------------------------------- */

static void buzz_stop(void)
{
    if (s_buzz_timer) {
        lv_timer_delete(s_buzz_timer);
        s_buzz_timer = NULL;
    }
    board_vibrate(false);
}

static void buzz_cb(lv_timer_t *timer)
{
    s_buzz_edges--;
    bool on = s_buzz_edges % 2;
    if (s_buzz_edges <= 0) {
        buzz_stop();
        return;
    }
    board_vibrate(on);
    lv_timer_set_period(timer, on ? BUZZ_ON_MS : BUZZ_GAP_MS);
}

static void buzz(int times)
{
    buzz_stop();
    s_buzz_edges = 2 * times - 1;
    board_vibrate(true);
    s_buzz_timer = lv_timer_create(buzz_cb, BUZZ_ON_MS, NULL);
}

/* ---- Session ----------------------------------------------------------- */

static int64_t elapsed_us(void)
{
    return s_banked_us + (s_running ? esp_timer_get_time() - s_started_us : 0);
}

static int64_t cycle_us(void)
{
    int seconds = 0;
    for (int i = 0; i < PHASES; i++) {
        seconds += PATTERNS[s_pattern].seconds[i];
    }
    return seconds * 1000000LL;
}

static void show_layer(lv_obj_t *layer)
{
    lv_obj_t *all[] = {s_setup, s_session, s_done};
    for (int i = 0; i < 3; i++) {
        lv_obj_set_flag(all[i], LV_OBJ_FLAG_HIDDEN, all[i] != layer);
    }
}

static void show_circle(int size)
{
    size &= ~1; /* even sizes only, so the centre stays put */
    if (size == s_shown_size) {
        return;
    }
    s_shown_size = size;
    lv_obj_set_size(s_outer, size, size);
    lv_obj_set_size(s_middle, size * 4 / 10 * 2, size * 4 / 10 * 2);
    lv_obj_set_size(s_inner, size * 3 / 10 * 2, size * 3 / 10 * 2);
}

static void show_phase_text(int phase)
{
    lv_label_set_text(s_phase_label, !s_running            ? "Paused"
                                     : phase == PHASE_IN  ? "Breathe in"
                                     : phase == PHASE_OUT ? "Breathe out"
                                                          : "Hold");
}

static void show_left(int seconds)
{
    if (!s_running) {
        lv_label_set_text_fmt(s_left_label, "%02d:%02d, tap to resume", seconds / 60, seconds % 60);
    } else {
        lv_label_set_text_fmt(s_left_label, "%02d:%02d", seconds / 60, seconds % 60);
    }
}

static void finish(int breaths)
{
    s_running = false;
    lv_timer_pause(s_timer);
    buzz_stop();
    int minutes = MINUTES[s_minutes];
    lv_label_set_text_fmt(s_done_number, "%d", minutes);
    lv_label_set_text_fmt(s_done_text, "%s\n%d breaths", minutes == 1 ? "minute" : "minutes", breaths);
    show_layer(s_done);
}

/* Draws the session as it stands now, and buzzes when a new phase has begun. */
static void show_session(void)
{
    const uint8_t *seconds = PATTERNS[s_pattern].seconds;
    int64_t now = elapsed_us();
    int64_t cycle = cycle_us();
    int64_t planned = MINUTES[s_minutes] * 60000000LL;
    int64_t breaths = (planned + cycle - 1) / cycle; /* the last breath is always finished */
    if (now >= breaths * cycle) {
        finish((int)breaths);
        return;
    }

    int phase = 0;
    int64_t into = now % cycle;
    while (into >= seconds[phase] * 1000000LL) {
        into -= seconds[phase] * 1000000LL;
        phase++;
    }
    int64_t length = seconds[phase] * 1000000LL;

    float grown = phase == PHASE_HOLD_FULL ? 1.0f : 0.0f;
    if (phase == PHASE_IN || phase == PHASE_OUT) {
        float p = (float)into / (float)length;
        grown = p * p * (3.0f - 2.0f * p); /* ease in and out */
        if (phase == PHASE_OUT) {
            grown = 1.0f - grown;
        }
    }
    show_circle(CIRCLE_MIN + (int)(grown * (CIRCLE_MAX - CIRCLE_MIN) + 0.5f));

    int count = (int)((length - into + 999999) / 1000000);
    if (count != s_shown_count) {
        s_shown_count = count;
        lv_label_set_text_fmt(s_count_label, "%d", count);
        /* Keep the screen lit. Once a second, not every frame: power.c takes very recent activity on a dark
           screen for a touch and would light it again. */
        lv_display_trigger_activity(NULL);
    }

    int left = now < planned ? (int)((planned - now + 999999) / 1000000) : 0;
    if (left != s_shown_left) {
        s_shown_left = left;
        show_left(left);
    }

    int step = (int)(now / cycle) * PHASES + phase;
    if (step != s_shown_step) {
        s_shown_step = step;
        show_phase_text(phase);
        if (s_running && phase == PHASE_IN) {
            buzz(1);
        } else if (s_running && phase == PHASE_OUT) {
            buzz(2);
        }
    }
}

static void session_run(void)
{
    s_started_us = esp_timer_get_time();
    s_running = true;
    lv_timer_resume(s_timer);
}

static void session_pause(void)
{
    if (!s_running) {
        return;
    }
    s_banked_us = elapsed_us();
    s_running = false;
    lv_timer_pause(s_timer);
    buzz_stop();
    show_phase_text(0);
    show_left(s_shown_left);
}

static void timer_cb(lv_timer_t *timer)
{
    if (watch_alert_active()) {
        /* An alarm covers the screen. It owns the motor now, so end our buzz before its next one. */
        session_pause();
        return;
    }
    show_session();
}

/* ---- Touch ------------------------------------------------------------- */

static void session_cb(lv_event_t *e)
{
    if (s_running) {
        session_pause();
    } else {
        session_run();
        show_phase_text(s_shown_step % PHASES);
        show_left(s_shown_left);
    }
}

static void start_cb(lv_event_t *e)
{
    s_banked_us = 0;
    s_shown_step = s_shown_count = s_shown_left = s_shown_size = -1;
    show_layer(s_session);
    session_run();
    show_session();
}

static void done_cb(lv_event_t *e)
{
    show_layer(s_setup);
}

static void show_choices(void)
{
    lv_label_set_text(s_pattern_label, PATTERNS[s_pattern].name);
    lv_label_set_text(s_pattern_detail, PATTERNS[s_pattern].detail);
    lv_label_set_text_fmt(s_minutes_label, "%d min", MINUTES[s_minutes]);
}

static void pattern_cb(lv_event_t *e)
{
    s_pattern = (s_pattern + 1) % PATTERN_COUNT;
    settings_set_int("br_pat", s_pattern);
    show_choices();
}

static void minutes_cb(lv_event_t *e)
{
    s_minutes = (s_minutes + 1) % MINUTES_COUNT;
    settings_set_int("br_min", MINUTES[s_minutes]);
    show_choices();
}

/* ---- Building ---------------------------------------------------------- */

static lv_obj_t *layer(lv_obj_t *screen)
{
    lv_obj_t *obj = lv_obj_create(screen);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, lv_pct(100), lv_pct(100));
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static lv_obj_t *text(lv_obj_t *parent, int font_size, lv_color_t color, lv_align_t align, int y)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, "");
    lv_obj_set_style_text_font(label, watch_font(font_size), 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(label, align, 0, y);
    return label;
}

static lv_obj_t *pill(lv_obj_t *parent, int width, lv_color_t color, lv_align_t align, int y, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, width, 96);
    lv_obj_set_style_radius(btn, 48, 0);
    lv_obj_set_style_bg_color(btn, color, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_align(btn, align, 0, y);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    return btn;
}

static lv_obj_t *circle(lv_color_t color)
{
    lv_obj_t *obj = lv_obj_create(s_session);
    lv_obj_remove_style_all(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE); /* taps go to the layer */
    lv_obj_set_style_radius(obj, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(obj, color, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_align(obj, LV_ALIGN_CENTER, 0, CIRCLE_Y);
    return obj;
}

static void create_setup(void)
{
    lv_obj_t *title = text(s_setup, 28, WATCH_COLOR_DIM, LV_ALIGN_TOP_MID, WATCH_SAFE_PAD_Y - 14);
    lv_label_set_text(title, "Breathe");

    lv_obj_t *btn = pill(s_setup, 320, COLOR_OUTER, LV_ALIGN_TOP_MID, 88, pattern_cb);
    s_pattern_label = text(btn, 28, WATCH_COLOR_TEXT, LV_ALIGN_CENTER, -15);
    s_pattern_detail = text(btn, 20, WATCH_COLOR_DIM, LV_ALIGN_CENTER, 19);

    btn = pill(s_setup, 320, COLOR_OUTER, LV_ALIGN_TOP_MID, 204, minutes_cb);
    s_minutes_label = text(btn, 28, WATCH_COLOR_TEXT, LV_ALIGN_CENTER, -15);
    lv_label_set_text(text(btn, 20, WATCH_COLOR_DIM, LV_ALIGN_CENTER, 19), "session length");

    btn = pill(s_setup, 260, WATCH_COLOR_ACCENT, LV_ALIGN_BOTTOM_MID, -(WATCH_SAFE_PAD_Y + 20), start_cb);
    lv_label_set_text(text(btn, 28, lv_color_black(), LV_ALIGN_CENTER, 0), "Start");
}

static void create_session(void)
{
    lv_obj_add_event_cb(s_session, session_cb, LV_EVENT_CLICKED, NULL);
    s_outer = circle(COLOR_OUTER);
    lv_obj_set_style_border_width(s_outer, 3, 0);
    lv_obj_set_style_border_color(s_outer, COLOR_RING, 0);
    lv_obj_set_style_border_opa(s_outer, LV_OPA_COVER, 0);
    s_middle = circle(COLOR_MIDDLE);
    s_inner = circle(COLOR_INNER);

    /* The words do not fit in the small circle, so only the count goes inside. */
    s_count_label = text(s_session, 80, WATCH_COLOR_TEXT, LV_ALIGN_CENTER, CIRCLE_Y);
    s_phase_label = text(s_session, 28, WATCH_COLOR_TEXT, LV_ALIGN_CENTER, 146);
    s_left_label = text(s_session, 20, WATCH_COLOR_DIM, LV_ALIGN_BOTTOM_MID, -WATCH_SAFE_PAD_Y);
}

static void create_done(void)
{
    lv_label_set_text(text(s_done, 28, COLOR_RING, LV_ALIGN_TOP_MID, 48), LV_SYMBOL_OK);
    lv_label_set_text(text(s_done, 28, WATCH_COLOR_TEXT, LV_ALIGN_TOP_MID, 90), "Well done");
    s_done_number = text(s_done, 80, WATCH_COLOR_TEXT, LV_ALIGN_CENTER, -70);
    s_done_text = text(s_done, 28, WATCH_COLOR_DIM, LV_ALIGN_CENTER, 25);
    lv_obj_t *btn = pill(s_done, 260, WATCH_COLOR_ACCENT, LV_ALIGN_BOTTOM_MID, -(WATCH_SAFE_PAD_Y + 20), done_cb);
    lv_label_set_text(text(btn, 28, lv_color_black(), LV_ALIGN_CENTER, 0), "Done");
}

static void create(lv_obj_t *screen)
{
    s_pattern = settings_get_int("br_pat", 0);
    if (s_pattern < 0 || s_pattern >= PATTERN_COUNT) {
        s_pattern = 0;
    }
    int32_t minutes = settings_get_int("br_min", MINUTES[DEFAULT_MINUTES_INDEX]);
    s_minutes = DEFAULT_MINUTES_INDEX;
    for (int i = 0; i < MINUTES_COUNT; i++) {
        if (MINUTES[i] == minutes) {
            s_minutes = i;
        }
    }

    s_running = false;
    s_setup = layer(screen);
    s_session = layer(screen);
    s_done = layer(screen);
    create_setup();
    create_session();
    create_done();
    show_choices();
    show_layer(s_setup);

    s_timer = lv_timer_create(timer_cb, FRAME_MS, NULL);
    lv_timer_pause(s_timer);
}

static void destroy(void)
{
    s_running = false;
    buzz_stop();
    lv_timer_delete(s_timer);
    s_timer = NULL;
    s_setup = s_session = s_done = NULL;
    s_pattern_label = s_pattern_detail = s_minutes_label = NULL;
    s_outer = s_middle = s_inner = NULL;
    s_count_label = s_phase_label = s_left_label = NULL;
    s_done_number = s_done_text = NULL;
}

/* The screen went dark: the session waits, paused, until it is tapped again. */
static void pause(void)
{
    session_pause();
    buzz_stop();
}

const watch_app_t breathe_app = {
    .id = "breathe",
    .name = "Breathe",
    .icon = LV_SYMBOL_TINT,
    .create = create,
    .destroy = destroy,
    .pause = pause,
};
