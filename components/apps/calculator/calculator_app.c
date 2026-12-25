/* Pocket calculator. Works left to right without precedence: 2 + 3 x 4 = 20. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "watch_core.h"

#define MAX_DIGITS 10
#define TEXT_LEN 32

/* Keys are named by one character: the digits, . + - * / = % and these. */
#define KEY_CLEAR 'C'
#define KEY_BACK 'B'
#define KEY_SIGN 'S'

/* ---- The calculation. Static, so it survives leaving the app. ---- */

static char s_entry[TEXT_LEN]; /* the number as typed so far */
static bool s_typing;          /* the display shows s_entry, otherwise s_value */
static double s_value;         /* the number on the display */
static double s_left;          /* left side of the pending operation */
static char s_op;              /* pending operation, 0 = none */
static bool s_have_right;      /* a number was given after the operator */
static bool s_error;

static void clear_all(void)
{
    s_entry[0] = 0;
    s_typing = false;
    s_value = 0;
    s_left = 0;
    s_op = 0;
    s_have_right = false;
    s_error = false;
}

static void format(char out[TEXT_LEN], double value)
{
    snprintf(out, TEXT_LEN, "%.*g", MAX_DIGITS, value);
    /* Shorten the exponent: 1e+20 to 1e20, 1e-05 to 1e-5. */
    char *from = strchr(out, 'e');
    if (from) {
        char *to = ++from;
        if (*from == '-') {
            to++;
        }
        from++;
        while (*from == '0') {
            from++;
        }
        memmove(to, from, strlen(from) + 1);
    }
}

static void set_value(double value)
{
    s_typing = false;
    if (!isfinite(value)) {
        clear_all();
        s_error = true;
        return;
    }
    s_value = value == 0 ? 0 : value; /* no "-0" */
}

static void calculate(void)
{
    double a = s_left, b = s_value, r = 0;
    switch (s_op) {
    case '+':
    case '-':
        r = s_op == '+' ? a + b : a - b;
        /* Hide binary rounding: 0.3 - 0.1 - 0.2 must be 0. */
        if (fabs(r) < 1e-14 * fmax(fabs(a), fabs(b))) {
            r = 0;
        }
        break;
    case '*':
        r = a * b;
        break;
    case '/':
        r = b == 0 ? NAN : a / b;
        break;
    }
    s_op = 0;
    s_have_right = false;
    set_value(r);
}

static void type_key(char key)
{
    if (!s_typing) {
        strcpy(s_entry, "0");
        s_typing = true;
        s_have_right = true;
    }
    size_t len = strlen(s_entry);
    if (key == '.') {
        if (!strchr(s_entry, '.')) {
            strcpy(s_entry + len, ".");
        }
    } else {
        int digits = 0;
        for (const char *p = s_entry; *p; p++) {
            digits += *p >= '0' && *p <= '9';
        }
        if (strcmp(s_entry, "0") == 0 || strcmp(s_entry, "-0") == 0) {
            s_entry[len - 1] = key; /* no leading zero */
        } else if (digits < MAX_DIGITS) {
            s_entry[len] = key;
            s_entry[len + 1] = 0;
        }
    }
    s_value = strtod(s_entry, NULL);
}

static void press(char key)
{
    if (key == KEY_CLEAR) {
        clear_all();
        return;
    }
    if (s_error) {
        /* A new number or backspace leaves the error; the rest has nothing to work on. */
        if (key != KEY_BACK && key != '.' && (key < '0' || key > '9')) {
            return;
        }
        clear_all();
    }
    switch (key) {
    case '+':
    case '-':
    case '*':
    case '/':
        if (s_op && s_have_right) {
            calculate();
            if (s_error) {
                return;
            }
        }
        set_value(s_value);
        s_left = s_value;
        s_op = key;
        s_have_right = false;
        break;
    case '=':
        if (s_op) {
            calculate();
        } else {
            set_value(s_value);
        }
        break;
    case '%':
        /* 200 + 10 % means 10 percent of 200; otherwise just a hundredth. */
        set_value(s_op == '+' || s_op == '-' ? s_left * s_value / 100 : s_value / 100);
        s_have_right = true;
        break;
    case KEY_SIGN:
        if (s_typing) {
            if (s_entry[0] == '-') {
                memmove(s_entry, s_entry + 1, strlen(s_entry));
            } else {
                memmove(s_entry + 1, s_entry, strlen(s_entry) + 1);
                s_entry[0] = '-';
            }
            s_value = strtod(s_entry, NULL);
        } else {
            set_value(-s_value);
            s_have_right = true;
        }
        break;
    case KEY_BACK:
        /* Only takes back typing, not results. */
        if (s_typing) {
            s_entry[strlen(s_entry) - 1] = 0;
            if (s_entry[0] == 0 || strcmp(s_entry, "-") == 0) {
                strcpy(s_entry, "0");
            }
            s_value = strtod(s_entry, NULL);
        }
        break;
    default:
        type_key(key);
        break;
    }
}

/* ---- The screen ---- */

#define COLS 4
#define ROWS 5
#define KEY_H 70
#define GAP 6
#define GRID_Y 108
#define KEY_W ((BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X - (COLS - 1) * GAP) / COLS)
#define TEXT_PAD_X 48 /* the display sits between the round top corners */
#define TEXT_W (BOARD_LCD_H_RES - 2 * TEXT_PAD_X)
#define BASELINE_Y 98 /* the number stands on this line in every font size */

