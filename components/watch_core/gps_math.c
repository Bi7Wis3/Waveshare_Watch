#include "gps_math.h"
#include <math.h>
#include <string.h>

#define EARTH_M 6371008.8
#define RAD (M_PI / 180)
#define RADF ((float)RAD)

/* ---- Distance and direction --------------------------------------------- */

double gps_distance_m(double lat1, double lon1, double lat2, double lon2)
{
    double a = sin((lat2 - lat1) * RAD / 2), b = sin((lon2 - lon1) * RAD / 2);
    double h = a * a + cos(lat1 * RAD) * cos(lat2 * RAD) * b * b;
    return 2 * EARTH_M * asin(sqrt(h < 1 ? h : 1));
}

static float wrap360(float deg)
{
    deg = fmodf(deg, 360);
    if (deg < 0) {
        deg += 360;
    }
    return deg < 360 ? deg : 0; /* a tiny negative angle rounds up to 360 */
}

float gps_bearing_deg(double lat1, double lon1, double lat2, double lon2)
{
    double dlon = (lon2 - lon1) * RAD;
    double y = sin(dlon) * cos(lat2 * RAD);
    double x = cos(lat1 * RAD) * sin(lat2 * RAD) - sin(lat1 * RAD) * cos(lat2 * RAD) * cos(dlon);
    return wrap360((float)(atan2(y, x) / RAD));
}

void gps_offset_m(double lat0, double lon0, double lat, double lon, float *east, float *north)
{
    double dlon = lon - lon0;
    if (dlon > 180) {
        dlon -= 360;
    } else if (dlon < -180) {
        dlon += 360;
    }
    *east = (float)(dlon * RAD * EARTH_M * cosf((float)((lat0 + lat) / 2 * RAD)));
    *north = (float)((lat - lat0) * RAD * EARTH_M);
}

void gps_move(double lat0, double lon0, double east, double north, double *lat, double *lon)
{
    *lat = lat0 + north / EARTH_M / RAD;
    *lon = lon0 + east / (EARTH_M * cos((lat0 + *lat) / 2 * RAD)) / RAD;
}

int gps_ring_m(float distance_m, int current)
{
    static const int RINGS[] = {200, 500, 1000, 2000, 5000, 10000};
    const int last = sizeof(RINGS) / sizeof(RINGS[0]) - 1;
    for (int i = 0; i < last; i++) {
        float room = RINGS[i] < current ? 0.85f : 1.0f;
        if (distance_m <= RINGS[i] * room) {
            return RINGS[i];
        }
    }
    return RINGS[last];
}

/* ---- Track -------------------------------------------------------------- */

int gps_track_count(const gps_track_t *track)
{
    return track->total < (uint32_t)track->capacity ? (int)track->total : track->capacity;
}

void gps_track_add(gps_track_t *track, const gps_track_entry_t *entry)
{
    if (track->entries && track->capacity > 0) {
        track->entries[track->total % track->capacity] = *entry;
        track->total++;
    }
}

const gps_track_entry_t *gps_track_at(const gps_track_t *track, int index)
{
    uint32_t first = track->total - gps_track_count(track);
    return &track->entries[(first + index) % track->capacity];
}

int gps_track_pick(const gps_track_t *track, int *indexes, int max)
{
    int count = gps_track_count(track);
    if (count == 0 || max < 2) {
        return 0;
    }
    uint32_t first = track->total - count;
    uint32_t step = (count + max - 2) / (max - 1); /* rounded up: leaves one place for the newest point */
    int n = 0;
    for (int i = (step - first % step) % step; i < count; i += step) {
        indexes[n++] = i;
    }
    if (n == 0 || indexes[n - 1] != count - 1) {
        indexes[n++] = count - 1;
    }
    return n;
}

/* ---- Flight ------------------------------------------------------------- */

#define MAX_ACCURACY_M 50.0f  /* a fix worse than this says too little */
#define MAX_JUMP_MS 70.0f     /* m/s: a position that would need this speed is a glitch */
#define ALT_FILTER_S 4.0f
#define CLIMB_FILTER_S 3.0f
#define COURSE_MIN_KMH 3.0f   /* standing still, the course is random */
#define MAX_GAP_MS 4000       /* a run with a longer gap between fixes proves nothing */
#define STEP_MIN_M 8.0f       /* the distance grows in steps of at least this, or the accuracy if that is worse */
#define STEP_MAX_M 30.0f
#define STILL_RANGE_M 10.0f   /* "a steady height" */
#define TRACK_EVERY_MS 3000
#define TRACK_EVERY_M 25.0f
/* Hovering against the wind looks like a landing. Moving on within this time from this high is the same flight. */
#define RESUME_MIN_M 30.0f
#define RESUME_MS (10 * 60 * 1000)

