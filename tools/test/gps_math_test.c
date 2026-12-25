/*
 * Tests of components/watch_core/gps_math.c, run on a PC from the top folder:
 *   cc -Wall -Wextra -fsanitize=address,undefined -Icomponents/watch_core/include -o /tmp/gps_test \
 *      tools/test/gps_math_test.c components/watch_core/gps_math.c -lm && /tmp/gps_test
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "gps_math.h"

static int s_failed;

static void check(bool ok, const char *name)
{
    printf("%s  %s\n", ok ? "PASS" : "FAIL", name);
    s_failed += !ok;
}

static bool near(double value, double want, double margin)
{
    if (fabs(value - want) <= margin) {
        return true;
    }
    printf("      got %f, want %f +- %f\n", value, want, margin);
    return false;
}

#define LAT 52.0
#define LON 5.0
#define POINTS 500

static flight_t s_flight;
static gps_track_entry_t s_entries[POINTS];
static int64_t s_now;      /* ms */
static double s_x, s_y;    /* metres east and north of LAT, LON */

static void begin(void)
{
    flight_init(&s_flight, s_entries, POINTS);
    s_now = 1000;
    s_x = s_y = 0;
}

/* One second later, having moved east at this speed. */
static flight_event_t feed(float kmh, float alt)
{
    s_now += 1000;
    s_x += kmh / 3.6;
    flight_sample_t s = {.alt_m = alt, .speed_kmh = kmh, .course_deg = 90, .accuracy_m = 5, .t_ms = s_now};
    gps_move(LAT, LON, s_x, s_y, &s.lat, &s.lon);
    return flight_feed(&s_flight, &s);
}

static flight_event_t feed_for(int seconds, float kmh, float alt)
{
    flight_event_t seen = FLIGHT_NOTHING;
    for (int i = 0; i < seconds; i++) {
        flight_event_t event = feed(kmh, alt);
        seen = event ? event : seen;
    }
    return seen;
}

/* ---- Distance and direction --------------------------------------------- */

static void test_places(void)
{
    /* One degree along a meridian or the equator is 111195 m on a sphere of this size. */
    check(near(gps_distance_m(0, 0, 1, 0), 111195, 1), "distance: a degree north");
    check(near(gps_distance_m(0, 0, 0, 1), 111195, 1), "distance: a degree east on the equator");
    check(near(gps_distance_m(60, 0, 60, 1), 55597, 10), "distance: a degree east at 60 north is half");
    /* Amsterdam (52.3731, 4.8922) to Paris (48.8567, 2.3508): 430 km. */
    check(near(gps_distance_m(52.3731, 4.8922, 48.8567, 2.3508), 430000, 1000), "distance: Amsterdam to Paris");
    check(gps_distance_m(LAT, LON, LAT, LON) == 0, "distance: the same place");
    check(near(gps_distance_m(LAT, LON, LAT + 1e-5, LON), 1.112, 0.001), "distance: about a metre");
    check(near(gps_distance_m(0, 179.99, 0, -179.99), 2224, 1), "distance: across the date line");

    check(near(gps_bearing_deg(0, 0, 1, 0), 0, 0.01), "bearing: north");
    check(near(gps_bearing_deg(0, 0, 0, 1), 90, 0.01), "bearing: east");
    check(near(gps_bearing_deg(1, 0, 0, 0), 180, 0.01), "bearing: south");
    check(near(gps_bearing_deg(0, 1, 0, 0), 270, 0.01), "bearing: west");
    check(near(gps_bearing_deg(52.3731, 4.8922, 48.8567, 2.3508), 205.6, 1), "bearing: Amsterdam to Paris");

    double lat, lon;
    float east, north;
    gps_move(LAT, LON, 3000, -4000, &lat, &lon);
    gps_offset_m(LAT, LON, lat, lon, &east, &north);
    check(near(east, 3000, 0.5) && near(north, -4000, 0.5), "offset: there and back");
    check(near(gps_distance_m(LAT, LON, lat, lon), 5000, 1), "offset: agrees with the distance");
    gps_offset_m(0, 179.99, 0, -179.99, &east, &north);
    check(near(east, 2224, 1), "offset: across the date line");
}

