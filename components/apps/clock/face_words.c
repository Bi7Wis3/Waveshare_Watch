/* Word face: the time written out, "ten past three", rounded to five minutes. */
#include <stdio.h>
#include "clock_face.h"

static lv_obj_t *s_words, *s_date;

static const char *const s_names[] = {"twelve", "one",   "two", "three", "four",  "five",  "six",
                                      "seven",  "eight", "nine", "ten",  "eleven", "twelve"};

static void create(lv_obj_t *parent)
{
    s_words = clock_label(parent, 64, WATCH_COLOR_TEXT);
    lv_label_set_long_mode(s_words, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_words, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X);
    lv_obj_set_style_text_align(s_words, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_words, LV_ALIGN_CENTER, 0, -10);

    s_date = clock_label(parent, 28, WATCH_COLOR_DIM);
    lv_obj_align(s_date, LV_ALIGN_BOTTOM_MID, 0, -WATCH_SAFE_PAD_Y);
}

static void update(const struct tm *now, const board_power_status_t *power)
{
    (void)power;
    static const char *const minute_words[] = {"",          "five past",     "ten past", "quarter past",
                                               "twenty past", "twenty-five past", "half past"};
    int hour12 = now->tm_hour % 12;
    int slot = (now->tm_min + 2) / 5; /* 0..12, rounded to the nearest five minutes */
    char text[64];
    if (slot == 0 || slot == 12) {
        snprintf(text, sizeof(text), "%s\no'clock", s_names[slot == 12 ? hour12 + 1 : hour12]);
    } else if (slot <= 6) {
        snprintf(text, sizeof(text), "%s\n%s", minute_words[slot], s_names[hour12]);
    } else {
        static const char *const to_words[] = {"", "twenty-five to", "twenty to", "quarter to", "ten to", "five to"};
        snprintf(text, sizeof(text), "%s\n%s", to_words[slot - 6], s_names[hour12 + 1]);
    }
    lv_label_set_text(s_words, text);

    char date[32];
    clock_format_date(date, sizeof(date), now);
    lv_label_set_text(s_date, date);
}

static void destroy(void)
{
    s_words = s_date = NULL;
}

const clock_face_t face_words = {"words", "Words", create, update, destroy};
