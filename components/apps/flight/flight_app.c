/*
 * Flight instrument for a paramotor, fed by the phone's GPS. Three pages: the instruments, the surroundings
 * (track, takeoff point and a distance ring) and a summary with the controls. Swipe up or down, or tap the dots
 * at the bottom. Made to be read at a glance in sunlight and used with gloves: few things, all of them large.
 *
 * The flight itself is kept by the GPS service, so it goes on when this app is closed.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "gps_math.h"
#include "watch_core.h"

#define UPDATE_MS 250
#define KEEP_LIT_MS (10 * 60 * 1000) /* a flight without fixes for this long no longer keeps the screen on */

enum { PAGE_INSTRUMENTS, PAGE_MAP, PAGE_SUMMARY, PAGE_COUNT };

#define DOT_W 90 /* what can be tapped; the dot itself is smaller */
#define DOT_H 64
#define DOT_SIZE 22

#define MAP_H (BOARD_LCD_V_RES - DOT_H)
#define MAP_X (BOARD_LCD_H_RES / 2) /* the pilot */
#define MAP_Y 232
#define RING_R 146
#define TRACK_MAX 400 /* points drawn; a longer track is thinned out */

#define ASK_MS 4000  /* how long a button waits for the second tap */
#define NOTE_MS 2500 /* how long it shows what happened */

/* Brighter than the red used on buttons: this is thin text in sunlight. */
#define COLOR_DOWN lv_color_hex(0xFF5A4F)
#define COLOR_WARN lv_color_hex(0xFFC53D)
#define COLOR_ASK lv_color_hex(0xD93025)

static lv_timer_t *s_timer; /* NULL = closed: late events on the old screen do nothing */
static int s_page;
static lv_obj_t *s_pages[PAGE_COUNT], *s_dots[PAGE_COUNT];

static watch_gps_fix_t s_fix;
static bool s_fresh; /* s_fix is recent enough to show */
static watch_flight_t s_flight;

/* ---- Helpers ------------------------------------------------------------ */

static lv_obj_t *shape(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    return obj;
}

/* A label centred on `x`. */
static lv_obj_t *label(lv_obj_t *parent, const char *text, int font, lv_color_t color, int x, int y)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_label_set_text(obj, text);
    lv_obj_set_style_text_font(obj, watch_font(font), 0);
    lv_obj_set_style_text_color(obj, color, 0);
    lv_obj_align(obj, LV_ALIGN_TOP_MID, x - BOARD_LCD_H_RES / 2, y);
    return obj;
}

/* Only touches what changed, so the screen is not redrawn for nothing. */
static void show(lv_obj_t *obj, const char *text, lv_color_t color)
{
    if (strcmp(lv_label_get_text(obj), text) != 0) {
        lv_label_set_text(obj, text);
    }
    if (!lv_color_eq(lv_obj_get_style_text_color(obj, LV_PART_MAIN), color)) {
        lv_obj_set_style_text_color(obj, color, 0);
    }
}

static void format_distance(char *out, size_t len, float m)
{
    if (m < 1000) {
        snprintf(out, len, "%d m", (int)lroundf(m));
    } else {
        snprintf(out, len, m < 100000 ? "%.1f km" : "%.0f km", m / 1000);
    }
}