static void test_ring(void)
{
    check(gps_ring_m(0, 0) == 200 && gps_ring_m(201, 0) == 500 && gps_ring_m(1400, 0) == 2000,
          "ring: smallest that fits");
    check(gps_ring_m(50000, 0) == 10000, "ring: 10 km at most");
    check(gps_ring_m(490, 1000) == 1000 && gps_ring_m(420, 1000) == 500, "ring: shrinks with room to spare");
    check(gps_ring_m(505, 500) == 1000, "ring: grows at once");
}

/* ---- Track -------------------------------------------------------------- */

static void test_track(void)
{
    gps_track_entry_t room[10];
    gps_track_t track = {.entries = room, .capacity = 10};
    int pick[8];
    check(gps_track_count(&track) == 0 && gps_track_pick(&track, pick, 8) == 0, "track: empty");
    bool sizes = true, ends = true, order = true;
    for (uint32_t i = 0; i < 57; i++) {
        gps_track_add(&track, &(gps_track_entry_t){.t_ms = i});
        for (int max = 2; max <= 8; max++) {
            int n = gps_track_pick(&track, pick, max);
            sizes &= n >= 1 && n <= max;
            ends &= gps_track_at(&track, pick[n - 1])->t_ms == i;
            for (int k = 1; k < n; k++) {
                order &= pick[k] > pick[k - 1];
            }
        }
    }
    check(sizes, "track: never picks more than asked for");
    check(ends, "track: the newest point is always there");
    check(order, "track: picked in order");
    check(gps_track_count(&track) == 10 && gps_track_at(&track, 0)->t_ms == 47, "track: the oldest points go first");

    gps_track_t none = {0};
    gps_track_add(&none, &(gps_track_entry_t){0});
    check(gps_track_count(&none) == 0, "track: works without memory for it");
}

/* ---- Flight ------------------------------------------------------------- */

static void test_takeoff(void)
{
    begin();
    check(!flight_set_takeoff(&s_flight), "takeoff: cannot be set without a position");
    /* Noisy altitude around 100 m, with one wild value right before the run. */
    static const float NOISE[] = {-8, 3, 0, 9, -2, 1, -5, 4, 0, 40};
    for (int i = 0; i < 10; i++) {
        feed(1, 100 + NOISE[i]);
    }
    check(feed_for(4, 20, 100) == FLIGHT_NOTHING && s_flight.phase == FLIGHT_GROUND, "takeoff: not within 5 s");
    feed(8, 100);
    check(feed_for(5, 20, 100) == FLIGHT_NOTHING, "takeoff: a slower moment starts the count again");
    double run_x = s_x - 4 * 20 / 3.6; /* the first of the five */
    check(feed(20, 100) == FLIGHT_TOOK_OFF && s_flight.phase == FLIGHT_FLYING, "takeoff: after 5 s above 12 km/h");
    double lat, lon;
    gps_move(LAT, LON, run_x, 0, &lat, &lon);
    check(near(gps_distance_m(lat, lon, s_flight.takeoff_lat, s_flight.takeoff_lon), 0, 0.5),
          "takeoff: the point is where the run began");
    check(near(s_flight.takeoff_alt_m, 100, 2), "takeoff: the altitude is not fooled by noise");
    check(near(flight_time_ms(&s_flight, s_now), 5000, 0), "takeoff: the timer counts from the run");

    begin();
    feed_for(20, 1, 100);
    feed(20, 100);
    s_now += 60000; /* the phone was gone for a minute */
    check(feed(20, 100) == FLIGHT_NOTHING, "takeoff: a gap in the fixes proves nothing");

    begin();
    feed_for(20, 11.9f, 100);
    check(s_flight.phase == FLIGHT_GROUND, "takeoff: not at walking or running speed");
}

