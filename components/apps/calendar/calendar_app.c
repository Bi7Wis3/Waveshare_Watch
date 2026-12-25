/* Month calendar. Swipe up or down to change the month, tap the header to come back to today. */
#include <time.h>
#include "watch_core.h"

#define ROWS 6
#define COLS 7
#define WEEK_W 32 /* the week number column */
#define CELL_W 46
#define CELL_H 52
#define CIRCLE 42 /* the mark on today */
#define GRID_X ((BOARD_LCD_H_RES - WEEK_W - COLS * CELL_W) / 2)
#define NAMES_Y 80
#define GRID_Y 110
#define FOOTER_Y 436

static const char *const s_months[12] = {"January", "February", "March",     "April",   "May",      "June",
                                         "July",    "August",   "September", "October", "November", "December"};
static const char *const s_weekdays[COLS] = {"Mo", "Tu", "We", "Th", "Fr", "Sa", "Su"};

static int s_year, s_month; /* the month on screen; month 0..11 */
static struct tm s_today;

static lv_obj_t *s_header, *s_footer;
static lv_obj_t *s_day[ROWS * COLS];
static lv_obj_t *s_week[ROWS];
static lv_timer_t *s_timer;

static bool is_leap(int year)
{
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

static int days_in_month(int year, int month)
{
    static const uint8_t days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return month == 1 && is_leap(year) ? 29 : days[month];
}

/* Day of the year, 1 = 1 January. */
static int year_day(int year, int month, int day)
{
    for (int m = 0; m < month; m++) {
        day += days_in_month(year, m);
    }
    return day;
}

/* 0 = Monday ... 6 = Sunday. */
static int weekday(int year, int month, int day)
{
    int y = year - 1;
    return (int)(((int64_t)y * 365 + y / 4 - y / 100 + y / 400 + year_day(year, month, day) - 1) % 7);
}

/* ISO 8601: a week belongs to the year that holds its Thursday. */
static int iso_week(int year, int month, int day)
{
    int thursday = year_day(year, month, day) - weekday(year, month, day) + 3;
    if (thursday < 1) {
        thursday += is_leap(year - 1) ? 366 : 365;
    } else if (thursday > (is_leap(year) ? 366 : 365)) {
        return 1;
    }
    return (thursday - 1) / 7 + 1;
}

static void show_month(void)
{
    lv_label_set_text_fmt(s_header, "%s %d", s_months[s_month], s_year);

    int first = weekday(s_year, s_month, 1);
    int count = days_in_month(s_year, s_month);
    bool this_month = s_year == s_today.tm_year + 1900 && s_month == s_today.tm_mon;
    for (int i = 0; i < ROWS * COLS; i++) {
        int day = i - first + 1;
        if (day < 1 || day > count) {
            lv_obj_add_flag(s_day[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        bool today = this_month && day == s_today.tm_mday;
        lv_color_t color = i % COLS >= 5 ? WATCH_COLOR_DIM : WATCH_COLOR_TEXT;
        lv_label_set_text_fmt(s_day[i], "%d", day);
        lv_obj_set_style_text_color(s_day[i], today ? lv_color_black() : color, 0);
        lv_obj_set_style_bg_opa(s_day[i], today ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_remove_flag(s_day[i], LV_OBJ_FLAG_HIDDEN);
    }
    for (int row = 0; row < ROWS; row++) {
        int day = row * COLS - first + 1; /* the Monday; may fall outside the month */
        if (day > count) {
            lv_label_set_text(s_week[row], "");
        } else {
            lv_label_set_text_fmt(s_week[row], "%d", iso_week(s_year, s_month, day < 1 ? 1 : day));
        }
    }
    lv_label_set_text_fmt(s_footer, "Week %d - Day %d",
                          iso_week(s_today.tm_year + 1900, s_today.tm_mon, s_today.tm_mday), s_today.tm_yday + 1);
}

static void read_today(void)
{
    time_t now = time(NULL);
    localtime_r(&now, &s_today);
}

static void show_current_month(void)
{
    read_today();
    s_year = s_today.tm_year + 1900;
    s_month = s_today.tm_mon;
    show_month();
}

/* Redraws only when the date changed. If today's month was on screen, stay with today. */
static void check_day(void)
{
    struct tm old = s_today;
    read_today();
    if (old.tm_yday == s_today.tm_yday && old.tm_year == s_today.tm_year) {
        return;
    }
    if (s_year == old.tm_year + 1900 && s_month == old.tm_mon) {
        s_year = s_today.tm_year + 1900;
        s_month = s_today.tm_mon;
    }
    show_month();
}

static void timer_cb(lv_timer_t *timer)
{
    check_day();
}

static void header_cb(lv_event_t *e)
{
    show_current_month();
}

static lv_obj_t *text_cell(lv_obj_t *screen, int x, int y, int w, int font, lv_color_t color)
{
    lv_obj_t *label = lv_label_create(screen);
    lv_obj_set_width(label, w);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(label, watch_font(font), 0);
    lv_obj_set_style_text_color(label, color, 0);
    return label;
}

static void create(lv_obj_t *screen)
{
    s_header = lv_label_create(screen);
    lv_obj_set_style_text_font(s_header, watch_font(28), 0);
    lv_obj_align(s_header, LV_ALIGN_TOP_MID, 0, WATCH_SAFE_PAD_Y - 14);
    lv_obj_add_flag(s_header, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s_header, 20);
    lv_obj_add_event_cb(s_header, header_cb, LV_EVENT_CLICKED, NULL);

    for (int col = 0; col < COLS; col++) {
        lv_obj_t *name = text_cell(screen, GRID_X + WEEK_W + col * CELL_W, NAMES_Y, CELL_W, 20,
                                   col >= 5 ? WATCH_COLOR_DIM : WATCH_COLOR_TEXT);
        lv_label_set_text(name, s_weekdays[col]);
    }

    int day_pad = (CIRCLE - lv_font_get_line_height(watch_font(20))) / 2;
    int week_pad = (CELL_H - lv_font_get_line_height(watch_font(14))) / 2;
    for (int row = 0; row < ROWS; row++) {
        int y = GRID_Y + row * CELL_H;
        s_week[row] = text_cell(screen, GRID_X, y + week_pad, WEEK_W, 14, WATCH_COLOR_DIM);
        for (int col = 0; col < COLS; col++) {
            int x = GRID_X + WEEK_W + col * CELL_W;
            lv_obj_t *day = text_cell(screen, x + (CELL_W - CIRCLE) / 2, y + (CELL_H - CIRCLE) / 2, CIRCLE, 20,
                                      WATCH_COLOR_TEXT);
            lv_obj_set_height(day, CIRCLE);
            lv_obj_set_style_pad_top(day, day_pad, 0);
            lv_obj_set_style_radius(day, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(day, WATCH_COLOR_ACCENT, 0);
            s_day[row * COLS + col] = day;
        }
    }

    s_footer = lv_label_create(screen);
    lv_obj_set_style_text_font(s_footer, watch_font(20), 0);
    lv_obj_set_style_text_color(s_footer, WATCH_COLOR_DIM, 0);
    lv_obj_align(s_footer, LV_ALIGN_TOP_MID, 0, FOOTER_Y);

    s_timer = lv_timer_create(timer_cb, 1000, NULL);
    show_current_month();
}

static void destroy(void)
{
    lv_timer_delete(s_timer);
    s_timer = NULL;
    s_header = NULL;
    s_footer = NULL;
    for (int i = 0; i < ROWS * COLS; i++) {
        s_day[i] = NULL;
    }
    for (int i = 0; i < ROWS; i++) {
        s_week[i] = NULL;
    }
}

static void pause(void)
{
    lv_timer_pause(s_timer);
}

static void resume(void)
{
    check_day();
    lv_timer_resume(s_timer);
}

/* Up = next month, down = previous month. Sideways swipes are left to the app manager. */
static bool on_gesture(lv_dir_t dir)
{
    if (dir == LV_DIR_TOP) {
        if (++s_month > 11) {
            s_month = 0;
            s_year++;
        }
    } else if (dir == LV_DIR_BOTTOM) {
        if (--s_month < 0) {
            s_month = 11;
            s_year--;
        }
    } else {
        return false;
    }
    show_month();
    return true;
}

const watch_app_t calendar_app = {
    .id = "calendar",
    .name = "Calendar",
    .icon = LV_SYMBOL_LIST,
    .create = create,
    .destroy = destroy,
    .pause = pause,
    .resume = resume,
    .on_gesture = on_gesture,
};