void flight_init(flight_t *f, gps_track_entry_t *entries, int capacity)
{
    memset(f, 0, sizeof(*f));
    f->track.entries = entries;
    f->track.capacity = entries ? capacity : 0;
}

void flight_reset(flight_t *f)
{
    f->phase = FLIGHT_GROUND;
    f->running = f->moved = f->still = false;
    f->takeoff_lat = f->takeoff_lon = 0;
    f->takeoff_alt_m = f->max_alt_m = f->max_speed_kmh = f->distance_m = 0;
    f->start_ms = f->end_ms = 0;
    f->track.total = 0;
}

/* The median altitude over the last seconds on the ground, or the filtered one if there are no such fixes. */
static float reference_alt(const flight_t *f, int64_t now_ms)
{
    float sorted[FLIGHT_ALTS];
    int n = 0;
    for (int i = 0; i < f->alt_count; i++) {
        if (now_ms - f->alts[i].t_ms > FLIGHT_REFERENCE_MS) {
            continue;
        }
        int at = n++;
        while (at > 0 && sorted[at - 1] > f->alts[i].alt_m) {
            sorted[at] = sorted[at - 1];
            at--;
        }
        sorted[at] = f->alts[i].alt_m;
    }
    if (n == 0) {
        return f->alt_m;
    }
    return n % 2 ? sorted[n / 2] : (sorted[n / 2 - 1] + sorted[n / 2]) / 2;
}

static void track_point(flight_t *f, const flight_sample_t *s, float alt_m)
{
    const gps_track_entry_t entry = {s->lat, s->lon, alt_m, (uint32_t)(s->t_ms - f->start_ms)};
    gps_track_add(&f->track, &entry);
    f->track_lat = s->lat;
    f->track_lon = s->lon;
    f->track_ms = s->t_ms;
}

static void start_flight(flight_t *f, const flight_sample_t *from, float alt_m)
{
    flight_reset(f);
    f->phase = FLIGHT_FLYING;
    f->takeoff_lat = f->step_lat = from->lat;
    f->takeoff_lon = f->step_lon = from->lon;
    f->takeoff_alt_m = f->max_alt_m = alt_m;
    f->start_ms = f->step_ms = from->t_ms;
    track_point(f, from, alt_m);
}

static void filter(flight_t *f, const flight_sample_t *s)
{
    if (!f->have_last) {
        f->alt_m = s->alt_m;
        f->climb_ms = 0;
        f->course_deg = wrap360(s->course_deg);
        return;
    }
    float dt = (s->t_ms - f->last.t_ms) / 1000.0f;
    float before = f->alt_m;
    f->alt_m += (1 - expf(-dt / ALT_FILTER_S)) * (s->alt_m - f->alt_m);
    f->climb_ms += (1 - expf(-dt / CLIMB_FILTER_S)) * ((f->alt_m - before) / dt - f->climb_ms);
    if (s->speed_kmh >= COURSE_MIN_KMH) {
        f->course_deg = wrap360(s->course_deg);
    }
}

/* On the ground or landed: is this a takeoff? */
static flight_event_t look_for_takeoff(flight_t *f, const flight_sample_t *s, bool gap)
{
    if (s->speed_kmh <= FLIGHT_RUN_KMH) {
        f->running = false;
        f->alts[f->alt_next].alt_m = s->alt_m;
        f->alts[f->alt_next].t_ms = s->t_ms;
        f->alt_next = (f->alt_next + 1) % FLIGHT_ALTS;
        if (f->alt_count < FLIGHT_ALTS) {
            f->alt_count++;
        }
        return FLIGHT_NOTHING;
    }
    if (!f->running || gap) {
        f->running = true;
        f->run_start = *s;
        f->run_alt_m = reference_alt(f, s->t_ms);
    }
    if (s->t_ms - f->run_start.t_ms < FLIGHT_RUN_MS) {
        return FLIGHT_NOTHING;
    }
    f->running = false;
    if (f->phase == FLIGHT_LANDED && s->t_ms - f->end_ms < RESUME_MS && flight_height_m(f) > RESUME_MIN_M) {
        f->phase = FLIGHT_FLYING;
        f->still = false;
        return FLIGHT_RESUMED;
    }
    flight_sample_t from = f->run_start; /* start_flight() clears the run */
    start_flight(f, &from, f->run_alt_m);
    f->moved = true;
    return FLIGHT_TOOK_OFF;
}