static void test_height(void)
{
    begin();
    feed_for(20, 0, 50);
    feed_for(6, 25, 50);
    check(near(flight_height_m(&s_flight), 0, 0.1), "height: zero at the takeoff");
    float alt = 50, highest_climb = 0;
    for (int i = 0; i < 100; i++) {
        feed(40, alt += 2);
        highest_climb = fmaxf(highest_climb, s_flight.climb_ms);
    }
    check(near(flight_height_m(&s_flight), 200 - 8, 2), "height: follows a climb, some seconds behind");
    check(near(s_flight.climb_ms, 2, 0.05) && highest_climb < 2.1f, "climb: 2 m/s, without overshoot");
    feed_for(30, 40, alt);
    check(near(flight_height_m(&s_flight), 200, 0.5), "height: settles above the takeoff, not the sea");
    check(near(s_flight.climb_ms, 0, 0.05), "climb: zero in level flight");
    feed(40, alt + 15);
    check(fabsf(s_flight.climb_ms) < 1.5f, "climb: a 15 m altitude error does not make it jump");
    feed_for(30, 40, alt);
    for (int i = 0; i < 50; i++) {
        feed(40, alt -= 1);
    }
    check(near(s_flight.climb_ms, -1, 0.05), "climb: negative going down");
    check(near(flight_max_height_m(&s_flight), 200, 5), "height: the maximum stays");
    check(near(s_flight.distance_m, (5 + 100 + 30 + 1 + 30 + 50) * 40 / 3.6 - 5 * 15 / 3.6, 40), "distance: adds up");
}

static void test_noise(void)
{
    begin();
    feed_for(20, 0, 50);
    feed_for(10, 40, 50);
    float before = s_flight.distance_m;
    double x = s_x;
    for (int i = 0; i < 200; i++) {
        s_x = x + (rand() % 7 - 3); /* standing still, the position jitters by 3 m */
        feed(6, 50);
    }
    check(near(s_flight.distance_m - before, 0, 25), "distance: noise hardly counts");

    begin();
    feed_for(20, 0, 50);
    feed_for(20, 40, 50);
    before = s_flight.distance_m;
    int points = gps_track_count(&s_flight.track);
    s_y = 5000; /* a glitch of 5 km for one fix */
    feed(300, 50);
    s_y = 0;
    check(near(s_flight.distance_m, before, 0.1) && gps_track_count(&s_flight.track) == points,
          "glitch: a wild position is left out");
    check(near(gps_distance_m(s_flight.last.lat, s_flight.last.lon, LAT, LON), s_x - 300 / 3.6, 15),
          "glitch: the position stays");
    feed_for(5, 40, 50);
    check(near(s_flight.max_speed_kmh, 40, 0.1), "glitch: one wild speed is not the maximum");
    check(s_flight.distance_m > before + 50, "glitch: counting goes on afterwards");

    flight_sample_t bad = s_flight.last;
    bad.t_ms += 1000;
    bad.accuracy_m = 400;
    bad.alt_m = 900;
    flight_feed(&s_flight, &bad);
    check(near(flight_height_m(&s_flight), 0, 0.5), "glitch: a very inaccurate fix is ignored");
    flight_sample_t again = s_flight.last;
    again.alt_m = 900;
    flight_feed(&s_flight, &again);
    check(isfinite(s_flight.climb_ms) && near(s_flight.alt_m, 50, 0.5), "glitch: the same moment twice is ignored");
}

static void test_landing(void)
{
    begin();
    feed_for(20, 0, 50);
    feed_for(60, 40, 50);
    int64_t stopped = s_now + 1000;
    check(feed_for(20, 1, 50) == FLIGHT_NOTHING, "landing: not within 20 s");
    check(feed(1, 50) == FLIGHT_TOUCHED_DOWN && s_flight.phase == FLIGHT_LANDED, "landing: after 20 s of standing");
    int64_t time = flight_time_ms(&s_flight, s_now);
    check(near(time, stopped - s_flight.start_ms, 0), "landing: the timer stops where the standing began");
    feed_for(30, 1, 50);
    check(flight_time_ms(&s_flight, s_now) == time, "landing: the timer stays");
    check(feed_for(6, 25, 50) == FLIGHT_TOOK_OFF && near(s_flight.distance_m, 35, 15),
          "landing: the next takeoff is a new flight");

    begin();
    feed_for(20, 0, 50);
    float alt = 50;
    for (int i = 0; i < 100; i++) {
        feed(40, alt += 2);
    }
    flight_event_t event = FLIGHT_NOTHING;
    for (int i = 0; i < 60; i++) {
        event |= feed(2, alt -= 1);
    }
    check(event == FLIGHT_NOTHING, "landing: not while sinking against the wind");
    check(feed_for(40, 2, alt) == FLIGHT_TOUCHED_DOWN, "landing: hovering level looks like one");
    int64_t start = s_flight.start_ms;
    check(feed_for(6, 30, alt) == FLIGHT_RESUMED && s_flight.start_ms == start, "landing: ... and the flight resumes");
}

