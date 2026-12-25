/*
 * Positions from the phone, and the flight worked out from them. The Bluetooth link (or the simulator) feeds
 * fixes in from its own task, apps read them in the LVGL task; one mutex guards it all. The arithmetic is in
 * gps_math.c. Files are written in a task of their own, because an SD card can take a second.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gps_math.h"
#include "watch_core.h"

static const char *TAG = "gps";

#define FRESH_MS 5000
#define TRACK_POINTS 8000 /* 24 bytes each, in external RAM: over 4 hours at 45 km/h */
#define MIN_SAVED_POINTS 10
#define LOST_MS (10 * 60 * 1000) /* a flight without fixes for this long no longer keeps the phone's GPS on */
#define FLIGHTS_DIR BOARD_SD_MOUNT "/flights"

/* Where the simulated flights start: somewhere in the Netherlands. */
#define SIM_LAT 52.0600
#define SIM_LON 5.9400
#define SIM_ALT_M 85

static SemaphoreHandle_t s_lock; /* guards everything below */
static watch_gps_fix_t s_fix;    /* the last one; age_ms is not kept up to date */
static int64_t s_fix_ms;         /* when it came in */
static flight_t s_flight;
static int64_t s_start_unix_ms;  /* the takeoff, by the clock of the fixes */
static int s_requests;
static bool s_simulating;
static gps_sim_t s_sim;
static esp_timer_handle_t s_sim_timer;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

/* ---- Saving the track --------------------------------------------------- */

typedef struct {
    int64_t start_unix_ms;
    bool simulated;
    int count;
    gps_track_entry_t points[];
} save_job_t;

/* Copies the track, so the flight can go on or be reset meanwhile. Call with the lock held. NULL = nothing to save. */
static save_job_t *copy_track(void)
{
    int count = gps_track_count(&s_flight.track);
    if (count < MIN_SAVED_POINTS || !s_flight.moved) {
        return NULL; /* never left */
    }
    save_job_t *job = heap_caps_malloc(sizeof(*job) + count * sizeof(job->points[0]), MALLOC_CAP_SPIRAM);
    if (!job) {
        ESP_LOGE(TAG, "no memory to save the track");
        return NULL;
    }
    job->start_unix_ms = s_start_unix_ms;
    job->simulated = s_simulating;
    job->count = count;
    for (int i = 0; i < count; i++) {
        job->points[i] = *gps_track_at(&s_flight.track, i);
    }
    return job;
}

static bool write_gpx(const save_job_t *job, const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        return false;
    }
    fprintf(f, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
               "<gpx version=\"1.1\" creator=\"esp-watch\" xmlns=\"http://www.topografix.com/GPX/1/1\">\n"
               "<trk><name>%s</name><trkseg>\n", job->simulated ? "Simulated flight" : "Flight");
    for (int i = 0; i < job->count && !ferror(f); i++) {
        const gps_track_entry_t *p = &job->points[i];
        time_t at = (job->start_unix_ms + p->t_ms) / 1000;
        struct tm utc;
        gmtime_r(&at, &utc);
        char when[24];
        strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", &utc);
        fprintf(f, "<trkpt lat=\"%.6f\" lon=\"%.6f\"><ele>%.1f</ele><time>%s</time></trkpt>\n", p->lat, p->lon,
                p->alt_m, when);
    }
    fprintf(f, "</trkseg></trk>\n</gpx>\n");
    bool ok = !ferror(f);
    return fclose(f) == 0 && ok;
}

static void save_task(void *arg)
{
    save_job_t *job = arg;
    if (board_sd_mount() != ESP_OK) {
        ESP_LOGW(TAG, "no SD card: the track is not saved");
    } else {
        mkdir(FLIGHTS_DIR, 0777); /* fails when it is there already */
        /* Named after the takeoff: a flight that went on after all replaces its own shorter file. */
        char path[64], name[24];
        time_t start = job->start_unix_ms / 1000;
        struct tm local;
        localtime_r(&start, &local);
        strftime(name, sizeof(name), "%Y%m%d_%H%M%S", &local);
        snprintf(path, sizeof(path), FLIGHTS_DIR "/%s%s.gpx", job->simulated ? "SIM_" : "", name);
        if (write_gpx(job, path)) {
            ESP_LOGI(TAG, "saved %s (%d points)", path, job->count);
        } else {
            ESP_LOGE(TAG, "could not write %s", path);
        }
    }
    heap_caps_free(job);
    vTaskDelete(NULL);
}

