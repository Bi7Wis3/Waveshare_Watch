/*
 * Phone: dial pad, call screens, recent numbers, contacts from the SD card and the SIP account form.
 * The calls themselves live in watch_core (watch_sip_*), so they go on when this app is closed. A timer asks
 * for their state and shows the view that belongs to it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "watch_core.h"

#define POLL_MS 200
#define SETTLE_MS 400 /* taps this soon after a view appeared were meant for the one before it */
#define ERROR_MS 4000
#define NOTE_MS 2000
#define TYPED_MAX 24
#define NUMBER_LEN 48 /* as watch_sip_status_t.peer */
#define COLOR_RED lv_color_hex(0xD93025)

enum {
    VIEW_DIAL,
    VIEW_OUTGOING,
    VIEW_INCOMING,
    VIEW_TALK,
    VIEW_KEYPAD, /* tones during a call */
    VIEW_ENDED,
    VIEW_LIST, /* this one and the form are built when opened */
    VIEW_FORM,
    VIEW_COUNT,
};

static lv_obj_t *s_screen;
static lv_obj_t *s_views[VIEW_COUNT]; /* one full-screen layer each, one visible */
static lv_timer_t *s_timer;
static int s_view;            /* on screen now, -1 = none yet */
static int s_sub;             /* without a call: VIEW_DIAL, VIEW_LIST or VIEW_FORM */
static uint32_t s_view_since; /* tick when it appeared */
static uint32_t s_awake_at;
static bool s_dismissed;   /* the "call ended" view was tapped away */
static bool s_keypad_open; /* over the running call */

static char s_number[NUMBER_LEN]; /* on the dial pad; survives leaving the app */
static char s_error[40];          /* shown in the status line for a while */
static uint32_t s_error_at;
static char s_note[24]; /* the same, under the call timer */
static uint32_t s_note_at;
static char s_tones[TYPED_MAX + 1];

static lv_obj_t *s_status, *s_number_label;
static char s_status_shown[64];
static lv_color_t s_status_color;
static lv_obj_t *s_peer[4]; /* in the outgoing, incoming, talk and ended views */
static char s_peer_shown[NUMBER_LEN];
static lv_obj_t *s_out_state, *s_ended_reason, *s_ended_time;
static lv_obj_t *s_digit[6]; /* MMM:SS, the first one only after 100 minutes */
static lv_obj_t *s_note_label, *s_mute_btn, *s_keypad_time, *s_tones_label;
static lv_obj_t *s_field[3], *s_keyboard, *s_form_hint; /* server, user, password */

static void refresh(void);

static void set_text(lv_obj_t *label, const char *text)
{
    if (strcmp(lv_label_get_text(label), text) != 0) {
        lv_label_set_text(label, text);
    }
}

static bool settled(void)
{
    return lv_tick_elaps(s_view_since) >= SETTLE_MS;
}

static void show_sub(int view)
{
    s_sub = view;
    refresh();
}

/* ---- Recent numbers ---------------------------------------------------- */

#define RECENT_KEY "ph_recent"
#define MAX_RECENT 8

static char s_recent[MAX_RECENT][NUMBER_LEN]; /* newest first, "" = unused */

static void recent_load(void)
{
    char all[MAX_RECENT * NUMBER_LEN];
    settings_get_str(RECENT_KEY, all, sizeof(all), "");
    memset(s_recent, 0, sizeof(s_recent));
    int count = 0;
    char *save = NULL;
    for (char *p = strtok_r(all, "\n", &save); p && count < MAX_RECENT; p = strtok_r(NULL, "\n", &save)) {
        strlcpy(s_recent[count++], p, NUMBER_LEN);
    }
}

static void recent_add(const char *number)
{
    if (!number[0] || strcmp(s_recent[0], number) == 0) {
        return;
    }
    char add[NUMBER_LEN]; /* `number` may point into the list */
    strlcpy(add, number, sizeof(add));
    int at = 1;
    while (at < MAX_RECENT - 1 && strcmp(s_recent[at], add) != 0) {
        at++;
    }
    memmove(s_recent[1], s_recent[0], at * NUMBER_LEN);
    strlcpy(s_recent[0], add, NUMBER_LEN);

    char all[MAX_RECENT * NUMBER_LEN] = "";
    for (int i = 0; i < MAX_RECENT && s_recent[i][0]; i++) {
        if (i) {
            strlcat(all, "\n", sizeof(all));
        }
        strlcat(all, s_recent[i], sizeof(all));
    }
    settings_set_str(RECENT_KEY, all);
}

/* ---- Contacts ---------------------------------------------------------- */

#define CONTACTS_PATH BOARD_SD_MOUNT "/contacts.txt"
#define MAX_CONTACTS 50

typedef struct {
    char name[TYPED_MAX + 1];
    char number[NUMBER_LEN];
} contact_t;

