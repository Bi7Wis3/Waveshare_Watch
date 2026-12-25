/*
 * The link to the phone app Gadgetbridge, which talks to the watch as if it were a Bangle.js: lines of text
 * over the Nordic serial service. The phone sends
 *     \x10setTime(1700000000);E.setTimeZone(1.0);...\n      the clock
 *     \x10GB({"t":"notify","id":1,"src":"Mail","title":"..","body":".."})\n
 * and the watch answers with JSON lines such as {"t":"status","bat":80,"chg":0}.
 *
 * Lines arrive on the Bluetooth task in pieces of any size. What the watch has to say is sent from a task of
 * its own, once a second at most.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "bt_link.h"
#include "watch_core.h"

static const char *TAG = "link";

#define LINK_LINE_MAX 1536
#define STATUS_EVERY_MS (5 * 60 * 1000)
#define HELLO_AFTER_MS 2000

static char s_line[LINK_LINE_MAX];
static size_t s_len;
static bool s_overflow;
static volatile bool s_ready;
static volatile int64_t s_ready_at;
static volatile bool s_said_hello;
static volatile bool s_gps_told; /* what the phone was last told about wanting positions */
static volatile int64_t s_last_rx;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* ---- Reading a message -------------------------------------------------- */

/* The value of "key" in a JSON object, without interpreting the rest: NULL when it is not there. */
static const char *field(const char *json, const char *key)
{
    char pattern[24];
    snprintf(pattern, sizeof(pattern), "\"%s\":", key);
    const char *at = strstr(json, pattern);
    return at ? at + strlen(pattern) : NULL;
}

static bool field_num(const char *json, const char *key, double *out)
{
    const char *v = field(json, key);
    if (!v) {
        return false;
    }
    char *end;
    const double n = strtod(v, &end);
    if (end == v) {
        return false;
    }
    *out = n;
    return true;
}

/* Copies a string value, undoing the simple escapes; other characters than plain ASCII become '?'. */
static bool field_str(const char *json, const char *key, char *out, size_t out_len)
{
    const char *v = field(json, key);
    out[0] = 0;
    if (!v || *v != '"') {
        return false;
    }
    size_t n = 0;
    for (v++; *v && *v != '"' && n + 1 < out_len; v++) {
        char c = *v;
        if (c == '\\' && v[1]) {
            v++;
            c = *v == 'n' ? ' ' : *v == 't' ? ' ' : *v;
            if (*v == 'u' || *v == 'x') { /* \u00e9, \xe9: no such letters in the watch's fonts */
                v += *v == 'u' ? 4 : 2;
                c = '?';
            }
        }
        out[n++] = (unsigned char)c < 0x20 || (unsigned char)c > 0x7E ? '?' : c;
    }
    out[n] = 0;
    return true;
}

static void show(const char *icon, const char *title, const char *text, bool buzz)
{
    if (board_lvgl_lock(200)) {
        watch_screen_on();
        watch_alert_show(icon, title, text);
        board_lvgl_unlock();
    }
    if (buzz) {
        board_vibrate(true);
        vTaskDelay(pdMS_TO_TICKS(150));
        board_vibrate(false);
    }
}

