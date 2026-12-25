/*
 * The arithmetic behind the GPS service: distances, takeoff and landing detection, height above takeoff,
 * climb rate, the track, and a simulated flight. No ESP-IDF or LVGL in here, so it also runs in
 * tools/test/gps_math_test.c on a PC. Nothing here locks: the caller does.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* ---- Distance and direction --------------------------------------------- */

/* Metres over the ground between two places (great circle). */
double gps_distance_m(double lat1, double lon1, double lat2, double lon2);
/* Direction from the first place to the second: 0 = north, 90 = east, below 360. */
float gps_bearing_deg(double lat1, double lon1, double lat2, double lon2);
/* Metres east and north of an origin. Good to a fraction of a percent within some tens of kilometres. */
void gps_offset_m(double lat0, double lon0, double lat, double lon, float *east, float *north);
/* The place that lies so many metres east and north of an origin; the reverse of gps_offset_m(). */
void gps_move(double lat0, double lon0, double east, double north, double *lat, double *lon);
/* The radius for a ring on the map that holds `distance_m`: 200, 500, 1000, 2000, 5000 or 10000 m. `current` is
   the radius shown now (0 = none); it only shrinks with some room to spare, so it does not flip back and forth. */
int gps_ring_m(float distance_m, int current);

/* ---- Track -------------------------------------------------------------- */

typedef struct {
    double lat, lon;
    float alt_m;
    uint32_t t_ms; /* since the start of the flight */
} gps_track_entry_t;

/* A ring buffer: when full, the oldest points go first. */
typedef struct {
    gps_track_entry_t *entries; /* room for `capacity`, from the caller; NULL = keep no track */
    int capacity;
    uint32_t total; /* points ever added since the last clear */
} gps_track_t;

int gps_track_count(const gps_track_t *track);
void gps_track_add(gps_track_t *track, const gps_track_entry_t *entry);
/* 0 = the oldest point still kept. */
const gps_track_entry_t *gps_track_at(const gps_track_t *track, int index);
/* Picks at most `max` indexes that cover the whole track evenly, always with the newest point. The choice stays
   the same while points are added (until it has to thin out more), so a drawn line does not wriggle. */
int gps_track_pick(const gps_track_t *track, int *indexes, int max);

/* ---- Flight ------------------------------------------------------------- */

#define FLIGHT_RUN_KMH 12.0f       /* faster than this ... */
#define FLIGHT_RUN_MS 5000         /* ... for this long is a takeoff */
#define FLIGHT_REFERENCE_MS 10000  /* the takeoff altitude is the median over this long before the run */
#define FLIGHT_STILL_KMH 5.0f      /* slower than this ... */
#define FLIGHT_STILL_MS 20000      /* ... for this long, with a steady height, is a landing */

typedef struct {
    double lat, lon;
    float alt_m, speed_kmh, course_deg, accuracy_m; /* accuracy 0 = unknown */
    int64_t t_ms; /* any clock that never goes back */
} flight_sample_t;

typedef enum { FLIGHT_GROUND, FLIGHT_FLYING, FLIGHT_LANDED } flight_phase_t;
typedef enum { FLIGHT_NOTHING, FLIGHT_TOOK_OFF, FLIGHT_RESUMED, FLIGHT_TOUCHED_DOWN } flight_event_t;

#define FLIGHT_ALTS 32

typedef struct {
    flight_phase_t phase;

    /* Filtered, always kept up to date. */
    bool have_last;
    flight_sample_t last;
    float alt_m, climb_ms, course_deg;

    /* On the ground: recent altitudes, and the run that may become a takeoff. */
    struct {
        float alt_m;
        int64_t t_ms;
    } alts[FLIGHT_ALTS];
    int alt_next, alt_count;
    bool running;
    flight_sample_t run_start;
    float run_alt_m;

    /* The flight. */
    double takeoff_lat, takeoff_lon;
    float takeoff_alt_m, max_alt_m, max_speed_kmh, distance_m;
    int64_t start_ms, end_ms;
    double step_lat, step_lon; /* where the distance was counted up to */
    int64_t step_ms;
    bool moved; /* went at flying speed: only then can it land */
    bool still;
    int64_t still_since_ms;
    float still_min_m, still_max_m;

    gps_track_t track;
    double track_lat, track_lon; /* the last point added */
    int64_t track_ms;
} flight_t;

/* `entries` is room for `capacity` track points, or NULL. */
void flight_init(flight_t *f, gps_track_entry_t *entries, int capacity);
/* Back to waiting for a takeoff. The altitude filter carries on. */
void flight_reset(flight_t *f);
flight_event_t flight_feed(flight_t *f, const flight_sample_t *sample);
/* Makes the present position the takeoff point. On the ground the flight starts now; in flight only the point and
   its altitude move. False if there was no position yet. */
bool flight_set_takeoff(flight_t *f);
float flight_height_m(const flight_t *f); /* above the takeoff point; 0 before the takeoff */
float flight_max_height_m(const flight_t *f);
int64_t flight_time_ms(const flight_t *f, int64_t now_ms);

/* ---- Simulated flight --------------------------------------------------- */

typedef struct {
    double lat0, lon0;
    float alt0;
    float t, x, y, h; /* seconds in this round; metres east, north and up from the start */
    float heading, speed, still_s; /* radians, m/s over the ground, seconds since the landing */
    float alt_noise;
    int stage;
    uint32_t random;
} gps_sim_t;

void gps_sim_init(gps_sim_t *sim, double lat, double lon, float alt_m);
/* One second further. Fills everything but t_ms. Starts over some time after the landing. */
void gps_sim_step(gps_sim_t *sim, flight_sample_t *out);