static contact_t *s_contacts; /* read when the list opens */
static int s_contact_count;

static char *trim(char *text)
{
    text += strspn(text, " \t\r\n");
    size_t len = strlen(text);
    while (len > 0 && strchr(" \t\r\n", text[len - 1])) {
        text[--len] = 0;
    }
    return text;
}

static void contacts_free(void)
{
    free(s_contacts);
    s_contacts = NULL;
    s_contact_count = 0;
}

/* Lines of "Name,number" or "Name;number"; blank lines and lines starting with # are skipped. */
static void contacts_load(void)
{
    contacts_free();
    FILE *file = board_sd_mounted() ? fopen(CONTACTS_PATH, "r") : NULL;
    if (!file) {
        return;
    }
    s_contacts = calloc(MAX_CONTACTS, sizeof(contact_t));
    char line[128];
    while (s_contacts && s_contact_count < MAX_CONTACTS && fgets(line, sizeof(line), file)) {
        if (!strchr(line, '\n')) {
            int c; /* too long: drop the rest of the line */
            while ((c = fgetc(file)) != EOF && c != '\n') {
            }
        }
        char *name = line;
        if (strncmp(name, "\xEF\xBB\xBF", 3) == 0) {
            name += 3; /* byte order mark of some editors */
        }
        name = trim(name);
        char *number = strpbrk(name, ",;");
        if (name[0] == '#' || !number) {
            continue;
        }
        *number++ = 0;
        name = trim(name);
        number = trim(number);
        if (!number[0]) {
            continue;
        }
        size_t len = strlen(name);
        if (len > TYPED_MAX) {
            len = TYPED_MAX;
            while (len > 0 && ((uint8_t)name[len] & 0xC0) == 0x80) {
                len--; /* do not cut a letter of several bytes in half */
            }
            name[len] = 0;
        }
        contact_t *contact = &s_contacts[s_contact_count++];
        strlcpy(contact->name, name[0] ? name : number, sizeof(contact->name));
        strlcpy(contact->number, number, sizeof(contact->number));
    }
    fclose(file);
}

/* ---- Building blocks --------------------------------------------------- */

static lv_obj_t *layer(void)
{
    lv_obj_t *obj = lv_obj_create(s_screen);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, lv_pct(100), lv_pct(100));
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static lv_obj_t *text(lv_obj_t *parent, int font_size, lv_color_t color, int y)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, "");
    lv_obj_set_style_text_font(label, watch_font(font_size), 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, y);
    return label;
}

/* One line of fixed width that ends in dots when the text is too long. */
static void one_line(lv_obj_t *label, int width, const lv_font_t *font)
{
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_size(label, width, lv_font_get_line_height(font));
}

static lv_obj_t *peer_text(lv_obj_t *parent, int y)
{
    lv_obj_t *label = text(parent, 40, WATCH_COLOR_TEXT, y);
    one_line(label, 330, watch_font(40));
    return label;
}

static void plain_button(lv_obj_t *btn, lv_color_t color)
{
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, color, 0);
    lv_obj_set_style_text_color(btn, WATCH_COLOR_TEXT, 0);
}

/* Placed by its centre. `cb` may be NULL. */
static lv_obj_t *round_button(lv_obj_t *parent, int x, int y, int size, lv_color_t color, const char *icon,
                              lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, size, size);
    lv_obj_set_pos(btn, x - size / 2, y - size / 2);
    plain_button(btn, color);
    if (cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }
    lv_obj_t *label = lv_label_create(btn);
    lv_obj_set_style_text_font(label, watch_font(28), 0);
    lv_label_set_text(label, icon);
    lv_obj_center(label);
    return btn;
}

/* ---- Number keys, for dialing and for tones ----------------------------- */

#define COLS 3
#define ROWS 4
#define KEY_H 70
#define GAP 6
#define GRID_Y 108
#define KEY_W ((BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X - (COLS - 1) * GAP) / COLS)
#define CENTER_X (BOARD_LCD_H_RES / 2)
#define BOTTOM_Y 450  /* centre of the buttons under the keys */
#define BOTTOM_X 90   /* the outer ones, from the middle: clear of the round corners */
#define BASELINE_Y 98 /* the number stands on this line in every font size */
#define NUMBER_W (BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X)

static const char s_keys[ROWS][COLS + 1] = {"123", "456", "789", "*0#"};

