/* A watch face: one way of drawing the time. To add one, write face_<name>.c and list it in clock_app.c. */
#pragma once

#include <time.h>
#include "watch_core.h"

typedef struct {
    const char *id;
    const char *name;
    /* Build the face inside `parent`, which fills the screen. */
    void (*create)(lv_obj_t *parent);
    /* Called once a second with the local time, and right after create. */
    void (*update)(const struct tm *now, const board_power_status_t *power);
    /* Drop pointers into the face. The clock app deletes `parent` afterwards. */
    void (*destroy)(void);
} clock_face_t;

extern const clock_face_t face_digital;
extern const clock_face_t face_stack;
extern const clock_face_t face_analog;
extern const clock_face_t face_minimal;
extern const clock_face_t face_words;

/* "Thu 24 Dec" */
void clock_format_date(char *out, size_t len, const struct tm *now);
/* Battery icon and percentage, or a plug icon when there is no battery. */
void clock_format_battery(char *out, size_t len, const board_power_status_t *power);
/* A plain label with the given font size and colour. */
lv_obj_t *clock_label(lv_obj_t *parent, int font_size, lv_color_t color);
