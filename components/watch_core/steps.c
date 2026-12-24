/*
 * Daily step count. The motion sensor counts steps in hardware; this keeps a running total for "today",
 * rolls it over at midnight, and remembers it across reboots. Polled from a timer in the LVGL task.
 */
#include <time.h>
#include "watch_core.h"

#define POLL_MS 3000
#define SAVE_EVERY_MS 60000
#define DEFAULT_GOAL 8000

static uint32_t s_today;
static uint32_t s_goal = DEFAULT_GOAL;
static uint32_t s_last_raw;
static int s_day = -1;         /* tm_yday of the day s_today belongs to */
static uint32_t s_unsaved_ms;

uint32_t watch_steps_today(void)
{
    return s_today;
}

uint32_t watch_steps_goal(void)
{
    return s_goal;
}

void watch_steps_set_goal(uint32_t goal)
{
    s_goal = goal;
    settings_set_int("step_goal", goal);
}

static void save(void)
{
    settings_set_int("steps_today", s_today);
    settings_set_int("steps_day", s_day);
    s_unsaved_ms = 0;
}

static void tick(lv_timer_t *timer)
{
    uint32_t raw = board_imu_steps();
    uint32_t delta = raw >= s_last_raw ? raw - s_last_raw : raw; /* the chip count resets on power loss */
    s_last_raw = raw;

    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    if (local.tm_yday != s_day) {
        s_day = local.tm_yday;
        s_today = 0;
        save();
    }

    if (delta > 0) {
        s_today += delta;
        s_unsaved_ms += POLL_MS;
        if (s_unsaved_ms >= SAVE_EVERY_MS) {
            save();
        }
    }
}

void watch_steps_init(void)
{
    s_goal = settings_get_int("step_goal", DEFAULT_GOAL);

    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    s_day = local.tm_yday;
    /* Keep today's total only if the saved count is from today. */
    if (settings_get_int("steps_day", -1) == s_day) {
        s_today = settings_get_int("steps_today", 0);
    }
    lv_timer_create(tick, POLL_MS, NULL);
}