static void create_keys(lv_obj_t *parent, lv_event_cb_t cb, bool plus)
{
    for (int row = 0; row < ROWS; row++) {
        for (int col = 0; col < COLS; col++) {
            const char key[2] = {s_keys[row][col], 0};
            lv_obj_t *btn = lv_button_create(parent);
            lv_obj_set_size(btn, KEY_W, KEY_H);
            lv_obj_set_pos(btn, WATCH_SAFE_PAD_X + col * (KEY_W + GAP), GRID_Y + row * (KEY_H + GAP));
            plain_button(btn, WATCH_COLOR_SURFACE);
            void *data = (void *)(intptr_t)key[0];
            if (plus && key[0] == '0') {
                /* Held it types a plus, so releasing it after that must not type a zero. */
                lv_obj_add_event_cb(btn, cb, LV_EVENT_SHORT_CLICKED, data);
                lv_obj_add_event_cb(btn, cb, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)'+');
                lv_obj_t *hint = lv_label_create(btn);
                lv_label_set_text(hint, "+");
                lv_obj_set_style_text_font(hint, watch_font(20), 0);
                lv_obj_set_style_text_color(hint, WATCH_COLOR_DIM, 0);
                lv_obj_align(hint, LV_ALIGN_RIGHT_MID, -20, 0);
            } else {
                lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, data);
            }
            lv_obj_t *label = lv_label_create(btn);
            lv_obj_set_style_text_font(label, watch_font(40), 0);
            lv_label_set_text(label, key);
            lv_obj_center(label);
        }
    }
}

static bool fits(const char *string, const lv_font_t *font, int width)
{
    lv_point_t size;
    lv_text_get_size(&size, string, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return size.x <= width;
}

/* The biggest font the number fits in. */
static void show_digits(lv_obj_t *label, const char *digits)
{
    static const int sizes[] = {40, 28, 20};
    const lv_font_t *font = NULL;
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        font = watch_font(sizes[i]);
        if (fits(digits, font, NUMBER_W)) {
            break;
        }
    }
    lv_obj_set_style_text_font(label, font, 0);
    one_line(label, NUMBER_W, font);
    lv_obj_set_y(label, BASELINE_Y - (font->line_height - font->base_line));
    lv_label_set_text(label, digits);
}

/* ---- Dial pad ---------------------------------------------------------- */

static void show_number(void)
{
    show_digits(s_number_label, s_number);
}

/* Puts a stored number on the dial pad, without the spaces and brackets people write in numbers. */
static void take_number(const char *from)
{
    bool digits = from[strspn(from, "0123456789+*# -()")] == 0;
    size_t len = 0;
    for (; *from && len < sizeof(s_number) - 1; from++) {
        if (!digits || !strchr(" -()", *from)) {
            s_number[len++] = *from;
        }
    }
    s_number[len] = 0;
    show_number();
}

static void show_error(const char *message)
{
    strlcpy(s_error, message, sizeof(s_error));
    s_error_at = lv_tick_get();
    refresh();
}

static void digit_cb(lv_event_t *e)
{
    size_t len = strlen(s_number);
    if (len < TYPED_MAX) {
        s_number[len] = (char)(intptr_t)lv_event_get_user_data(e);
        s_number[len + 1] = 0;
        show_number();
    }
}

static void back_cb(lv_event_t *e)
{
    size_t len = strlen(s_number);
    if (lv_event_get_code(e) == LV_EVENT_LONG_PRESSED) {
        len = 0;
    } else if (len > 0) {
        len--;
        while (len > 0 && ((uint8_t)s_number[len] & 0xC0) == 0x80) {
            len--;
        }
    }
    s_number[len] = 0;
    show_number();
}

static void call_cb(lv_event_t *e)
{
    if (!s_number[0]) {
        /* The first tap brings back the last number, the second one calls it. */
        if (s_recent[0][0]) {
            take_number(s_recent[0]);
        } else {
            show_error("Type a number first");
        }
        return;
    }
    esp_err_t err = watch_sip_call(s_number);
    if (err == ESP_OK) {
        recent_add(s_number);
        s_number[0] = 0;
        s_error[0] = 0;
        show_number();
        refresh();
    } else {
        show_error(err == ESP_ERR_INVALID_STATE ? "Not connected" : "Call failed");
    }
}

static void list_cb(lv_event_t *e)
{
    show_sub(VIEW_LIST);
}

static void status_cb(lv_event_t *e)
{
    watch_sip_status_t st;
    watch_sip_get_status(&st);
    if (st.reg == WATCH_SIP_OFF) {
        watch_sip_set_enabled(true);
        refresh();
    } else if (st.reg == WATCH_SIP_NO_ACCOUNT || st.reg == WATCH_SIP_FAILED) {
        show_sub(VIEW_FORM);
    }
}