static flight_event_t look_for_landing(flight_t *f, const flight_sample_t *s)
{
    if (!f->moved || s->speed_kmh >= FLIGHT_STILL_KMH) {
        f->still = false;
        return FLIGHT_NOTHING;
    }
    if (f->still) {
        f->still_min_m = fminf(f->still_min_m, f->alt_m);
        f->still_max_m = fmaxf(f->still_max_m, f->alt_m);
    }
    if (!f->still || f->still_max_m - f->still_min_m > STILL_RANGE_M) {
        f->still = true;
        f->still_since_ms = s->t_ms;
        f->still_min_m = f->still_max_m = f->alt_m;
    }
    if (s->t_ms - f->still_since_ms < FLIGHT_STILL_MS) {
        return FLIGHT_NOTHING;
    }
    f->phase = FLIGHT_LANDED;
    f->end_ms = f->still_since_ms;
    f->still = f->running = false;
    return FLIGHT_TOUCHED_DOWN;
}

/* Totals and track. False if the position is a glitch. */
static bool add_step(flight_t *f, const flight_sample_t *s)
{
    float step = (float)gps_distance_m(f->step_lat, f->step_lon, s->lat, s->lon);
    float dt = (s->t_ms - f->step_ms) / 1000.0f;
    if (step > STEP_MAX_M && step > MAX_JUMP_MS * dt) {
        return false;
    }
    if (step >= fminf(fmaxf(s->accuracy_m, STEP_MIN_M), STEP_MAX_M)) {
        f->distance_m += step;
        f->step_lat = s->lat;
        f->step_lon = s->lon;
        f->step_ms = s->t_ms;
    }
    if (s->t_ms - f->track_ms >= TRACK_EVERY_MS ||
        gps_distance_m(f->track_lat, f->track_lon, s->lat, s->lon) >= TRACK_EVERY_M) {
        track_point(f, s, f->alt_m);
    }
    return true;
}

flight_event_t flight_feed(flight_t *f, const flight_sample_t *s)
{
    if (s->accuracy_m > MAX_ACCURACY_M || (f->have_last && s->t_ms <= f->last.t_ms)) {
        return FLIGHT_NOTHING;
    }
    bool gap = !f->have_last || s->t_ms - f->last.t_ms > MAX_GAP_MS;
    float steady_kmh = gap ? 0 : fminf(f->last.speed_kmh, s->speed_kmh); /* a single wild reading does not count */
    filter(f, s);

    flight_event_t event = FLIGHT_NOTHING;
    if (f->phase != FLIGHT_FLYING) {
        event = look_for_takeoff(f, s, gap);
    }
    if (f->phase == FLIGHT_FLYING) {
        if (!add_step(f, s)) {
            /* Keep the last good position, so distance and direction to the takeoff do not jump. */
            double lat = f->last.lat, lon = f->last.lon;
            f->last = *s;
            f->last.lat = lat;
            f->last.lon = lon;
            return event;
        }
        f->max_alt_m = fmaxf(f->max_alt_m, f->alt_m);
        f->max_speed_kmh = fmaxf(f->max_speed_kmh, steady_kmh);
        f->moved = f->moved || steady_kmh > FLIGHT_RUN_KMH;
        if (event == FLIGHT_NOTHING) {
            event = look_for_landing(f, s);
        }
    }
    f->last = *s;
    f->have_last = true;
    return event;
}

bool flight_set_takeoff(flight_t *f)
{
    if (!f->have_last) {
        return false;
    }
    bool slow = f->last.speed_kmh <= FLIGHT_RUN_KMH;
    if (f->phase == FLIGHT_FLYING) {
        f->takeoff_lat = f->last.lat;
        f->takeoff_lon = f->last.lon;
        f->takeoff_alt_m = f->alt_m;
        return true;
    }
    flight_sample_t from = f->last;
    start_flight(f, &from, slow ? reference_alt(f, from.t_ms) : f->alt_m);
    return true;
}

float flight_height_m(const flight_t *f)
{
    return f->phase == FLIGHT_GROUND ? 0 : f->alt_m - f->takeoff_alt_m;
}

float flight_max_height_m(const flight_t *f)
{
    return f->phase == FLIGHT_GROUND ? 0 : fmaxf(f->max_alt_m - f->takeoff_alt_m, 0);
}

int64_t flight_time_ms(const flight_t *f, int64_t now_ms)
{
    return f->phase == FLIGHT_GROUND ? 0 : (f->phase == FLIGHT_FLYING ? now_ms : f->end_ms) - f->start_ms;
}

/* ---- Simulated flight --------------------------------------------------- */

#define SIM_AIRSPEED 12.5f /* m/s: 45 km/h */
#define SIM_WIND 5.5f      /* m/s: 20 km/h */
#define SIM_WIND_TO (60 * RADF)
#define SIM_CLIMB 2.0f
#define SIM_SINK 1.5f
#define SIM_TOP_M 300.0f
#define SIM_TURN (2 * (float)M_PI / 120) /* a full circle in two minutes */
#define SIM_CIRCLES_S 240.0f