static void test_by_hand(void)
{
    begin();
    feed_for(20, 0, 50);
    check(flight_set_takeoff(&s_flight) && s_flight.phase == FLIGHT_FLYING, "by hand: the flight starts");
    check(feed_for(120, 1, 50) == FLIGHT_NOTHING, "by hand: waiting for wind is not a landing");
    feed_for(60, 40, 90);
    check(near(flight_height_m(&s_flight), 40, 0.5), "by hand: height above the point");
    int64_t start = s_flight.start_ms;
    check(flight_set_takeoff(&s_flight) && near(flight_height_m(&s_flight), 0, 0.1) && s_flight.start_ms == start,
          "by hand: in flight only the point moves");
    flight_reset(&s_flight);
    check(s_flight.phase == FLIGHT_GROUND && flight_height_m(&s_flight) == 0 && flight_time_ms(&s_flight, s_now) == 0 &&
          gps_track_count(&s_flight.track) == 0, "by hand: reset clears everything");
}

/* The whole simulated flight, as the watch would see it. */
static void test_simulator(void)
{
    static gps_track_entry_t entries[8000];
    static flight_t f;
    gps_sim_t sim;
    flight_init(&f, entries, 8000);
    gps_sim_init(&sim, LAT, LON, 45);
    int took_off = 0, landed = 0, other = 0, takeoff_s = 0;
    float slowest = 1000, fastest = 0, climb = 0, jump = 0, before = 0;
    for (int t = 1; t <= 3600 && landed < 2; t++) {
        flight_sample_t s;
        gps_sim_step(&sim, &s);
        s.t_ms = t * 1000;
        before = f.climb_ms;
        flight_event_t event = flight_feed(&f, &s);
        jump = fmaxf(jump, fabsf(f.climb_ms - before));
        if (event == FLIGHT_TOOK_OFF) {
            took_off++;
            takeoff_s = t;
            check(near(f.takeoff_alt_m, 45, 6), "simulator: takeoff altitude");
        } else if (event == FLIGHT_TOUCHED_DOWN) {
            landed++;
            double home = gps_distance_m(LAT, LON, f.last.lat, f.last.lon);
            printf("      landed after %d s, %.0f m from the start, max %.0f m and %.0f km/h, %.1f km, %d points, "
                   "height %.1f\n",
                   (int)(flight_time_ms(&f, 0) / 1000), home, flight_max_height_m(&f), f.max_speed_kmh,
                   f.distance_m / 1000, gps_track_count(&f.track), flight_height_m(&f));
            check(home < 60, "simulator: lands near the start");
            check(near(flight_max_height_m(&f), 300, 10), "simulator: climbs to 300 m");
            check(near(flight_height_m(&f), 0, 10), "simulator: back at the height of the takeoff");
        } else if (event) {
            other++;
        }
        if (f.phase == FLIGHT_FLYING && t > takeoff_s + 40 && t < takeoff_s + 130) {
            climb += f.climb_ms / 89;
        }
        if (sim.stage == 3) { /* circling */
            slowest = fminf(slowest, s.speed_kmh);
            fastest = fmaxf(fastest, s.speed_kmh);
        }
    }
    printf("      circling at %.0f-%.0f km/h, climb rate %.2f m/s, largest change in a second %.2f m/s\n", slowest,
           fastest, climb / 2, jump);
    check(took_off == 2 && landed == 2 && other == 0, "simulator: two rounds, two flights");
    check(slowest > 22 && fastest < 68 && fastest - slowest > 30, "simulator: the wind shows in the ground speed");
    check(near(climb / 2, 2, 0.2), "simulator: climbs at 2 m/s");
    check(jump < 0.8f, "simulator: the climb rate does not jump");
}

int main(void)
{
    test_places();
    test_ring();
    test_track();
    test_takeoff();
    test_height();
    test_noise();
    test_landing();
    test_by_hand();
    test_simulator();
    printf("%s: %d failed\n", s_failed ? "FAIL" : "PASS", s_failed);
    return s_failed ? 1 : 0;
}