static void show_status(const watch_sip_status_t *st)
{
    const char *words = "";
    lv_color_t color = WATCH_COLOR_DIM;
    if (s_error[0] && lv_tick_elaps(s_error_at) < ERROR_MS) {
        words = s_error;
        color = COLOR_RED;
    } else {
        s_error[0] = 0;
        switch (st->reg) {
        case WATCH_SIP_OFF:
            words = "Phone is off - tap to switch on";
            break;
        case WATCH_SIP_NO_ACCOUNT:
            words = "No account - tap to set up";
            break;
        case WATCH_SIP_NO_NETWORK:
            words = "No Wi-Fi";
            break;
        case WATCH_SIP_REGISTERING:
            words = "Connecting...";
            break;
        case WATCH_SIP_READY:
            words = "Ready";
            color = WATCH_COLOR_GOOD;
            break;
        case WATCH_SIP_FAILED:
            words = st->reason[0] ? st->reason : "Cannot connect";
            color = COLOR_RED;
            break;
        }
    }
    if (strcmp(words, s_status_shown) == 0 && lv_color_eq(color, s_status_color)) {
        return;
    }
    strlcpy(s_status_shown, words, sizeof(s_status_shown));
    s_status_color = color;
    const lv_font_t *font = watch_font(20);
    if (!fits(words, font, lv_obj_get_style_width(s_status, 0))) {
        font = watch_font(14);
    }
    lv_obj_set_style_text_font(s_status, font, 0);
    lv_obj_set_style_text_color(s_status, color, 0);
    lv_obj_set_height(s_status, lv_font_get_line_height(font));
    lv_label_set_text(s_status, words);
}

static void create_dial(lv_obj_t *parent)
{
    /* The line itself is thin, so an area around it takes the tap. */
    lv_obj_t *area = lv_obj_create(parent);
    lv_obj_remove_style_all(area);
    lv_obj_remove_flag(area, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(area, 320, 48);
    lv_obj_align(area, LV_ALIGN_TOP_MID, 0, 12);
    lv_obj_add_event_cb(area, status_cb, LV_EVENT_CLICKED, NULL);
    s_status = text(area, 20, WATCH_COLOR_DIM, 0);
    one_line(s_status, 316, watch_font(20));
    lv_obj_align(s_status, LV_ALIGN_CENTER, 0, 2);
    s_status_shown[0] = 0;

    s_number_label = text(parent, 40, WATCH_COLOR_TEXT, 0);
    create_keys(parent, digit_cb, true);
    round_button(parent, CENTER_X - BOTTOM_X, BOTTOM_Y, 68, WATCH_COLOR_SURFACE, LV_SYMBOL_LIST, list_cb);
    round_button(parent, CENTER_X, BOTTOM_Y, 82, WATCH_COLOR_GOOD, LV_SYMBOL_CALL, call_cb);
    lv_obj_t *back =
        round_button(parent, CENTER_X + BOTTOM_X, BOTTOM_Y, 68, WATCH_COLOR_SURFACE, LV_SYMBOL_BACKSPACE, NULL);
    lv_obj_add_event_cb(back, back_cb, LV_EVENT_SHORT_CLICKED, NULL);
    lv_obj_add_event_cb(back, back_cb, LV_EVENT_LONG_PRESSED, NULL);
    show_number();
}

/* ---- Call views -------------------------------------------------------- */

#define HANGUP_Y 410

static void hangup_cb(lv_event_t *e)
{
    if (settled()) {
        watch_sip_hangup();
        refresh();
    }
}

static void answer_cb(lv_event_t *e)
{
    if (settled()) {
        watch_sip_answer();
        refresh();
    }
}

static void mute_cb(lv_event_t *e)
{
    watch_sip_status_t st;
    watch_sip_get_status(&st);
    watch_sip_set_muted(!st.muted);
    refresh();
}

static void volume_cb(lv_event_t *e)
{
    static const int steps[] = {60, 75, 90, 100};
    int now = watch_sip_volume_get(), next = steps[0];
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        if (steps[i] > now) {
            next = steps[i];
            break;
        }
    }
    watch_sip_volume_set(next);
    snprintf(s_note, sizeof(s_note), "Volume %d%%", next);
    s_note_at = lv_tick_get();
    refresh();
}

static void show_keypad(bool open)
{
    s_keypad_open = open;
    refresh();
}

static void keypad_cb(lv_event_t *e)
{
    show_keypad(true);
}

static void hide_cb(lv_event_t *e)
{
    show_keypad(false);
}

static void tone_cb(lv_event_t *e)
{
    char key = (char)(intptr_t)lv_event_get_user_data(e);
    watch_sip_dtmf(key);
    size_t len = strlen(s_tones);
    if (len == TYPED_MAX) {
        memmove(s_tones, s_tones + 1, len--); /* full: the oldest goes */
    }
    s_tones[len] = key;
    s_tones[len + 1] = 0;
    show_digits(s_tones_label, s_tones);
}

static void ended_cb(lv_event_t *e)
{
    if (settled()) {
        s_dismissed = true;
        refresh();
    }
}

static void create_outgoing(lv_obj_t *parent)
{
    s_peer[0] = peer_text(parent, 150);
    s_out_state = text(parent, 28, WATCH_COLOR_DIM, 214);
    round_button(parent, CENTER_X, HANGUP_Y, 100, COLOR_RED, LV_SYMBOL_CLOSE, hangup_cb);
}

