/*
 * Tilt: roll a marble around the glass by tilting the wrist. Green dots score and add time; red rings end
 * the round, and so does the clock.
 */
#include <math.h>
#include "esp_random.h"
#include "esp_timer.h"
#include "watch_core.h"

/* Screen X comes from accel Y and screen Y from accel X, as in the bubble level of the Sensors app. That dot
   moves by (+accel Y, -accel X) and is a bubble, so it goes uphill. A marble goes downhill: both signs are the
   opposite. Flip a sign here if the marble rolls the wrong way on that axis. */
#define TILT_SIGN_X (-1.0f) /* times accel_g[1]; positive = right */
#define TILT_SIGN_Y (+1.0f) /* times accel_g[0]; positive = down */

#define STEP_MS 16
#define MAX_DT 0.05f
#define FILTER_ALPHA 0.3f
#define CALIBRATE_S 0.3f

/* The arena is a rounded rectangle that follows the glass. */
#define ARENA_INSET 14
#define ARENA_RADIUS 106
#define ARENA_OUTLINE 2

#define MARBLE_R 16
#define GLOW_R 21
#define DOT_R 14 /* the target and the hazards */

#define TILT_ACCEL 2200.0f /* px/s2 per g: about 750 at 20 degrees */
#define FRICTION 0.9f      /* share of the speed lost per second */
#define MAX_SPEED 520.0f   /* px/s */
#define BOUNCE 0.45f       /* share of the speed kept when hitting a wall */
#define HARD_HIT 260.0f    /* px/s into the wall that is worth a buzz */

#define BUZZ_BOUNCE_MS 15
#define BUZZ_SCORE_MS 25

#define ROUND_S 20.0f
#define BONUS_S 2.0f
#define MAX_S 30.0f

#define MAX_HAZARDS 6
#define POINTS_PER_HAZARD 5
#define TARGET_MIN_DIST 120
#define HAZARD_MIN_DIST 160

#define TIME_BAR_W 120
#define TIME_BAR_Y 66
#define HUD_HALF_W 90 /* nothing appears under the score and the time bar */
#define HUD_BOTTOM 96

#define COLOR_RED lv_color_hex(0xD93025)

typedef enum { STATE_START, STATE_PLAYING, STATE_PAUSED, STATE_OVER } state_t;

typedef struct {
    float x, y, vx, vy; /* centre, px and px/s */
    lv_obj_t *obj;
} body_t;

static state_t s_state;
static body_t s_marble, s_target, s_hazards[MAX_HAZARDS];
static int s_hazard_count, s_score;
static float s_time_left;

/* Tilt, already turned into screen directions, in g. */
static float s_tilt_x, s_tilt_y;
static float s_level_x, s_level_y; /* the tilt that counts as level this round */
static float s_calibrate_s;
static int s_level_samples;
static bool s_calibrated;

static int64_t s_last_us, s_buzz_until_us; /* buzz: 0 = motor off */

static lv_obj_t *s_start_panel, *s_field, *s_over_panel, *s_pause_label;
static lv_obj_t *s_best_label, *s_score_label, *s_time_bar, *s_final_label, *s_new_best_label;
static lv_timer_t *s_timer;

/* ---- Motor ------------------------------------------------------------- */

static void buzz(int ms)
{
    if (!s_buzz_until_us) {
        board_vibrate(true);
    }
    int64_t until = esp_timer_get_time() + ms * 1000;
    if (until > s_buzz_until_us) {
        s_buzz_until_us = until;
    }
}

static void buzz_stop(void)
{
    if (s_buzz_until_us) {
        s_buzz_until_us = 0;
        board_vibrate(false);
    }
}

/* ---- Screens ----------------------------------------------------------- */