static const char s_keys[ROWS][COLS + 1] = {"CB%/", "789*", "456-", "123+", "S0.="};
static const char s_ops[] = "/*-+";

static lv_obj_t *s_number, *s_pending;
static lv_obj_t *s_op_btn[sizeof(s_ops) - 1];

static void show(void)
{
    static const int sizes[] = {64, 40, 28};
    char text[TEXT_LEN];
    if (s_error) {
        strcpy(text, "Error");
    } else if (s_typing) {
        strcpy(text, s_entry);
    } else {
        format(text, s_value);
    }
    /* The biggest font the number fits in. */
    const lv_font_t *font = NULL;
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        lv_point_t size;
        font = watch_font(sizes[i]);
        lv_text_get_size(&size, text, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (size.x <= TEXT_W) {
            break;
        }
    }
    lv_obj_set_style_text_font(s_number, font, 0);
    lv_obj_set_y(s_number, BASELINE_Y - (font->line_height - font->base_line));
    lv_label_set_text(s_number, text);

    if (s_op) {
        /* The small font has no real multiply and divide signs. */
        format(text, s_left);
        lv_label_set_text_fmt(s_pending, "%s %c", text, s_op == '*' ? 'x' : s_op);
    } else {
        lv_label_set_text(s_pending, "");
    }

    /* The operator that waits for a number is shown inverted. */
    for (size_t i = 0; i < sizeof(s_ops) - 1; i++) {
        bool waiting = s_op == s_ops[i] && !s_have_right;
        lv_obj_set_style_bg_color(s_op_btn[i], waiting ? WATCH_COLOR_TEXT : WATCH_COLOR_ACCENT, 0);
    }
}

static void key_cb(lv_event_t *e)
{
    press((char)(intptr_t)lv_event_get_user_data(e));
    show();
}

static bool has_glyph(const lv_font_t *font, uint32_t letter)
{
    lv_font_glyph_dsc_t dsc;
    return lv_font_get_glyph_dsc(font, &dsc, letter, 0) && !dsc.is_placeholder;
}

static void key_label(lv_obj_t *btn, char key)
{
    const lv_font_t *font = watch_font(40);
    const char digit[2] = {key, 0};
    const char *text = digit;
    switch (key) {
    /* Real signs, unless the font cache was full and this is the bitmap font without them. */
    case '*':
        text = has_glyph(font, 0xD7) ? "\xC3\x97" : "x";
        break;
    case '/':
        text = has_glyph(font, 0xF7) ? "\xC3\xB7" : "/";
        break;
    case '-':
        text = has_glyph(font, 0x2212) ? "\xE2\x88\x92" : "-";
        break;
    case KEY_BACK:
        text = LV_SYMBOL_BACKSPACE;
        font = watch_font(28);
        break;
    case KEY_SIGN:
        text = "+/-";
        font = watch_font(28);
        break;
    }
    lv_obj_t *label = lv_label_create(btn);
    lv_obj_set_style_text_font(label, font, 0);
    lv_label_set_text(label, text);
    lv_obj_center(label);
}

static void create(lv_obj_t *screen)
{
    s_pending = lv_label_create(screen);
    lv_obj_set_style_text_font(s_pending, watch_font(20), 0);
    lv_obj_set_style_text_color(s_pending, WATCH_COLOR_DIM, 0);
    lv_obj_align(s_pending, LV_ALIGN_TOP_RIGHT, -TEXT_PAD_X, 28);

    s_number = lv_label_create(screen);
    lv_obj_set_style_text_color(s_number, WATCH_COLOR_TEXT, 0);
    lv_obj_align(s_number, LV_ALIGN_TOP_RIGHT, -TEXT_PAD_X, 0);

    for (int row = 0; row < ROWS; row++) {
        /* The bottom row is narrower, to stay clear of the round corners. */
        int w = row == ROWS - 1 ? KEY_H : KEY_W;
        int left = (BOARD_LCD_H_RES - COLS * w - (COLS - 1) * GAP) / 2;
        for (int col = 0; col < COLS; col++) {
            char key = s_keys[row][col];
            const char *op = strchr(s_ops, key);
            lv_obj_t *btn = lv_button_create(screen);
            lv_obj_set_size(btn, w, KEY_H);
            lv_obj_set_pos(btn, left + col * (w + GAP), GRID_Y + row * (KEY_H + GAP));
            lv_obj_set_style_radius(btn, KEY_H / 2, 0);
            lv_obj_set_style_shadow_width(btn, 0, 0);
            lv_obj_set_style_pad_all(btn, 0, 0);
            lv_obj_set_style_bg_color(btn,
                                      key == KEY_CLEAR    ? lv_color_hex(0xD93025)
                                      : op || key == '=' ? WATCH_COLOR_ACCENT
                                                         : WATCH_COLOR_SURFACE,
                                      0);
            lv_obj_set_style_text_color(btn, op || key == '=' ? lv_color_black() : WATCH_COLOR_TEXT, 0);
            lv_obj_add_event_cb(btn, key_cb, LV_EVENT_CLICKED, (void *)(intptr_t)key);
            key_label(btn, key);
            if (op) {
                s_op_btn[op - s_ops] = btn;
            }
        }
    }
    show();
}

static void destroy(void)
{
    s_number = NULL;
    s_pending = NULL;
    memset(s_op_btn, 0, sizeof(s_op_btn));
}

const watch_app_t calculator_app = {
    .id = "calculator",
    .name = "Calculator",
    .icon = LV_SYMBOL_KEYBOARD,
    .create = create,
    .destroy = destroy,
};