static void create_incoming(lv_obj_t *parent)
{
    lv_label_set_text(text(parent, 28, WATCH_COLOR_DIM, 90), "Incoming call");
    s_peer[1] = peer_text(parent, 150);
    round_button(parent, CENTER_X - 95, 380, 112, COLOR_RED, LV_SYMBOL_CLOSE, hangup_cb);
    round_button(parent, CENTER_X + 95, 380, 112, WATCH_COLOR_GOOD, LV_SYMBOL_CALL, answer_cb);
}

static void create_talk(lv_obj_t *parent)
{
    s_peer[2] = peer_text(parent, 52);

    /* One fixed-width cell per character, so the digits do not jump sideways while counting. */
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_align(row, LV_ALIGN_TOP_MID, 0, 110);
    for (int i = 0; i < 6; i++) {
        s_digit[i] = lv_label_create(row);
        lv_obj_set_width(s_digit[i], i == 3 ? 24 : 52);
        lv_obj_set_style_text_align(s_digit[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(s_digit[i], watch_font(80), 0);
        lv_obj_set_style_text_color(s_digit[i], WATCH_COLOR_TEXT, 0);
        lv_label_set_text(s_digit[i], "");
    }
    s_note_label = text(parent, 20, WATCH_COLOR_ACCENT, 216);

    s_mute_btn = round_button(parent, CENTER_X - 110, 296, 88, WATCH_COLOR_SURFACE, LV_SYMBOL_AUDIO, mute_cb);
    round_button(parent, CENTER_X, 296, 88, WATCH_COLOR_SURFACE, LV_SYMBOL_KEYBOARD, keypad_cb);
    round_button(parent, CENTER_X + 110, 296, 88, WATCH_COLOR_SURFACE, LV_SYMBOL_VOLUME_MAX, volume_cb);
    round_button(parent, CENTER_X, HANGUP_Y, 100, COLOR_RED, LV_SYMBOL_CLOSE, hangup_cb);
}

static void create_keypad(lv_obj_t *parent)
{
    s_keypad_time = text(parent, 20, WATCH_COLOR_DIM, 27);
    s_tones_label = text(parent, 40, WATCH_COLOR_TEXT, 0);
    create_keys(parent, tone_cb, false);
    lv_obj_t *hide = round_button(parent, CENTER_X - BOTTOM_X, BOTTOM_Y, 68, WATCH_COLOR_SURFACE, "Hide", hide_cb);
    lv_obj_set_style_text_font(lv_obj_get_child(hide, 0), watch_font(20), 0);
    round_button(parent, CENTER_X, BOTTOM_Y, 82, COLOR_RED, LV_SYMBOL_CLOSE, hangup_cb);
    show_digits(s_tones_label, s_tones);
}

static void create_ended(lv_obj_t *parent)
{
    lv_obj_add_event_cb(parent, ended_cb, LV_EVENT_CLICKED, NULL);
    s_peer[3] = peer_text(parent, 150);
    s_ended_reason = text(parent, 28, WATCH_COLOR_DIM, 214);
    lv_obj_set_width(s_ended_reason, 330);
    s_ended_time = text(parent, 28, WATCH_COLOR_DIM, 300);
}

static void show_talk(const watch_sip_status_t *st)
{
    unsigned seconds = st->talk_ms / 1000;
    char time[16];
    snprintf(time, sizeof(time), "%03u:%02u", seconds / 60 % 1000, seconds % 60);
    if (lv_obj_has_flag(s_digit[0], LV_OBJ_FLAG_HIDDEN) != (time[0] == '0')) {
        lv_obj_set_flag(s_digit[0], LV_OBJ_FLAG_HIDDEN, time[0] == '0');
    }
    for (int i = 0; i < 6; i++) {
        const char one[2] = {time[i], 0};
        set_text(s_digit[i], one);
    }
    if (s_note[0] && lv_tick_elaps(s_note_at) >= NOTE_MS) {
        s_note[0] = 0;
    }
    set_text(s_note_label, s_note[0] ? s_note : st->muted ? "Muted" : "");
    if (lv_obj_has_state(s_mute_btn, LV_STATE_USER_1) != st->muted) {
        lv_obj_set_state(s_mute_btn, LV_STATE_USER_1, st->muted); /* only remembers what is drawn */
        lv_obj_set_style_bg_color(s_mute_btn, st->muted ? WATCH_COLOR_ACCENT : WATCH_COLOR_SURFACE, 0);
        lv_obj_set_style_text_color(s_mute_btn, st->muted ? lv_color_black() : WATCH_COLOR_TEXT, 0);
    }
}

static void show_short_time(lv_obj_t *label, uint32_t ms)
{
    char time[16];
    unsigned seconds = ms / 1000;
    snprintf(time, sizeof(time), "%02u:%02u", seconds / 60, seconds % 60);
    set_text(label, time);
}

static void show_peer(const char *peer)
{
    if (!peer[0]) {
        peer = "Unknown";
    }
    /* Not compared with the labels: a long name is cut off with dots in there. */
    if (strcmp(peer, s_peer_shown) != 0) {
        strlcpy(s_peer_shown, peer, sizeof(s_peer_shown));
        for (int i = 0; i < 4; i++) {
            lv_label_set_text(s_peer[i], s_peer_shown);
        }
    }
}

/* ---- Recents and contacts ---------------------------------------------- */

static void pick_cb(lv_event_t *e)
{
    take_number(lv_event_get_user_data(e));
    show_sub(VIEW_DIAL);
}

static void account_cb(lv_event_t *e)
{
    show_sub(VIEW_FORM);
}

static const char *enabled_words(void)
{
    return watch_sip_is_enabled() ? "Phone: on" : "Phone: off";
}

static void enable_cb(lv_event_t *e)
{
    watch_sip_set_enabled(!watch_sip_is_enabled());
    lv_label_set_text(lv_obj_get_child(lv_event_get_target(e), 0), enabled_words());
}

static lv_obj_t *row_text(lv_obj_t *row, const char *string, int width, lv_color_t color, lv_align_t align)
{
    lv_obj_t *label = lv_label_create(row);
    lv_obj_set_style_text_font(label, watch_font(20), 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_obj_set_style_text_align(label, align == LV_ALIGN_RIGHT_MID ? LV_TEXT_ALIGN_RIGHT : LV_TEXT_ALIGN_LEFT, 0);
    one_line(label, width, watch_font(20));
    lv_label_set_text(label, string);
    lv_obj_align(label, align, align == LV_ALIGN_RIGHT_MID ? -22 : 22, 0);
    return label;
}

static void list_row(lv_obj_t *page, const char *name, const char *detail, lv_event_cb_t cb, const char *data)
{
    lv_obj_t *row = lv_button_create(page);
    lv_obj_set_size(row, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X, 64);
    plain_button(row, WATCH_COLOR_SURFACE);
    lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, (void *)data);
    row_text(row, name, detail ? 160 : 310, WATCH_COLOR_TEXT, LV_ALIGN_LEFT_MID);
    if (detail) {
        row_text(row, detail, 140, WATCH_COLOR_DIM, LV_ALIGN_RIGHT_MID);
    }
}

static void list_line(lv_obj_t *page, const char *string, lv_color_t color)
{
    lv_obj_t *label = lv_label_create(page);
    lv_obj_set_style_text_font(label, watch_font(20), 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_label_set_text(label, string);
}

static void create_list(lv_obj_t *page)
{
    lv_obj_add_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(page, LV_DIR_VER);
    lv_obj_set_flex_flow(page, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(page, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(page, WATCH_SAFE_PAD_Y - 14, 0);
    lv_obj_set_style_pad_bottom(page, WATCH_SAFE_PAD_Y + 20, 0);
    lv_obj_set_style_pad_row(page, 10, 0);

    list_line(page, "Recent", WATCH_COLOR_ACCENT);
    for (int i = 0; i < MAX_RECENT && s_recent[i][0]; i++) {
        list_row(page, s_recent[i], NULL, pick_cb, s_recent[i]);
    }
    if (!s_recent[0][0]) {
        list_line(page, "No calls yet", WATCH_COLOR_DIM);
    }

    contacts_load();
    list_line(page, "Contacts", WATCH_COLOR_ACCENT);
    for (int i = 0; i < s_contact_count; i++) {
        list_row(page, s_contacts[i].name, s_contacts[i].number, pick_cb, s_contacts[i].number);
    }
    if (s_contact_count == 0) {
        list_line(page, board_sd_mounted() ? "None in contacts.txt" : "No SD card", WATCH_COLOR_DIM);
    }

    list_row(page, "Account...", NULL, account_cb, NULL);
    list_row(page, enabled_words(), NULL, enable_cb, NULL);
}

/* ---- Account form ------------------------------------------------------ */

#define KEYBOARD_H 236

static void save_cb(lv_event_t *e)
{
    static const char *const missing[] = {"Type the server", "Type the user", "Type the password"};
    for (int i = 0; i < 3; i++) {
        if (!lv_textarea_get_text(s_field[i])[0]) {
            lv_label_set_text(s_form_hint, missing[i]);
            lv_obj_set_style_text_color(s_form_hint, COLOR_RED, 0);
            lv_keyboard_set_textarea(s_keyboard, s_field[i]);
            return;
        }
    }
    watch_sip_set_account(lv_textarea_get_text(s_field[0]), lv_textarea_get_text(s_field[1]),
                          lv_textarea_get_text(s_field[2]));
    watch_sip_set_enabled(true);
    show_sub(VIEW_DIAL);
}

/* A tap on a field types in it. The OK and Enter keys go to the next field and save after the last one. */
static void field_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        lv_keyboard_set_textarea(s_keyboard, s_field[i]);
    } else if (i < 2) {
        lv_keyboard_set_textarea(s_keyboard, s_field[i + 1]);
    } else {
        save_cb(e);
    }
}

static void form_cancel_cb(lv_event_t *e)
{
    show_sub(VIEW_DIAL);
}

static void create_form(lv_obj_t *page)
{
    static const char *const names[] = {"Server", "User", "Password"};
    static const char *const hints[] = {"host or host:port", "user", "password"};
    char saved[2][64] = {"", ""};
    watch_sip_get_account(saved[0], sizeof(saved[0]), saved[1], sizeof(saved[1]));

    s_form_hint = text(page, 14, WATCH_COLOR_DIM, 26);
    lv_label_set_text(s_form_hint, "or put sip.txt on the SD card");

    for (int i = 0; i < 3; i++) {
        int y = 50 + i * 52;
        lv_obj_t *name = lv_label_create(page);
        lv_label_set_text(name, names[i]);
        lv_obj_set_style_text_font(name, watch_font(20), 0);
        lv_obj_set_style_text_color(name, WATCH_COLOR_DIM, 0);
        lv_obj_set_pos(name, 32, y + 12);

        lv_obj_t *field = s_field[i] = lv_textarea_create(page);
        lv_textarea_set_one_line(field, true);
        lv_textarea_set_max_length(field, 63);
        lv_textarea_set_placeholder_text(field, hints[i]);
        lv_textarea_set_text(field, i < 2 ? saved[i] : "");
        lv_obj_set_style_text_font(field, watch_font(20), 0);
        lv_obj_set_style_pad_ver(field, 10, 0);
        lv_obj_set_style_border_color(field, WATCH_COLOR_ACCENT, LV_STATE_FOCUSED);
        lv_obj_set_style_border_width(field, 3, LV_STATE_FOCUSED);
        lv_obj_set_size(field, 240, 46);
        lv_obj_set_pos(field, 138, y);
        lv_obj_add_event_cb(field, field_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_add_event_cb(field, field_cb, LV_EVENT_READY, (void *)(intptr_t)i);
    }

    lv_obj_t *save = lv_button_create(page);
    lv_obj_set_size(save, 180, 50);
    lv_obj_align(save, LV_ALIGN_TOP_MID, 0, 208);
    plain_button(save, WATCH_COLOR_ACCENT);
    lv_obj_set_style_text_color(save, lv_color_black(), 0);
    lv_obj_add_event_cb(save, save_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = lv_label_create(save);
    lv_obj_set_style_text_font(label, watch_font(20), 0);
    lv_label_set_text(label, "Save");
    lv_obj_center(label);

    s_keyboard = lv_keyboard_create(page);
    lv_obj_set_height(s_keyboard, KEYBOARD_H);
    lv_obj_set_style_pad_bottom(s_keyboard, 18, 0); /* lifts the last row out of the round corners */
    lv_obj_remove_flag(s_keyboard, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_keyboard, form_cancel_cb, LV_EVENT_CANCEL, NULL);
    lv_keyboard_set_textarea(s_keyboard, s_field[!saved[0][0] ? 0 : !saved[1][0] ? 1 : 2]);
}

/* ---- Choosing the view ------------------------------------------------- */

static void show_view(int view)
{
    s_view = view;
    s_view_since = lv_tick_get();
    /* The list and the form are thrown away when left. One of their own buttons may be asking, so not now. */
    for (int i = VIEW_LIST; i <= VIEW_FORM; i++) {
        if (i != view && s_views[i]) {
            lv_obj_add_flag(s_views[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_delete_async(s_views[i]);
            s_views[i] = NULL;
        }
    }
    if ((view == VIEW_LIST || view == VIEW_FORM) && !s_views[view]) {
        s_views[view] = layer();
        if (view == VIEW_LIST) {
            create_list(s_views[view]);
        } else {
            create_form(s_views[view]);
        }
    }
    for (int i = 0; i < VIEW_COUNT; i++) {
        if (s_views[i]) {
            lv_obj_set_flag(s_views[i], LV_OBJ_FLAG_HIDDEN, i != view);
        }
    }
}

/* Asks the service how things stand and draws what changed. */
static void refresh(void)
{
    watch_sip_status_t st;
    watch_sip_get_status(&st);

    if (st.call != WATCH_CALL_ENDED) {
        s_dismissed = false;
    }
    if (st.call != WATCH_CALL_ACTIVE) {
        s_keypad_open = false;
        s_note[0] = 0;
        if (s_tones[0]) {
            s_tones[0] = 0;
            show_digits(s_tones_label, s_tones);
        }
    }

    int view = VIEW_DIAL;
    switch (st.call) {
    case WATCH_CALL_IDLE:
        view = s_sub;
        break;
    case WATCH_CALL_DIALING:
    case WATCH_CALL_RINGING:
        view = VIEW_OUTGOING;
        break;
    case WATCH_CALL_INCOMING:
        view = VIEW_INCOMING;
        break;
    case WATCH_CALL_ACTIVE:
        view = s_keypad_open ? VIEW_KEYPAD : VIEW_TALK;
        break;
    case WATCH_CALL_ENDED:
        view = s_dismissed ? s_sub : VIEW_ENDED;
        break;
    }
    if (view != s_sub) {
        s_sub = VIEW_DIAL; /* a call closes the list and the form */
    }
    if (st.call != WATCH_CALL_IDLE) {
        show_peer(st.peer);
        if (!st.outgoing && st.call != WATCH_CALL_ENDED) {
            recent_add(st.peer);
        }
    }
    if (view != s_view) {
        show_view(view);
    }

    switch (view) {
    case VIEW_DIAL:
        show_status(&st);
        break;
    case VIEW_OUTGOING:
        set_text(s_out_state, st.call == WATCH_CALL_RINGING ? "Ringing..." : "Calling...");
        break;
    case VIEW_TALK:
        show_talk(&st);
        break;
    case VIEW_KEYPAD:
        show_short_time(s_keypad_time, st.talk_ms);
        break;
    case VIEW_ENDED:
        set_text(s_ended_reason, st.reason[0] ? st.reason : "Call ended");
        if (st.talk_ms > 0) {
            show_short_time(s_ended_time, st.talk_ms);
        } else {
            set_text(s_ended_time, "");
        }
        break;
    }

    /* Keep the screen lit during a call. Once a second and never on a dark screen: power.c takes recent
       activity there for a touch and would light it again. */
    bool in_call = st.call != WATCH_CALL_IDLE && st.call != WATCH_CALL_ENDED;
    if (in_call && watch_screen_is_on() && lv_tick_elaps(s_awake_at) >= 1000) {
        s_awake_at = lv_tick_get();
        lv_display_trigger_activity(NULL);
    }
}

static void timer_cb(lv_timer_t *timer)
{
    refresh();
}

/* ---- The app ----------------------------------------------------------- */

static void create(lv_obj_t *screen)
{
    s_screen = screen;
    s_view = -1;
    s_sub = VIEW_DIAL;
    s_dismissed = s_keypad_open = false;
    s_error[0] = s_note[0] = s_tones[0] = s_peer_shown[0] = 0;
    s_awake_at = lv_tick_get();
    recent_load();

    for (int i = 0; i < VIEW_LIST; i++) {
        s_views[i] = layer();
    }
    create_dial(s_views[VIEW_DIAL]);
    create_outgoing(s_views[VIEW_OUTGOING]);
    create_incoming(s_views[VIEW_INCOMING]);
    create_talk(s_views[VIEW_TALK]);
    create_keypad(s_views[VIEW_KEYPAD]);
    create_ended(s_views[VIEW_ENDED]);

    refresh(); /* a call may already be ringing or running */
    s_timer = lv_timer_create(timer_cb, POLL_MS, NULL);
}

/* Leaves a running call alone. */
static void destroy(void)
{
    lv_timer_delete(s_timer);
    s_timer = NULL;
    s_screen = NULL;
    memset(s_views, 0, sizeof(s_views));
    memset(s_peer, 0, sizeof(s_peer));
    memset(s_digit, 0, sizeof(s_digit));
    memset(s_field, 0, sizeof(s_field));
    s_status = s_number_label = NULL;
    s_out_state = s_ended_reason = s_ended_time = NULL;
    s_note_label = s_mute_btn = s_keypad_time = s_tones_label = NULL;
    s_keyboard = s_form_hint = NULL;
    contacts_free();
}

static void pause(void)
{
    lv_timer_pause(s_timer);
}

static void resume(void)
{
    refresh();
    lv_timer_resume(s_timer);
}

/* A swipe right or a button press steps back from the list, the form and the keypad of a call. */
static bool on_gesture(lv_dir_t dir)
{
    if (dir != LV_DIR_RIGHT) {
        return false;
    }
    if (s_view == VIEW_LIST || s_view == VIEW_FORM) {
        show_sub(VIEW_DIAL);
        return true;
    }
    if (s_view == VIEW_KEYPAD) {
        show_keypad(false);
        return true;
    }
    return false;
}

static bool on_button(board_button_t button)
{
    return on_gesture(LV_DIR_RIGHT);
}

const watch_app_t phone_app = {
    .id = "phone",
    .name = "Phone",
    .icon = LV_SYMBOL_CALL,
    .create = create,
    .destroy = destroy,
    .pause = pause,
    .resume = resume,
    .on_gesture = on_gesture,
    .on_button = on_button,
};