enum { SIM_STAND, SIM_RUN, SIM_CLIMBING, SIM_CIRCLING, SIM_RETURN, SIM_LANDED };

/* -1 to 1 */
static float sim_random(gps_sim_t *sim)
{
    sim->random = sim->random * 1664525u + 1013904223u;
    return (sim->random >> 16) / 32767.5f - 1;
}

void gps_sim_init(gps_sim_t *sim, double lat, double lon, float alt_m)
{
    *sim = (gps_sim_t){.lat0 = lat, .lon0 = lon, .alt0 = alt_m, .random = 1};
}

static void sim_next(gps_sim_t *sim, int stage)
{
    sim->stage = stage;
    sim->t = 0;
}

void gps_sim_step(gps_sim_t *sim, flight_sample_t *out)
{
    const float wind_x = SIM_WIND * sinf(SIM_WIND_TO), wind_y = SIM_WIND * cosf(SIM_WIND_TO);
    float vx = 0, vy = 0;
    bool airborne = false;
    sim->t += 1;
    switch (sim->stage) {
    case SIM_STAND:
        if (sim->t >= 20) {
            sim->heading = SIM_WIND_TO + (float)M_PI; /* against the wind */
            sim_next(sim, SIM_RUN);
        }
        break;
    case SIM_RUN: {
        float speed = (SIM_AIRSPEED - SIM_WIND) * fminf(sim->t / 4, 1);
        vx = speed * sinf(sim->heading);
        vy = speed * cosf(sim->heading);
        if (sim->t >= 6) {
            sim_next(sim, SIM_CLIMBING);
        }
        break;
    }
    case SIM_CLIMBING:
        airborne = true;
        sim->h += SIM_CLIMB;
        sim->heading += sim->t > 20 ? SIM_TURN : 0;
        if (sim->h >= SIM_TOP_M) {
            sim_next(sim, SIM_CIRCLING);
        }
        break;
    case SIM_CIRCLING:
        airborne = true;
        sim->heading += SIM_TURN;
        if (sim->t >= SIM_CIRCLES_S) {
            sim_next(sim, SIM_RETURN);
        }
        break;
    case SIM_RETURN: {
        /* Steer into the wind enough to track straight to the start, and glide when it is within reach. */
        airborne = true;
        float distance = sqrtf(sim->x * sim->x + sim->y * sim->y);
        float to = atan2f(-sim->x, -sim->y);
        float cross = wind_x * cosf(to) - wind_y * sinf(to);
        float along = wind_x * sinf(to) + wind_y * cosf(to);
        sim->heading = to - asinf(cross / SIM_AIRSPEED);
        float ground = SIM_AIRSPEED * cosf(sim->heading - to) + along;
        float left_s = distance / ground;
        if (sim->h > left_s * SIM_SINK) {
            sim->h -= fminf(SIM_SINK, sim->h);
        }
        if (distance < 2 * ground || sim->h <= 0) {
            sim->h = 0;
            sim_next(sim, SIM_LANDED);
        }
        break;
    }
    case SIM_LANDED:
        if (sim->t < 4) { /* runs out */
            float speed = (SIM_AIRSPEED - SIM_WIND) * (1 - sim->t / 4) / 2;
            vx = speed * sinf(sim->heading);
            vy = speed * cosf(sim->heading);
        }
        if (sim->t >= 60) {
            sim->x = sim->y = 0;
            sim_next(sim, SIM_STAND);
        }
        break;
    }
    if (airborne) {
        vx = SIM_AIRSPEED * sinf(sim->heading) + wind_x;
        vy = SIM_AIRSPEED * cosf(sim->heading) + wind_y;
    }
    sim->x += vx;
    sim->y += vy;

    /* What a phone would make of it: the altitude wanders by some metres, the rest jitters. */
    sim->alt_noise += -0.05f * sim->alt_noise + 0.8f * sim_random(sim);
    float speed = sqrtf(vx * vx + vy * vy) * 3.6f;
    *out = (flight_sample_t){
        .alt_m = sim->alt0 + sim->h + sim->alt_noise + 0.7f * sim_random(sim),
        .speed_kmh = fmaxf(speed + 0.8f * sim_random(sim), 0),
        .course_deg = speed > 1 ? wrap360(atan2f(vx, vy) / RADF + 2 * sim_random(sim)) : 0,
        .accuracy_m = 5 + 2 * sim_random(sim),
    };
    gps_move(sim->lat0, sim->lon0, sim->x + sim_random(sim), sim->y + sim_random(sim), &out->lat, &out->lon);
}