static void on_message(const char *json)
{
    char type[16], title[48], body[160];
    if (!field_str(json, "t", type, sizeof(type))) {
        return;
    }
    if (!strcmp(type, "notify")) {
        char src[32];
        field_str(json, "src", src, sizeof(src));
        if (!field_str(json, "title", title, sizeof(title)) || !title[0]) {
            field_str(json, "sender", title, sizeof(title));
        }
        field_str(json, "body", body, sizeof(body));
        if (!title[0]) {
            strlcpy(title, src[0] ? src : "Message", sizeof(title));
        }
        show(LV_SYMBOL_BELL, title, body, true);
    } else if (!strcmp(type, "call")) {
        char cmd[16], name[48];
        field_str(json, "cmd", cmd, sizeof(cmd));
        if (!strcmp(cmd, "incoming")) {
            if (!field_str(json, "name", name, sizeof(name)) || !name[0]) {
                field_str(json, "number", name, sizeof(name));
            }
            show(LV_SYMBOL_CALL, "Phone is ringing", name, true);
        } else if (!strcmp(cmd, "end") || !strcmp(cmd, "start") || !strcmp(cmd, "reject")) {
            if (board_lvgl_lock(200)) {
                watch_alert_dismiss();
                board_lvgl_unlock();
            }
        }
    } else if (!strcmp(type, "find")) {
        const char *n = field(json, "n");
        if (n && !strncmp(n, "true", 4)) {
            show(LV_SYMBOL_BELL, "Here I am", "The phone is looking for the watch", true);
        }
    } else if (!strcmp(type, "is_gps_active")) {
        bt_serial_send(s_gps_told ? "{\"t\":\"gps_power\",\"status\":true}\r\n"
                                  : "{\"t\":\"gps_power\",\"status\":false}\r\n");
    } else if (!strcmp(type, "gps")) {
        double lat, lon, alt = 0, speed = 0, course = 0, time = 0, sats = 0, hdop = 0;
        /* Without a height the fix is of no use to a flight: a height of 0 would spoil the takeoff level. */
        if (field_num(json, "lat", &lat) && field_num(json, "lon", &lon) && field_num(json, "alt", &alt)) {
            field_num(json, "speed", &speed);
            field_num(json, "course", &course);
            field_num(json, "time", &time);
            field_num(json, "satellites", &sats);
            field_num(json, "hdop", &hdop);
            watch_gps_fix_t fix = {
                .valid = true, .lat = lat, .lon = lon, .alt_m = alt, .speed_kmh = speed, .course_deg = course,
                .accuracy_m = hdop, .satellites = sats, .time_ms = time,
            };
            watch_gps_feed(&fix);
        }
    }
}

static void on_line(char *line)
{
    while (*line == '\x10' || *line == '\x03' || *line == ' ' || *line == '\r') {
        line++;
    }
    if (!strncmp(line, "GB(", 3)) {
        on_message(line + 3);
    } else if (!strncmp(line, "setTime(", 8)) {
        const long long t = atoll(line + 8);
        if (t > 1600000000LL && t < 4102444800LL) {
            time_service_set((time_t)t);
            ESP_LOGI(TAG, "time set by the phone");
        }
    }
}

void phone_link_rx(const uint8_t *data, size_t len)
{
    s_last_rx = now_ms();
    for (size_t i = 0; i < len; i++) {
        const char c = data[i];
        if (c == '\n') {
            if (!s_overflow) {
                s_line[s_len] = 0;
                on_line(s_line);
            }
            s_len = 0;
            s_overflow = false;
        } else if (s_len + 1 < sizeof(s_line)) {
            s_line[s_len++] = c;
        } else {
            s_overflow = true; /* too long to be of use: wait for its end */
        }
    }
}

void phone_link_ready(bool ready)
{
    s_len = 0;
    s_overflow = false;
    s_said_hello = false;
    s_gps_told = false;
    s_ready_at = now_ms();
    s_ready = ready;
    ESP_LOGI(TAG, "%s", ready ? "the phone app listens" : "the phone app is gone");
}

bool watch_phone_linked(void)
{
    return s_ready;
}

/* ---- What the watch says ------------------------------------------------ */

static void send_status(void)
{
    const board_power_status_t *power = watch_power_status();
    char text[64];
    snprintf(text, sizeof(text), "{\"t\":\"status\",\"bat\":%d,\"chg\":%d}\r\n",
             power->percent < 0 ? 0 : power->percent, power->charging ? 1 : 0);
    bt_serial_send(text);
}

static void link_task(void *arg)
{
    int64_t status_at = 0;
    bool charging = false;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (!s_ready) {
            continue;
        }
        const int64_t now = now_ms();
        if (!s_said_hello) {
            if (now - s_ready_at < HELLO_AFTER_MS) {
                continue;
            }
            s_said_hello = true;
            bt_serial_send("{\"t\":\"ver\",\"fw\":\"esp-watch\",\"hw\":\"ESP32-S3\"}\r\n");
            send_status();
            status_at = now;
        }
        const bool chg = watch_power_status()->charging;
        if (now - status_at > STATUS_EVERY_MS || chg != charging) {
            charging = chg;
            status_at = now;
            send_status();
        }
        const bool want = watch_gps_wanted();
        if (want != s_gps_told) {
            if (bt_serial_send(want ? "{\"t\":\"gps_power\",\"status\":true}\r\n"
                                    : "{\"t\":\"gps_power\",\"status\":false}\r\n")) {
                s_gps_told = want;
            }
        }
    }
}

void watch_phone_link_init(void)
{
    xTaskCreate(link_task, "phone_link", 4096, NULL, 4, NULL);
}