static void set_visible(lv_obj_t *obj, bool visible)
{
    if (visible) {
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

static void set_state(state_t state)
{
    s_state = state;
    set_visible(s_start_panel, state == STATE_START);
    set_visible(s_field, state == STATE_PLAYING || state == STATE_PAUSED);
    set_visible(s_pause_label, state == STATE_PAUSED);
    set_visible(s_over_panel, state == STATE_OVER);
    if (state == STATE_PLAYING) {
        s_last_us = esp_timer_get_time();
        lv_timer_resume(s_timer);
    } else {
        lv_timer_pause(s_timer);
        buzz_stop();
    }
}

static void show_hud(void)
{
    lv_label_set_text_fmt(s_score_label, "%d", s_score);
}

static void show_time_left(void)
{
    int width = (int)(s_time_left * TIME_BAR_W / MAX_S);
    lv_bar_set_value(s_time_bar, width, LV_ANIM_OFF); /* redraws only when the value changes */
}

static void place(const body_t *body, int radius)
{
    lv_obj_set_pos(body->obj, (int)lroundf(body->x) - radius, (int)lroundf(body->y) - radius);
}

/* ---- Game -------------------------------------------------------------- */

static float random_unit(void)
{
    return (esp_random() >> 8) / 16777216.0f; /* 0 <= r < 1 */
}

static bool closer_than(const body_t *a, float x, float y, float distance)
{
    float dx = a->x - x, dy = a->y - y;
    return dx * dx + dy * dy < distance * distance;
}

/* Keeps a circle inside the arena. The arena is every point within ARENA_RADIUS of its core rectangle, so
   straight walls and round corners are one case. Returns the speed at which it hit the wall. */
static float collide_wall(body_t *body, float radius, float bounce)
{
    const float core = ARENA_INSET + ARENA_RADIUS;
    float cx = LV_CLAMP(core, body->x, BOARD_LCD_H_RES - core);
    float cy = LV_CLAMP(core, body->y, BOARD_LCD_V_RES - core);
    float dx = body->x - cx, dy = body->y - cy;
    float distance = sqrtf(dx * dx + dy * dy);
    float limit = ARENA_RADIUS - ARENA_OUTLINE - radius;
    if (distance <= limit) {
        return 0;
    }
    float nx = dx / distance, ny = dy / distance; /* points out of the arena */
    body->x = cx + nx * limit;
    body->y = cy + ny * limit;
    float hit = body->vx * nx + body->vy * ny;
    if (hit <= 0) {
        return 0;
    }
    body->vx -= (1 + bounce) * hit * nx;
    body->vy -= (1 + bounce) * hit * ny;
    return hit;
}

/* Puts a dot at a random spot inside the arena, away from the marble, the score and (if possible) hazards. */
static void random_spot(body_t *body, float marble_distance)
{
    const float margin = ARENA_INSET + DOT_R + 8;
    body->vx = body->vy = 0;
    for (int attempt = 0; attempt < 100; attempt++) {
        body->x = margin + random_unit() * (BOARD_LCD_H_RES - 2 * margin);
        body->y = margin + random_unit() * (BOARD_LCD_V_RES - 2 * margin);
        collide_wall(body, DOT_R + 6, 0); /* pulls it out of the corners */
        bool ok = !closer_than(&s_marble, body->x, body->y, marble_distance) &&
                  !(body->y < HUD_BOTTOM + DOT_R && fabsf(body->x - BOARD_LCD_H_RES / 2) < HUD_HALF_W + DOT_R);
        for (int i = 0; ok && attempt < 50 && i < s_hazard_count; i++) {
            ok = !closer_than(&s_hazards[i], body->x, body->y, 4 * DOT_R);
        }
        if (ok) {
            return;
        }
    }
    /* Never seen in practice: the far side of the arena. */
    body->x = BOARD_LCD_H_RES / 2;
    body->y = s_marble.y < BOARD_LCD_V_RES / 2 ? BOARD_LCD_V_RES - 80 : 120;
}

static void new_target(void)
{
    random_spot(&s_target, TARGET_MIN_DIST);
    place(&s_target, DOT_R);
}

static void add_hazard(void)
{
    if (s_hazard_count == MAX_HAZARDS) {
        return;
    }
    body_t *hazard = &s_hazards[s_hazard_count];
    random_spot(hazard, HAZARD_MIN_DIST);
    float angle = random_unit() * 6.2832f;
    float speed = 35 + random_unit() * 35;
    hazard->vx = cosf(angle) * speed;
    hazard->vy = sinf(angle) * speed;
    s_hazard_count++;
    place(hazard, DOT_R);
    set_visible(hazard->obj, true);
}

static void start_round(void)
{
    s_marble.x = BOARD_LCD_H_RES / 2;
    s_marble.y = BOARD_LCD_V_RES / 2;
    s_marble.vx = s_marble.vy = 0;
    s_score = 0;
    s_time_left = ROUND_S;
    s_hazard_count = 0;
    for (int i = 0; i < MAX_HAZARDS; i++) {
        set_visible(s_hazards[i].obj, false);
    }
    s_calibrated = false;
    s_calibrate_s = 0;
    s_level_x = s_level_y = 0;
    s_level_samples = 0;

    place(&s_marble, GLOW_R);
    new_target();
    show_hud();
    show_time_left();
    set_state(STATE_PLAYING);
}

static void end_round(void)
{
    bool new_best = s_score > settings_get_int("tilt_best", 0);
    if (new_best) {
        settings_set_int("tilt_best", s_score);
    }
    lv_label_set_text_fmt(s_final_label, "%d", s_score);
    set_visible(s_new_best_label, new_best);
    set_state(STATE_OVER);
}

/* The first moments of a round: the average tilt becomes "level". */
static void calibrate(float dt, bool have_sample, float x, float y)
{
    if (have_sample) {
        s_level_x += x;
        s_level_y += y;
        s_level_samples++;
    }
    s_calibrate_s += dt;
    if (s_calibrate_s >= CALIBRATE_S && s_level_samples > 0) {
        s_level_x /= s_level_samples;
        s_level_y /= s_level_samples;
        s_tilt_x = s_level_x;
        s_tilt_y = s_level_y;
        s_calibrated = true;
    }
}

static void move_marble(float dt)
{
    s_marble.vx += (s_tilt_x - s_level_x) * TILT_ACCEL * dt;
    s_marble.vy += (s_tilt_y - s_level_y) * TILT_ACCEL * dt;
    s_marble.vx -= s_marble.vx * FRICTION * dt;
    s_marble.vy -= s_marble.vy * FRICTION * dt;
    float speed = sqrtf(s_marble.vx * s_marble.vx + s_marble.vy * s_marble.vy);
    if (speed > MAX_SPEED) {
        s_marble.vx *= MAX_SPEED / speed;
        s_marble.vy *= MAX_SPEED / speed;
    }
    s_marble.x += s_marble.vx * dt;
    s_marble.y += s_marble.vy * dt;
    if (collide_wall(&s_marble, MARBLE_R, BOUNCE) > HARD_HIT) {
        buzz(BUZZ_BOUNCE_MS);
    }
    place(&s_marble, GLOW_R);
}

static void timer_cb(lv_timer_t *timer)
{
    if (watch_alert_active()) {
        s_buzz_until_us = 0; /* an alarm or the countdown rang: the motor is theirs now */
        set_state(STATE_PAUSED);
        return;
    }
    int64_t now = esp_timer_get_time();
    float dt = (now - s_last_us) / 1e6f;
    s_last_us = now;
    if (dt > MAX_DT) {
        dt = MAX_DT;
    }
    if (s_buzz_until_us && now >= s_buzz_until_us) {
        buzz_stop();
    }

    board_imu_data_t imu;
    bool have_sample = board_imu_read(&imu) == ESP_OK;
    float x = have_sample ? TILT_SIGN_X * imu.accel_g[1] : 0;
    float y = have_sample ? TILT_SIGN_Y * imu.accel_g[0] : 0;
    if (!s_calibrated) {
        calibrate(dt, have_sample, x, y);
        return;
    }
    lv_display_trigger_activity(NULL); /* no touches while playing: keep the screen lit */
    if (have_sample) {
        s_tilt_x += FILTER_ALPHA * (x - s_tilt_x);
        s_tilt_y += FILTER_ALPHA * (y - s_tilt_y);
    }

    move_marble(dt);
    for (int i = 0; i < s_hazard_count; i++) {
        body_t *hazard = &s_hazards[i];
        hazard->x += hazard->vx * dt;
        hazard->y += hazard->vy * dt;
        collide_wall(hazard, DOT_R, 1);
        place(hazard, DOT_R);
        if (closer_than(hazard, s_marble.x, s_marble.y, MARBLE_R + DOT_R)) {
            end_round();
            return;
        }
    }

    s_time_left -= dt;
    if (closer_than(&s_target, s_marble.x, s_marble.y, MARBLE_R + DOT_R)) {
        s_score++;
        s_time_left = LV_MIN(s_time_left + BONUS_S, MAX_S);
        buzz(BUZZ_SCORE_MS);
        if (s_score % POINTS_PER_HAZARD == 0) {
            add_hazard();
        }
        new_target();
        show_hud();
    }
    if (s_time_left <= 0) {
        end_round();
        return;
    }
    show_time_left();
}

/* ---- App --------------------------------------------------------------- */

static void play_cb(lv_event_t *e)
{
    if (s_timer) {
        start_round();
    }
}

/* A tap anywhere pauses and continues. */
static void tap_cb(lv_event_t *e)
{
    if (s_state == STATE_PLAYING) {
        set_state(STATE_PAUSED);
    } else if (s_state == STATE_PAUSED) {
        set_state(STATE_PLAYING);
    }
}

/* A plain object that lets touches through to the screen. */
static lv_obj_t *shape(lv_obj_t *parent, int w, int h)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(obj, w, h);
    return obj;
}

static lv_obj_t *circle(lv_obj_t *parent, int radius, lv_color_t color, lv_opa_t opa)
{
    lv_obj_t *obj = shape(parent, 2 * radius, 2 * radius);
    lv_obj_set_style_radius(obj, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(obj, color, 0);
    lv_obj_set_style_bg_opa(obj, opa, 0);
    return obj;
}

static lv_obj_t *label(lv_obj_t *parent, const char *text, int font, lv_color_t color, lv_align_t align, int y)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_label_set_text(obj, text);
    lv_obj_set_style_text_font(obj, watch_font(font), 0);
    lv_obj_set_style_text_color(obj, color, 0);
    lv_obj_align(obj, align, 0, y);
    return obj;
}

static void play_button(lv_obj_t *parent, const char *text)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, 260, 96);
    lv_obj_set_style_radius(btn, 48, 0);
    lv_obj_set_style_bg_color(btn, WATCH_COLOR_ACCENT, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -(WATCH_SAFE_PAD_Y + 20));
    lv_obj_add_event_cb(btn, play_cb, LV_EVENT_CLICKED, NULL);
    label(btn, text, 28, lv_color_black(), LV_ALIGN_CENTER, 0);
}