static void save(save_job_t *job)
{
    if (job && xTaskCreate(save_task, "gpx", 6144, job, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the task that saves the track");
        heap_caps_free(job);
    }
}

/* ---- Fixes in and out --------------------------------------------------- */

/* Call with the lock held. Returns a track to save, or NULL. */
static save_job_t *take_fix(const watch_gps_fix_t *fix)
{
    s_fix = *fix;
    s_fix.satellites = fix->satellites > 0 ? fix->satellites : 0;
    s_fix_ms = now_ms();

    /* Fixes are timed by the watch, not by the phone's clock, which can be set while flying. */
    const flight_sample_t sample = {
        .lat = fix->lat, .lon = fix->lon, .alt_m = fix->alt_m, .speed_kmh = fix->speed_kmh,
        .course_deg = fix->course_deg, .accuracy_m = fix->accuracy_m, .t_ms = s_fix_ms,
    };
    flight_event_t event = flight_feed(&s_flight, &sample);
    if (event == FLIGHT_TOOK_OFF) {
        int64_t unix_ms = fix->time_ms > 0 ? fix->time_ms : (int64_t)time(NULL) * 1000;
        s_start_unix_ms = unix_ms - (s_fix_ms - s_flight.start_ms);
        ESP_LOGI(TAG, "takeoff");
    } else if (event == FLIGHT_RESUMED) {
        ESP_LOGI(TAG, "still flying");
    } else if (event == FLIGHT_TOUCHED_DOWN) {
        ESP_LOGI(TAG, "landed");
        return copy_track();
    }
    return NULL;
}

static bool usable(const watch_gps_fix_t *fix)
{
    return fix->valid && isfinite(fix->lat) && isfinite(fix->lon) && fabs(fix->lat) <= 90 && fabs(fix->lon) <= 180 &&
           isfinite(fix->alt_m) && isfinite(fix->speed_kmh) && fix->speed_kmh >= 0 && isfinite(fix->course_deg) &&
           isfinite(fix->accuracy_m);
}

void watch_gps_feed(const watch_gps_fix_t *fix)
{
    if (!s_lock || !usable(fix)) {
        return;
    }
    lock();
    save_job_t *job = s_simulating ? NULL : take_fix(fix);
    unlock();
    save(job);
}

bool watch_gps_get(watch_gps_fix_t *out)
{
    *out = (watch_gps_fix_t){0};
    if (!s_lock) {
        return false;
    }
    lock();
    *out = s_fix;
    out->age_ms = now_ms() - s_fix_ms;
    unlock();
    return out->valid && out->age_ms <= FRESH_MS;
}

void watch_gps_request(bool on)
{
    if (!s_lock) {
        return;
    }
    lock();
    s_requests += on ? 1 : s_requests > 0 ? -1 : 0;
    unlock();
}

bool watch_gps_wanted(void)
{
    if (!s_lock) {
        return false;
    }
    lock();
    /* A flight goes on being recorded when the pilot looks at another app. */
    bool wanted = s_requests > 0 || (s_flight.phase == FLIGHT_FLYING && now_ms() - s_fix_ms < LOST_MS);
    unlock();
    return wanted;
}

/* ---- Flight ------------------------------------------------------------- */

void watch_flight_get(watch_flight_t *out)
{
    *out = (watch_flight_t){0};
    if (!s_lock) {
        return;
    }
    lock();
    const flight_t *f = &s_flight;
    out->phase = f->phase == FLIGHT_FLYING ? WATCH_FLIGHT_FLYING
               : f->phase == FLIGHT_LANDED ? WATCH_FLIGHT_LANDED : WATCH_FLIGHT_GROUND;
    out->height_m = flight_height_m(f);
    out->climb_ms = f->climb_ms;
    out->course_deg = f->course_deg;
    out->time_s = flight_time_ms(f, now_ms()) / 1000;
    out->max_height_m = flight_max_height_m(f);
    out->max_speed_kmh = f->max_speed_kmh;
    out->distance_m = f->distance_m;
    if (f->phase != FLIGHT_GROUND) {
        out->takeoff_lat = f->takeoff_lat;
        out->takeoff_lon = f->takeoff_lon;
        out->takeoff_alt_m = f->takeoff_alt_m;
        out->home_m = gps_distance_m(f->last.lat, f->last.lon, f->takeoff_lat, f->takeoff_lon);
        out->home_deg = gps_bearing_deg(f->last.lat, f->last.lon, f->takeoff_lat, f->takeoff_lon);
    }
    unlock();
}

bool watch_flight_set_takeoff(void)
{
    if (!s_lock) {
        return false;
    }
    lock();
    bool was_flying = s_flight.phase == FLIGHT_FLYING;
    bool ok = s_fix.valid && now_ms() - s_fix_ms <= FRESH_MS && flight_set_takeoff(&s_flight);
    if (ok && !was_flying) {
        s_start_unix_ms = s_fix.time_ms > 0 ? s_fix.time_ms : (int64_t)time(NULL) * 1000;
    }
    unlock();
    return ok;
}

void watch_flight_reset(void)
{
    if (!s_lock) {
        return;
    }
    lock();
    save_job_t *job = s_flight.phase == FLIGHT_FLYING ? copy_track() : NULL; /* a landed one is saved already */
    flight_reset(&s_flight);
    unlock();
    save(job);
}

int watch_flight_track(watch_track_point_t *out, int max)
{
    if (!s_lock || max < 2) {
        return 0;
    }
    int *indexes = malloc(max * sizeof(int));
    if (!indexes) {
        return 0;
    }
    lock();
    int n = s_flight.track.entries ? gps_track_pick(&s_flight.track, indexes, max) : 0;
    for (int i = 0; i < n; i++) {
        const gps_track_entry_t *p = gps_track_at(&s_flight.track, indexes[i]);
        out[i] = (watch_track_point_t){p->lat, p->lon, p->alt_m - s_flight.takeoff_alt_m};
    }
    unlock();
    free(indexes);
    return n;
}

/* ---- Simulator ---------------------------------------------------------- */

static void sim_cb(void *arg)
{
    lock();
    save_job_t *job = NULL;
    if (s_simulating) {
        flight_sample_t s;
        gps_sim_step(&s_sim, &s);
        const watch_gps_fix_t fix = {
            .valid = true, .lat = s.lat, .lon = s.lon, .alt_m = s.alt_m, .speed_kmh = s.speed_kmh,
            .course_deg = s.course_deg, .accuracy_m = s.accuracy_m, .satellites = 14,
            .time_ms = (int64_t)time(NULL) * 1000,
        };
        job = take_fix(&fix);
    }
    unlock();
    save(job);
}

void watch_gps_simulate(bool on)
{
    if (!s_lock || !s_sim_timer) {
        return;
    }
    lock();
    save_job_t *job = NULL;
    bool change = s_simulating != on;
    if (change) {
        job = !s_simulating && s_flight.phase == FLIGHT_FLYING ? copy_track() : NULL; /* a real flight */
        s_simulating = on;
        s_fix = (watch_gps_fix_t){0};
        /* From scratch: the filters must not carry on from the other place. */
        flight_init(&s_flight, s_flight.track.entries, s_flight.track.capacity);
        gps_sim_init(&s_sim, SIM_LAT, SIM_LON, SIM_ALT_M);
        if (on) {
            esp_timer_start_periodic(s_sim_timer, 1000000);
        } else {
            esp_timer_stop(s_sim_timer);
        }
    }
    unlock();
    save(job);
}

bool watch_gps_simulated(void)
{
    if (!s_lock) {
        return false;
    }
    lock();
    bool on = s_simulating;
    unlock();
    return on;
}

void watch_gps_init(void)
{
    gps_track_entry_t *entries = heap_caps_malloc(TRACK_POINTS * sizeof(*entries), MALLOC_CAP_SPIRAM);
    if (!entries) {
        ESP_LOGE(TAG, "no memory for the track");
    }
    flight_init(&s_flight, entries, TRACK_POINTS);
    const esp_timer_create_args_t args = {.callback = sim_cb, .name = "gps_sim", .skip_unhandled_events = true};
    if (esp_timer_create(&args, &s_sim_timer) != ESP_OK) {
        ESP_LOGE(TAG, "no simulator");
    }
    s_lock = xSemaphoreCreateMutex(); /* last: the other functions do nothing until it exists */
}