static void format_time(char *out, size_t len, uint32_t s)
{
    if (s < 3600) {
        snprintf(out, len, "%u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
    } else {
        snprintf(out, len, "%u:%02u:%02u", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
    }
}

/* What the position is worth right now. */
static void gps_state(char *out, size_t len, lv_color_t *color)
{
    if (s_fresh) {
        *color = s_fix.accuracy_m <= 15 ? WATCH_COLOR_GOOD : COLOR_WARN;
        if (s_fix.accuracy_m > 0) {
            snprintf(out, len, "%s %d m", watch_gps_simulated() ? "SIM" : "GPS", (int)lroundf(s_fix.accuracy_m));
        } else {
            snprintf(out, len, "%s ok", watch_gps_simulated() ? "SIM" : "GPS");
        }
    } else {
        bool phone = watch_bt_is_connected();
        *color = phone ? COLOR_WARN : COLOR_DOWN;
        snprintf(out, len, phone ? "Waiting for fix" : "No phone");
    }
}

/* An arrowhead around a point; `deg` clockwise from up. */
static void draw_arrow(lv_layer_t *layer, float x, float y, float size, float deg, lv_color_t color)
{
    /* Tip, right, notch, left; pointing up. */
    static const float SHAPE[4][2] = {{0, -1}, {0.75f, 0.9f}, {0, 0.5f}, {-0.75f, 0.9f}};
    float c = cosf(deg * (float)M_PI / 180) * size, s = sinf(deg * (float)M_PI / 180) * size;
    lv_point_precise_t p[4];
    for (int i = 0; i < 4; i++) {
        p[i].x = lroundf(x + SHAPE[i][0] * c - SHAPE[i][1] * s);
        p[i].y = lroundf(y + SHAPE[i][0] * s + SHAPE[i][1] * c);
    }
    lv_draw_triangle_dsc_t dsc;
    lv_draw_triangle_dsc_init(&dsc);
    dsc.color = color;
    for (int side = 1; side <= 3; side += 2) {
        dsc.p[0] = p[0];
        dsc.p[1] = p[side];
        dsc.p[2] = p[2];
        lv_draw_triangle(layer, &dsc);
    }
}

/* A small object that shows one arrow. */
typedef struct {
    lv_obj_t *obj;
    float deg;
    lv_color_t color;
} arrow_t;

static void arrow_draw_cb(lv_event_t *e)
{
    const arrow_t *arrow = lv_event_get_user_data(e);
    lv_area_t area;
    lv_obj_get_coords(lv_event_get_target_obj(e), &area);
    draw_arrow(lv_event_get_layer(e), (area.x1 + area.x2) / 2.0f, (area.y1 + area.y2) / 2.0f,
               lv_area_get_width(&area) / 2.0f - 1, arrow->deg, arrow->color);
}

static void arrow_create(arrow_t *arrow, lv_obj_t *parent, int x, int y, int size)
{
    arrow->obj = shape(parent, x, y, size, size);
    arrow->deg = 0;
    arrow->color = WATCH_COLOR_DIM;
    lv_obj_add_event_cb(arrow->obj, arrow_draw_cb, LV_EVENT_DRAW_MAIN, arrow);
}

static void arrow_show(arrow_t *arrow, bool visible, float deg, lv_color_t color)
{
    lv_obj_set_flag(arrow->obj, LV_OBJ_FLAG_HIDDEN, !visible);
    if (fabsf(deg - arrow->deg) >= 1 || !lv_color_eq(color, arrow->color)) {
        arrow->deg = deg;
        arrow->color = color;
        lv_obj_invalidate(arrow->obj);
    }
}

/* ---- Page 1: instruments ------------------------------------------------ */

#define CLIMB_X 115 /* the two columns at the bottom */
#define TIME_X 295

static lv_obj_t *s_gps, *s_speed, *s_height, *s_climb, *s_time;
static arrow_t s_climb_arrow;

static void create_instruments(lv_obj_t *page)
{
    s_gps = label(page, "", 28, WATCH_COLOR_DIM, 205, 20);
    s_speed = label(page, "", 150, WATCH_COLOR_TEXT, 205, 14);
    label(page, "km/h", 28, WATCH_COLOR_DIM, 205, 164);
    s_height = label(page, "", 104, WATCH_COLOR_TEXT, 205, 176);
    label(page, "m above takeoff", 28, WATCH_COLOR_DIM, 205, 284);
    s_climb = label(page, "", 64, WATCH_COLOR_TEXT, CLIMB_X + 18, 318);
    arrow_create(&s_climb_arrow, page, CLIMB_X - 80, 336, 42);
    label(page, "m/s", 28, WATCH_COLOR_DIM, CLIMB_X + 18, 388);
    s_time = label(page, "", 40, WATCH_COLOR_TEXT, TIME_X, 341);
    label(page, "flight time", 28, WATCH_COLOR_DIM, TIME_X, 388);
}

static void update_instruments(void)
{
    char text[32];
    lv_color_t color;
    gps_state(text, sizeof(text), &color);
    show(s_gps, text, color);

    format_time(text, sizeof(text), s_flight.time_s);
    show(s_time, text, s_flight.phase == WATCH_FLIGHT_FLYING ? WATCH_COLOR_TEXT : WATCH_COLOR_DIM);

    if (!s_fresh) {
        show(s_speed, "--", WATCH_COLOR_DIM);
        show(s_height, "--", WATCH_COLOR_DIM);
        show(s_climb, "--", WATCH_COLOR_DIM);
        arrow_show(&s_climb_arrow, false, 0, WATCH_COLOR_DIM);
        return;
    }
    snprintf(text, sizeof(text), "%d", (int)lroundf(s_fix.speed_kmh));
    show(s_speed, text, WATCH_COLOR_TEXT);
    snprintf(text, sizeof(text), "%d", (int)lroundf(s_flight.height_m));
    show(s_height, text, WATCH_COLOR_TEXT);

    float climb = s_flight.climb_ms;
    bool level = fabsf(climb) < 0.2f;
    color = level ? WATCH_COLOR_TEXT : climb > 0 ? WATCH_COLOR_GOOD : COLOR_DOWN;
    snprintf(text, sizeof(text), "%.1f", fabsf(climb));
    show(s_climb, text, color);
    arrow_show(&s_climb_arrow, !level, climb > 0 ? 0 : 180, color);
}

/* ---- Page 2: surroundings ----------------------------------------------- */

/* Everything the drawing needs, worked out once per fix: the draw callback runs once for every strip of the
   screen. All points are pixels from the pilot. */
typedef struct {
    float px_per_m, up_deg; /* the scale, and the direction that is up on the screen */
    float pilot_deg;
    bool have_position, have_takeoff, fresh;
    lv_point_t takeoff;
    int count;
    lv_point_t track[TRACK_MAX];
    watch_track_point_t points[TRACK_MAX];
} map_t;

static map_t *s_map; /* in external RAM; NULL when closed */
static bool s_heading_up;
static int s_ring_m;
static int64_t s_drawn_fix_us;
static lv_obj_t *s_map_obj, *s_home, *s_home_text, *s_scale, *s_north;
static arrow_t s_home_arrow;

/* Pixels from the pilot of a place on earth. A tile layer needs this too. */
static lv_point_t project(const map_t *map, double lat, double lon)
{
    float east, north;
    gps_offset_m(s_fix.lat, s_fix.lon, lat, lon, &east, &north);
    float up = map->up_deg * (float)M_PI / 180;
    return (lv_point_t){lroundf((east * cosf(up) - north * sinf(up)) * map->px_per_m),
                        lroundf(-(east * sinf(up) + north * cosf(up)) * map->px_per_m)};
}

static void draw_track(lv_layer_t *layer, const map_t *map, int x, int y)
{
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.color = WATCH_COLOR_ACCENT;
    dsc.width = 5;
    dsc.round_end = 1;
    const lv_area_t *clip = &layer->_clip_area;
    for (int i = 0; i + 1 < map->count; i++) {
        lv_point_t a = map->track[i], b = map->track[i + 1];
        if (LV_MAX(a.y, b.y) + y + 4 < clip->y1 || LV_MIN(a.y, b.y) + y - 4 > clip->y2 ||
            LV_MAX(a.x, b.x) + x + 4 < clip->x1 || LV_MIN(a.x, b.x) + x - 4 > clip->x2) {
            continue; /* not in this strip */
        }
        dsc.p1 = (lv_point_precise_t){a.x + x, a.y + y};
        dsc.p2 = (lv_point_precise_t){b.x + x, b.y + y};
        lv_draw_line(layer, &dsc);
    }
}

static void draw_ring(lv_layer_t *layer, int x, int y)
{
    lv_draw_arc_dsc_t dsc;
    lv_draw_arc_dsc_init(&dsc);
    dsc.color = WATCH_COLOR_DIM;
    dsc.width = 3;
    dsc.center = (lv_point_t){x, y};
    dsc.radius = RING_R;
    dsc.start_angle = 0;
    dsc.end_angle = 360;
    lv_draw_arc(layer, &dsc);
}

static void draw_takeoff(lv_layer_t *layer, const map_t *map, int x, int y)
{
    const int r = 12;
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = WATCH_COLOR_GOOD;
    dsc.radius = LV_RADIUS_CIRCLE;
    dsc.border_width = 4;
    dsc.border_color = WATCH_COLOR_TEXT;
    x += map->takeoff.x;
    y += map->takeoff.y;
    const lv_area_t area = {x - r, y - r, x + r, y + r};
    lv_draw_rect(layer, &dsc, &area);
}

static void map_draw_cb(lv_event_t *e)
{
    const map_t *map = s_map;
    if (!map) {
        return;
    }
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t area;
    lv_obj_get_coords(lv_event_get_target_obj(e), &area);
    int x = area.x1 + MAP_X, y = area.y1 + MAP_Y;

    /* From the bottom up. Map tiles would go first, placed with project(). */
    draw_ring(layer, x, y);
    if (!map->have_position) {
        return;
    }
    draw_track(layer, map, x, y);
    if (map->have_takeoff) {
        draw_takeoff(layer, map, x, y);
    }
    draw_arrow(layer, x, y, 26, map->pilot_deg, WATCH_COLOR_BG); /* a dark rim, to stand out from the track */
    draw_arrow(layer, x, y, 21, map->pilot_deg, map->fresh ? WATCH_COLOR_TEXT : WATCH_COLOR_DIM);
}

static void update_map(bool force)
{
    if (!s_map) {
        return;
    }
    map_t *map = s_map;
    bool flight = s_flight.phase != WATCH_FLIGHT_GROUND;
    float up = s_heading_up ? s_flight.course_deg : 0;
    lv_color_t color;
    char text[48];

    /* The line at the top. */
    if (s_fresh) {
        show(s_home_text, flight ? "Takeoff" : "No takeoff yet", WATCH_COLOR_DIM);
    } else {
        gps_state(text, sizeof(text), &color);
        show(s_home_text, text, color);
    }
    format_distance(text, sizeof(text), s_flight.home_m);
    show(s_home, !flight ? "" : s_fresh ? text : "--", s_fresh ? WATCH_COLOR_TEXT : WATCH_COLOR_DIM);
    arrow_show(&s_home_arrow, flight && s_fresh && s_flight.home_m >= 10, s_flight.home_deg - up, WATCH_COLOR_GOOD);

    /* The drawing, when there is a new fix or something else changed. */
    int64_t fix_us = esp_timer_get_time() - s_fix.age_ms * 1000;
    bool same_fix = llabs(fix_us - s_drawn_fix_us) < 100000;
    if (!force && same_fix && map->fresh == s_fresh && map->have_takeoff == flight) {
        return;
    }
    s_drawn_fix_us = fix_us;
    s_ring_m = gps_ring_m(s_flight.home_m, s_ring_m);
    map->have_position = s_fix.valid;
    map->have_takeoff = flight;
    map->fresh = s_fresh;
    map->up_deg = up;
    map->pilot_deg = s_flight.course_deg - up;
    map->px_per_m = (float)RING_R / s_ring_m;
    map->count = 0;
    if (s_fix.valid && flight) {
        map->count = watch_flight_track(map->points, TRACK_MAX);
        for (int i = 0; i < map->count; i++) {
            map->track[i] = project(map, map->points[i].lat, map->points[i].lon);
        }
        map->takeoff = project(map, s_flight.takeoff_lat, s_flight.takeoff_lon);
        float far = hypotf(map->takeoff.x, map->takeoff.y);
        if (far > RING_R) { /* beyond the largest ring: on its edge, in the right direction */
            map->takeoff.x = lroundf(map->takeoff.x * RING_R / far);
            map->takeoff.y = lroundf(map->takeoff.y * RING_R / far);
        }
    }
    format_distance(text, sizeof(text), s_ring_m);
    if (s_ring_m >= 1000) {
        snprintf(text, sizeof(text), "%d km", s_ring_m / 1000);
    }
    size_t used = strlen(text);
    snprintf(text + used, sizeof(text) - used, "  %s", s_heading_up ? "Heading up" : "North up");
    show(s_scale, text, WATCH_COLOR_TEXT);
    float rad = up * (float)M_PI / 180;
    lv_obj_align(s_north, LV_ALIGN_TOP_LEFT, MAP_X - 16 - lroundf(sinf(rad) * RING_R),
                 MAP_Y - 17 - lroundf(cosf(rad) * RING_R));
    lv_obj_invalidate(s_map_obj);
}

static void map_tap_cb(lv_event_t *e)
{
    if (s_timer) {
        s_heading_up = !s_heading_up;
        update_map(true);
    }
}

static void create_map(lv_obj_t *page)
{
    s_map = heap_caps_calloc(1, sizeof(*s_map), MALLOC_CAP_SPIRAM);
    s_ring_m = 0;
    s_map_obj = shape(page, 0, 0, BOARD_LCD_H_RES, MAP_H);
    lv_obj_add_flag(s_map_obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_map_obj, map_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    lv_obj_add_event_cb(s_map_obj, map_tap_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *row = shape(page, 0, 22, BOARD_LCD_H_RES, 50);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 12, 0);
    s_home_text = label(row, "", 28, WATCH_COLOR_DIM, 0, 0);
    s_home = label(row, "", 40, WATCH_COLOR_TEXT, 0, 0);
    arrow_create(&s_home_arrow, row, 0, 0, 40);

    s_scale = label(page, "", 28, WATCH_COLOR_TEXT, MAP_X, 394);
    s_north = label(page, "N", 28, WATCH_COLOR_TEXT, 0, 0);
    lv_obj_set_width(s_north, 32);
    lv_obj_set_style_text_align(s_north, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *const over_track[] = {s_scale, s_north};
    for (int i = 0; i < 2; i++) {
        lv_obj_set_style_bg_color(over_track[i], WATCH_COLOR_BG, 0);
        lv_obj_set_style_bg_opa(over_track[i], LV_OPA_COVER, 0);
    }
}

/* ---- Page 3: summary ---------------------------------------------------- */

typedef struct {
    lv_obj_t *btn, *label;
    const char *text;      /* what it normally says */
    const char *note;      /* what it says for now, or NULL */
    bool asking;           /* a second tap does it */
    int64_t until_us;      /* of the note or the question */
} action_t;

enum { ROW_HEIGHT, ROW_SPEED, ROW_DISTANCE, ROW_TIME, ROW_COUNT };
static lv_obj_t *s_values[ROW_COUNT];
static action_t s_takeoff, s_reset;

static void action_say(action_t *action, const char *note, bool asking)
{
    action->note = note;
    action->asking = asking;
    action->until_us = esp_timer_get_time() + (asking ? ASK_MS : NOTE_MS) * 1000;
}

static void action_update(action_t *action)
{
    if (action->note && esp_timer_get_time() >= action->until_us) {
        action->note = NULL;
        action->asking = false;
    }
    show(action->label, action->note ? action->note : action->text, WATCH_COLOR_TEXT);
    lv_color_t color = action->asking ? COLOR_ASK : WATCH_COLOR_SURFACE;
    if (!lv_color_eq(lv_obj_get_style_bg_color(action->btn, LV_PART_MAIN), color)) {
        lv_obj_set_style_bg_color(action->btn, color, 0);
    }
}

static void update_summary(void)
{
    char text[32];
    lv_color_t color = s_flight.phase == WATCH_FLIGHT_GROUND ? WATCH_COLOR_DIM : WATCH_COLOR_TEXT;
    snprintf(text, sizeof(text), "%d m", (int)lroundf(s_flight.max_height_m));
    show(s_values[ROW_HEIGHT], text, color);
    snprintf(text, sizeof(text), "%d km/h", (int)lroundf(s_flight.max_speed_kmh));
    show(s_values[ROW_SPEED], text, color);
    format_distance(text, sizeof(text), s_flight.distance_m);
    show(s_values[ROW_DISTANCE], text, color);
    format_time(text, sizeof(text), s_flight.time_s);
    show(s_values[ROW_TIME], text, color);
    action_update(&s_takeoff);
    action_update(&s_reset);
}

static void update(bool force);

/* In the air this would move the height reference, so there it asks first. */
static void takeoff_cb(lv_event_t *e)
{
    if (!s_timer) {
        return;
    }
    if (s_flight.phase == WATCH_FLIGHT_FLYING && !s_takeoff.asking) {
        action_say(&s_takeoff, "Tap again to move it", true);
    } else {
        action_say(&s_takeoff, watch_flight_set_takeoff() ? "Takeoff set" : "No GPS position", false);
    }
    update(false);
}

static void reset_cb(lv_event_t *e)
{
    if (!s_timer) {
        return;
    }
    if (!s_reset.asking) {
        action_say(&s_reset, "Tap again to reset", true);
    } else {
        watch_flight_reset();
        action_say(&s_reset, "Flight reset", false);
    }
    update(false);
}

static void create_action(action_t *action, lv_obj_t *page, const char *text, int y, lv_event_cb_t cb)
{
    *action = (action_t){.text = text};
    action->btn = lv_button_create(page);
    lv_obj_set_pos(action->btn, 35, y);
    lv_obj_set_size(action->btn, 340, 76);
    lv_obj_set_style_radius(action->btn, 38, 0);
    lv_obj_set_style_bg_color(action->btn, WATCH_COLOR_SURFACE, 0);
    lv_obj_set_style_shadow_width(action->btn, 0, 0);
    lv_obj_add_event_cb(action->btn, cb, LV_EVENT_CLICKED, NULL);
    action->label = lv_label_create(action->btn);
    lv_label_set_text(action->label, text);
    lv_obj_set_style_text_font(action->label, watch_font(28), 0);
    lv_obj_center(action->label);
}

static void create_summary(lv_obj_t *page)
{
    static const char *const NAMES[ROW_COUNT] = {"Max height", "Max speed", "Distance", "Flight time"};
    for (int i = 0; i < ROW_COUNT; i++) {
        lv_obj_t *row = shape(page, WATCH_SAFE_PAD_X, 36 + 54 * i, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X, 50);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        label(row, NAMES[i], 28, WATCH_COLOR_DIM, 0, 0);
        s_values[i] = label(row, "", 40, WATCH_COLOR_TEXT, 0, 0);
    }
    create_action(&s_takeoff, page, "Set takeoff here", 264, takeoff_cb);
    create_action(&s_reset, page, "Reset flight", 352, reset_cb);
}

/* ---- App ---------------------------------------------------------------- */

static void update(bool force)
{
    s_fresh = watch_gps_get(&s_fix);
    watch_flight_get(&s_flight);
    if (s_flight.phase == WATCH_FLIGHT_FLYING && s_fix.age_ms < KEEP_LIT_MS) {
        lv_display_trigger_activity(NULL);
    }
    switch (s_page) {
    case PAGE_INSTRUMENTS:
        update_instruments();
        break;
    case PAGE_MAP:
        update_map(force);
        break;
    case PAGE_SUMMARY:
        update_summary();
        break;
    }
}

static void timer_cb(lv_timer_t *timer)
{
    update(false);
}

static void show_page(int page)
{
    s_page = page;
    s_takeoff.asking = s_reset.asking = false; /* a question left unanswered is a no */
    s_takeoff.note = s_reset.note = NULL;
    for (int i = 0; i < PAGE_COUNT; i++) {
        lv_obj_set_flag(s_pages[i], LV_OBJ_FLAG_HIDDEN, i != page);
        lv_obj_set_style_bg_color(s_dots[i], i == page ? WATCH_COLOR_ACCENT : lv_color_hex(0x5F6368), 0);
    }
    update(true);
}

static void dot_cb(lv_event_t *e)
{
    if (s_timer) {
        show_page((int)(intptr_t)lv_event_get_user_data(e));
    }
}

static void create(lv_obj_t *screen)
{
    watch_gps_request(true);
    for (int i = 0; i < PAGE_COUNT; i++) {
        s_pages[i] = shape(screen, 0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    }
    create_instruments(s_pages[PAGE_INSTRUMENTS]);
    create_map(s_pages[PAGE_MAP]);
    create_summary(s_pages[PAGE_SUMMARY]);
    for (int i = 0; i < PAGE_COUNT; i++) {
        lv_obj_t *hit = shape(screen, MAP_X + (i - 1) * DOT_W - DOT_W / 2, BOARD_LCD_V_RES - DOT_H, DOT_W, DOT_H);
        lv_obj_add_flag(hit, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(hit, dot_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        s_dots[i] = shape(hit, (DOT_W - DOT_SIZE) / 2, (DOT_H - DOT_SIZE) / 2, DOT_SIZE, DOT_SIZE);
        lv_obj_set_style_radius(s_dots[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(s_dots[i], LV_OPA_COVER, 0);
    }
    s_timer = lv_timer_create(timer_cb, UPDATE_MS, NULL);
    show_page(PAGE_INSTRUMENTS);
}

static void destroy(void)
{
    watch_gps_request(false);
    lv_timer_delete(s_timer);
    s_timer = NULL;
    /* The old screen is still drawn while it fades out; without this it leaves the map empty. */
    heap_caps_free(s_map);
    s_map = NULL;
}

static void pause(void)
{
    lv_timer_pause(s_timer);
}

static void resume(void)
{
    update(true);
    lv_timer_resume(s_timer);
}

/* Up and down go through the pages. Sideways would leave for the next app: not by accident during a flight. The
   pulls from the top and bottom edge do not come here, and the buttons still leave. */
static bool on_gesture(lv_dir_t dir)
{
    if (dir == LV_DIR_TOP || dir == LV_DIR_BOTTOM) {
        int page = s_page + (dir == LV_DIR_TOP ? 1 : -1);
        if (page >= 0 && page < PAGE_COUNT) {
            show_page(page);
        }
        return true;
    }
    watch_flight_get(&s_flight);
    return s_flight.phase == WATCH_FLIGHT_FLYING;
}

const watch_app_t flight_app = {
    .id = "flight",
    .name = "Flight",
    .icon = LV_SYMBOL_GPS,
    .create = create,
    .destroy = destroy,
    .pause = pause,
    .resume = resume,
    .on_gesture = on_gesture,
};