static void create_field(lv_obj_t *screen)
{
    s_field = shape(screen, lv_pct(100), lv_pct(100));

    s_score_label = label(s_field, "0", 28, WATCH_COLOR_TEXT, LV_ALIGN_TOP_MID, 28);
    s_time_bar = lv_bar_create(s_field);
    lv_obj_remove_style_all(s_time_bar);
    lv_obj_remove_flag(s_time_bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(s_time_bar, TIME_BAR_W, 6);
    lv_obj_align(s_time_bar, LV_ALIGN_TOP_MID, 0, TIME_BAR_Y);
    lv_bar_set_range(s_time_bar, 0, TIME_BAR_W);
    lv_obj_set_style_radius(s_time_bar, 3, 0);
    lv_obj_set_style_bg_color(s_time_bar, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_bg_opa(s_time_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_time_bar, 3, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_time_bar, WATCH_COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_time_bar, LV_OPA_COVER, LV_PART_INDICATOR);

    s_target.obj = circle(s_field, DOT_R, WATCH_COLOR_GOOD, LV_OPA_COVER);
    for (int i = 0; i < MAX_HAZARDS; i++) {
        /* Rings, so they differ from the target in more than colour. */
        s_hazards[i].obj = circle(s_field, DOT_R, WATCH_COLOR_BG, LV_OPA_COVER);
        lv_obj_set_style_border_width(s_hazards[i].obj, 8, 0);
        lv_obj_set_style_border_color(s_hazards[i].obj, COLOR_RED, 0);
    }

    /* The marble: a faint glow, the ball and a highlight. */
    s_marble.obj = circle(s_field, GLOW_R, WATCH_COLOR_ACCENT, LV_OPA_30);
    lv_obj_t *ball = circle(s_marble.obj, MARBLE_R, WATCH_COLOR_ACCENT, LV_OPA_COVER);
    lv_obj_center(ball);
    lv_obj_t *highlight = circle(ball, 4, lv_color_hex(0xFFE0B0), LV_OPA_COVER);
    lv_obj_align(highlight, LV_ALIGN_CENTER, -5, -6);

    s_pause_label = label(s_field, "Paused - tap to continue", 28, WATCH_COLOR_TEXT, LV_ALIGN_CENTER, 0);
}

static void create(lv_obj_t *screen)
{
    lv_obj_add_event_cb(screen, tap_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *arena = shape(screen, BOARD_LCD_H_RES - 2 * ARENA_INSET, BOARD_LCD_V_RES - 2 * ARENA_INSET);
    lv_obj_set_pos(arena, ARENA_INSET, ARENA_INSET);
    lv_obj_set_style_radius(arena, ARENA_RADIUS, 0);
    lv_obj_set_style_border_width(arena, ARENA_OUTLINE, 0);
    lv_obj_set_style_border_color(arena, WATCH_COLOR_DIM, 0);
    lv_obj_set_style_border_opa(arena, LV_OPA_50, 0);

    create_field(screen);

    s_start_panel = shape(screen, lv_pct(100), lv_pct(100));
    label(s_start_panel, "Tilt", 28, WATCH_COLOR_DIM, LV_ALIGN_TOP_MID, WATCH_SAFE_PAD_Y - 14);
    s_best_label = label(s_start_panel, "", 28, WATCH_COLOR_ACCENT, LV_ALIGN_CENTER, -80);
    lv_label_set_text_fmt(s_best_label, "Best %d", (int)settings_get_int("tilt_best", 0));
    if (board_imu_present()) {
        label(s_start_panel, "Tilt your wrist to roll", 28, WATCH_COLOR_TEXT, LV_ALIGN_CENTER, -20);
        play_button(s_start_panel, "Play");
    } else {
        label(s_start_panel, "No motion sensor", 28, WATCH_COLOR_TEXT, LV_ALIGN_CENTER, -20);
    }

    s_over_panel = shape(screen, lv_pct(100), lv_pct(100));
    label(s_over_panel, "Game over", 28, WATCH_COLOR_DIM, LV_ALIGN_TOP_MID, WATCH_SAFE_PAD_Y - 14);
    s_final_label = label(s_over_panel, "0", 80, WATCH_COLOR_TEXT, LV_ALIGN_CENTER, -80);
    s_new_best_label = label(s_over_panel, "New best!", 28, WATCH_COLOR_GOOD, LV_ALIGN_CENTER, 0);
    play_button(s_over_panel, "Again");

    s_timer = lv_timer_create(timer_cb, STEP_MS, NULL);
    set_state(STATE_START);
}

static void destroy(void)
{
    lv_timer_delete(s_timer);
    s_timer = NULL;
    s_state = STATE_START; /* a late tap on the closing screen does nothing */
    s_buzz_until_us = 0;
    board_vibrate(false);
    s_start_panel = s_field = s_over_panel = s_pause_label = NULL;
    s_best_label = s_score_label = s_time_bar = s_final_label = s_new_best_label = NULL;
    s_marble.obj = s_target.obj = NULL;
    for (int i = 0; i < MAX_HAZARDS; i++) {
        s_hazards[i].obj = NULL;
    }
}

static void pause(void)
{
    if (s_state == STATE_PLAYING) {
        set_state(STATE_PAUSED);
    }
    lv_timer_pause(s_timer);
    s_buzz_until_us = 0;
    board_vibrate(false);
}

static void resume(void)
{
    /* A round that was going on waits for a tap. */
    if (s_state == STATE_PLAYING) {
        set_state(STATE_PAUSED);
    }
}

const watch_app_t tilt_app = {
    .id = "tilt",
    .name = "Tilt",
    .icon = LV_SYMBOL_NEXT,
    .create = create,
    .destroy = destroy,
    .pause = pause,
    .resume = resume,
};
