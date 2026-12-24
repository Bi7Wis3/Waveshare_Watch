#include <stdlib.h>
#include <sys/time.h>
#include "esp_log.h"
#include "watch_core.h"

static const char *TAG = "time";

/* A clock chip reading before the firmware was built cannot be right, and neither can one decades ahead
   (Waveshare's factory firmware stores the year in a different way, which reads back as about 2056). */
#define EARLIEST_PLAUSIBLE ((time_t)WATCH_BUILD_EPOCH - 86400)
#define LATEST_PLAUSIBLE ((time_t)WATCH_BUILD_EPOCH + 15LL * 365 * 86400)

/* UTC calendar fields to seconds since 1970 (the C library has no portable timegm). */
static time_t utc_to_epoch(const struct tm *t)
{
    int y = t->tm_year + 1900;
    int m = t->tm_mon + 1;
    if (m <= 2) {
        y--;
        m += 12;
    }
    int64_t days = 365LL * y + y / 4 - y / 100 + y / 400 + (153 * (m - 3) + 2) / 5 + t->tm_mday - 719469;
    return (time_t)(days * 86400 + t->tm_hour * 3600 + t->tm_min * 60 + t->tm_sec);
}

static void apply_tz(const char *tz)
{
    setenv("TZ", tz, 1);
    tzset();
}

void time_service_set(time_t utc)
{
    const struct timeval tv = {.tv_sec = utc};
    settimeofday(&tv, NULL);
    struct tm t;
    gmtime_r(&utc, &t);
    if (board_rtc_set(&t) != ESP_OK) {
        ESP_LOGE(TAG, "could not write the clock chip");
    }
    watch_alerts_time_changed();
}

void time_service_set_tz(const char *posix_tz)
{
    apply_tz(posix_tz);
    settings_set_str("tz", posix_tz);
    watch_alerts_time_changed();
}

void time_service_init(void)
{
    char tz[64];
    settings_get_str("tz", tz, sizeof(tz), WATCH_DEFAULT_TZ);
    apply_tz(tz);

    struct tm t;
    bool valid = false;
    esp_err_t err = board_rtc_get(&t, &valid);
    time_t now = err == ESP_OK ? utc_to_epoch(&t) : 0;
    if (err == ESP_OK && valid && now >= EARLIEST_PLAUSIBLE && now <= LATEST_PLAUSIBLE) {
        const struct timeval tv = {.tv_sec = now};
        settimeofday(&tv, NULL);
        ESP_LOGI(TAG, "time from the clock chip: %lld", (long long)now);
    } else {
        /* Better a slightly old time than 1970: start from the moment the firmware was built. */
        ESP_LOGW(TAG, "clock chip has no valid time (err=%s valid=%d), starting from the build time",
                 esp_err_to_name(err), valid);
        time_service_set((time_t)WATCH_BUILD_EPOCH);
    }
}
