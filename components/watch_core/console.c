/*
 * Command console over the USB cable. Used by tools/watch.py to set the time and take screenshots,
 * and by hand (idf.py monitor) for diagnostics. Type "help" for the list.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "esp_console.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "mbedtls/base64.h"
#include "sip_service.h"
#include "watch_core.h"

static int cmd_time(int argc, char **argv)
{
    if (argc > 1) {
        time_service_set((time_t)strtoll(argv[1], NULL, 10));
    }
    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    char text[40];
    strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S %Z", &local);
    printf("time %lld %s\n", (long long)now, text);
    return 0;
}

static int cmd_tz(int argc, char **argv)
{
    if (argc > 1) {
        time_service_set_tz(argv[1]);
    }
    printf("tz %s\n", getenv("TZ"));
    return 0;
}

/* Sends the current screen between "#SHOT w h" and "#SHOT_END", one line per row: the row number, a space and
   the row's RGB565 pixels in base64. Each row is flushed on its own because the USB link drops bytes when
   it is flooded; the row numbers let the receiver notice and ask again. */
static int cmd_shot(int argc, char **argv)
{
    board_lvgl_lock(0);
    /* An alert covers the whole screen from the top layer, which is not part of the app's screen. */
    lv_obj_t *shown = watch_alert_active() ? lv_layer_top() : lv_screen_active();
    lv_draw_buf_t *snap = lv_snapshot_take(shown, LV_COLOR_FORMAT_RGB565);
    board_lvgl_unlock();
    if (!snap) {
        printf("#SHOT_FAILED\n");
        return 1;
    }
    const uint32_t w = snap->header.w, h = snap->header.h, stride = snap->header.stride;
    const size_t line_len = 4 * ((w * 2 + 2) / 3) + 1;
    unsigned char *line = malloc(line_len);
    if (line) {
        printf("#SHOT %u %u\n", (unsigned)w, (unsigned)h);
        for (uint32_t y = 0; y < h; y++) {
            size_t out = 0;
            mbedtls_base64_encode(line, line_len, &out, snap->data + y * stride, w * 2);
            printf("%u ", (unsigned)y);
            fwrite(line, 1, out, stdout);
            fputc('\n', stdout);
            fflush(stdout);
            fsync(fileno(stdout));
        }
        printf("#SHOT_END\n");
        free(line);
    }
    board_lvgl_lock(0);
    lv_draw_buf_destroy(snap);
    board_lvgl_unlock();
    return 0;
}

static int cmd_app(int argc, char **argv)
{
    board_lvgl_lock(0);
    if (argc > 1) {
        if (!app_manager_launch(argv[1])) {
            printf("no such app\n");
        }
    }
    for (size_t i = 0; i < app_manager_count(); i++) {
        const watch_app_t *app = app_manager_get(i);
        printf("%c %s (%s)\n", app == app_manager_current() ? '*' : ' ', app->id, app->name);
    }
    board_lvgl_unlock();
    return 0;
}

static int cmd_swipe(int argc, char **argv)
{
    lv_dir_t dir = LV_DIR_NONE;
    if (argc > 1) {
        dir = !strcmp(argv[1], "left") ? LV_DIR_LEFT : !strcmp(argv[1], "right") ? LV_DIR_RIGHT
            : !strcmp(argv[1], "up") ? LV_DIR_TOP : !strcmp(argv[1], "down") ? LV_DIR_BOTTOM : LV_DIR_NONE;
    }
    if (dir == LV_DIR_NONE) {
        printf("usage: swipe left|right|up|down [edge]\n");
        return 1;
    }
    board_lvgl_lock(0);
    bool used = app_manager_gesture_at(dir, argc > 2 && !strcmp(argv[2], "edge"));
    board_lvgl_unlock();
    printf("swipe %s\n", used ? "handled" : "ignored");
    return 0;
}

static int cmd_theme(int argc, char **argv)
{
    board_lvgl_lock(0);
    if (argc > 1) {
        watch_theme_set(atoi(argv[1]));
    }
    if (argc > 2) {
        watch_bg_set(atoi(argv[2]));
    }
    if (argc > 1) {
        app_manager_reload();
    }
    board_lvgl_unlock();
    printf("theme %d %s, background %d %s\n", watch_theme_get(), watch_theme_name(watch_theme_get()), watch_bg_get(),
           watch_bg_name(watch_bg_get()));
    return 0;
}

/* Clicks whatever is under the point, as a finger would. */
static int cmd_tap(int argc, char **argv)
{
    if (argc < 3) {
        printf("usage: tap <x> <y> [long]\n");
        return 1;
    }
    lv_point_t point = {atoi(argv[1]), atoi(argv[2])};
    board_lvgl_lock(0);
    lv_obj_t *obj = lv_indev_search_obj(watch_alert_active() ? lv_layer_top() : lv_screen_active(), &point);
    if (obj) {
        lv_display_trigger_activity(NULL);
        if (argc > 3 && !strcmp(argv[3], "long")) {
            lv_obj_send_event(obj, LV_EVENT_LONG_PRESSED, NULL);
        } else {
            lv_obj_send_event(obj, LV_EVENT_SHORT_CLICKED, NULL);
            lv_obj_send_event(obj, LV_EVENT_CLICKED, NULL);
        }
    }
    board_lvgl_unlock();
    printf("tap %s\n", obj ? "handled" : "ignored");
    return 0;
}

static int cmd_button(int argc, char **argv)
{
    if (argc < 2 || (strcmp(argv[1], "boot") && strcmp(argv[1], "pwr"))) {
        printf("usage: button boot|pwr\n");
        return 1;
    }
    board_lvgl_lock(0);
    watch_power_button(!strcmp(argv[1], "boot") ? BOARD_BUTTON_BOOT : BOARD_BUTTON_PWR);
    board_lvgl_unlock();
    return 0;
}

static int cmd_screen(int argc, char **argv)
{
    board_lvgl_lock(0);
    if (argc > 1 && !strcmp(argv[1], "on")) {
        watch_screen_on();
    } else if (argc > 1 && !strcmp(argv[1], "off")) {
        watch_screen_off();
    } else if (argc > 2 && !strcmp(argv[1], "timeout")) {
        watch_screen_timeout_set(atoi(argv[2]), true);
    } else if (argc > 2 && !strcmp(argv[1], "brightness")) {
        watch_brightness_set(atoi(argv[2]), true);
    }
    printf("screen %s, brightness %d, timeout %d s\n", watch_screen_is_on() ? "on" : "off",
           watch_brightness_get(), watch_screen_timeout_get());
    board_lvgl_unlock();
    return 0;
}

/* Memory and tasks: what is free now, the least that was ever free, and what every task uses. */
static int cmd_mem(int argc, char **argv)
{
    static const struct { const char *name; uint32_t caps; } HEAPS[] = {
        {"internal", MALLOC_CAP_INTERNAL}, {"external", MALLOC_CAP_SPIRAM},
    };
    for (size_t i = 0; i < sizeof(HEAPS) / sizeof(HEAPS[0]); i++) {
        printf("%s: %u free, %u at the lowest, largest block %u, of %u\n", HEAPS[i].name,
               (unsigned)heap_caps_get_free_size(HEAPS[i].caps), (unsigned)heap_caps_get_minimum_free_size(HEAPS[i].caps),
               (unsigned)heap_caps_get_largest_free_block(HEAPS[i].caps), (unsigned)heap_caps_get_total_size(HEAPS[i].caps));
    }
    static uint32_t last_total;
    static struct { TaskHandle_t task; uint32_t ticks; } last[48];
    UBaseType_t count = uxTaskGetNumberOfTasks();
    TaskStatus_t *tasks = malloc(count * sizeof(TaskStatus_t));
    if (!tasks) {
        return 1;
    }
    uint32_t total = 0;
    count = uxTaskGetSystemState(tasks, count, &total);
    const uint32_t span = total - last_total;
    printf("%-16s %4s %5s %10s %6s\n", "task", "prio", "core", "stack free", "cpu %");
    for (UBaseType_t i = 0; i < count; i++) {
        uint32_t before = 0;
        for (size_t k = 0; k < sizeof(last) / sizeof(last[0]); k++) {
            if (last[k].task == tasks[i].xHandle) {
                before = last[k].ticks;
            }
        }
        /* The share of one core since the last "mem"; the first call counts from boot. */
        const float cpu = span ? 100.0f * (tasks[i].ulRunTimeCounter - before) / span : 0;
        const BaseType_t core = xTaskGetCoreID(tasks[i].xHandle);
        printf("%-16s %4u %5s %10u %6.1f%s\n", tasks[i].pcTaskName, (unsigned)tasks[i].uxCurrentPriority,
               core == 0 ? "0" : core == 1 ? "1" : "any", (unsigned)tasks[i].usStackHighWaterMark, cpu,
               tasks[i].usStackHighWaterMark < 512 ? "  LOW STACK" : "");
    }
    for (size_t k = 0; k < sizeof(last) / sizeof(last[0]); k++) {
        last[k].task = k < count ? tasks[k].xHandle : NULL;
        last[k].ticks = k < count ? tasks[k].ulRunTimeCounter : 0;
    }
    last_total = total;
    printf("%u tasks\n", (unsigned)count);
    free(tasks);
    return 0;
}

static int cmd_info(int argc, char **argv)
{
    board_power_status_t p;
    board_power_get_status(&p);
    printf("battery: present=%d percent=%d millivolts=%d charging=%d usb=%d\n", p.battery_present, p.percent,
           p.millivolts, p.charging, p.usb_power);
    int x, y;
    uint32_t presses = board_touch_stats(&x, &y);
    printf("touch: %s, %u presses since boot, last at %d,%d\n", board_touch_name(), (unsigned)presses, x, y);
    printf("buttons: boot=%d pwr=%d\n", board_button_pressed(BOARD_BUTTON_BOOT),
           board_button_pressed(BOARD_BUTTON_PWR));
    uint8_t found[32];
    int n = board_i2c_scan(found, sizeof(found));
    printf("i2c:");
    for (int i = 0; i < n; i++) {
        printf(" 0x%02x", found[i]);
    }
    const watch_sleep_stats_t *sleep = watch_sleep_stats();
    static const char *const wakes[] = {"timer", "touch", "button"};
    printf("\nsleep: %u times, %u ms in total, last woken by %s", (unsigned)sleep->count,
           (unsigned)sleep->total_ms, sleep->count ? wakes[sleep->last_wake] : "-");
    printf("\nheap: internal %u free, external %u free\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return 0;
}

static int cmd_timer(int argc, char **argv)
{
    board_lvgl_lock(0);
    if (argc > 1) {
        watch_timer_cancel();
        watch_alert_dismiss();
        if (strcmp(argv[1], "cancel")) {
            watch_timer_set_length(atoi(argv[1]));
            watch_timer_start();
        }
    }
    printf("timer state %d, %lld ms left, alert %s\n", watch_timer_state(), (long long)watch_timer_remaining_ms(),
           watch_alert_active() ? "showing" : "none");
    board_lvgl_unlock();
    return 0;
}

static int cmd_alarm(int argc, char **argv)
{
    board_lvgl_lock(0);
    if (argc > 3) {
        int index = atoi(argv[1]);
        if (index >= 0 && index < WATCH_ALARM_COUNT) {
            const watch_alarm_t alarm = {.hour = atoi(argv[2]) % 24, .minute = atoi(argv[3]) % 60, .days = 0x7F,
                                         .enabled = argc < 5};
            watch_alarm_set(index, &alarm);
        }
    }
    for (int i = 0; i < WATCH_ALARM_COUNT; i++) {
        watch_alarm_t a = watch_alarm_get(i);
        printf("alarm %d: %02u:%02u days 0x%02x %s\n", i, a.hour, a.minute, a.days, a.enabled ? "on" : "off");
    }
    int64_t due = watch_alerts_next_due_ms();
    printf("next due in %lld s\n", due == INT64_MAX ? -1LL : (long long)(due / 1000));
    board_lvgl_unlock();
    return 0;
}

static int cmd_rec(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "start")) {
        esp_err_t err = watch_recorder_start();
        printf(err == ESP_OK ? "recording\n" : err == ESP_ERR_NOT_FOUND ? "no SD card\n" : "start failed\n");
    } else if (argc > 1 && !strcmp(argv[1], "stop")) {
        watch_recorder_stop();
    }
    printf("recorder %s, %u ms, level %d, last %s\n",
           watch_recorder_state() == WATCH_REC_RECORDING ? "recording" : "idle",
           (unsigned)watch_recorder_elapsed_ms(), watch_recorder_level(),
           watch_recorder_last_file() ? watch_recorder_last_file() : "-");
    return 0;
}

static int cmd_play(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "stop")) {
        watch_player_stop();
    } else if (argc > 1) {
        char path[300];
        if (argv[1][0] == '/') {
            snprintf(path, sizeof(path), "%s", argv[1]);
        } else {
            snprintf(path, sizeof(path), "%s/%s", BOARD_SD_MOUNT, argv[1]);
        }
        if (watch_player_play(path) != ESP_OK) {
            printf("play failed\n");
            return 1;
        }
    } else if (watch_player_state() == WATCH_PLAY_IDLE) {
        /* No argument and nothing playing: play the most recent recording. */
        char names[1][WATCH_REC_NAME_MAX];
        if (watch_recordings_list(names, 1) < 1) {
            printf("no recordings\n");
            return 1;
        }
        char path[300];
        snprintf(path, sizeof(path), "%s/%s", BOARD_SD_MOUNT, names[0]);
        watch_player_play(path);
    } /* else: already playing, just report status below */
    printf("player %s, %u/%u ms, level %d\n", watch_player_state() == WATCH_PLAY_PLAYING ? "playing" : "idle",
           (unsigned)watch_player_elapsed_ms(), (unsigned)watch_player_total_ms(), watch_player_level());
    return 0;
}

static int cmd_sd(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "unmount")) {
        board_sd_unmount();
    } else if (board_sd_mount() != ESP_OK) {
        printf("no card (mount failed)\n");
        return 1;
    } else if (argc > 1 && !strcmp(argv[1], "clean")) {
        printf("removed %d empty WAV file(s)\n", watch_recorder_cleanup());
        return 0;
    }
    if (board_sd_mounted()) {
        uint64_t total = 0, freeb = 0;
        board_sd_info(&total, &freeb);
        printf("card mounted at /sdcard: %lluMB total, %lluMB free\n", total >> 20, freeb >> 20);
    } else {
        printf("card not mounted\n");
    }
    return 0;
}

static int cmd_mic(int argc, char **argv)
{
    /* Optional mic mask: 1=MIC1 2=MIC2 4=MIC3 8=MIC4 (bits may be OR'd, e.g. 3 = MIC1+MIC2). */
    if (argc > 1) {
        board_audio_mic_select((uint8_t)strtol(argv[1], NULL, 0));
    }
    board_audio_mic_stop();
    if (board_audio_mic_start(16000, 2) != ESP_OK) { /* stereo: two mic slots */
        printf("mic start failed\n");
        return 1;
    }
    static int16_t buf[512];
    int lmin = 32767, lmax = -32768, rmin = 32767, rmax = -32768;
    for (int c = 0; c < 24; c++) {
        if (board_audio_mic_read(buf, sizeof(buf)) != ESP_OK) {
            break;
        }
        for (int i = 0; i < 512; i += 2) {
            int l = buf[i], r = buf[i + 1];
            if (l < lmin) lmin = l;
            if (l > lmax) lmax = l;
            if (r < rmin) rmin = r;
            if (r > rmax) rmax = r;
        }
    }
    board_audio_mic_stop();
    printf("mic L[%d..%d] pk=%d   R[%d..%d] pk=%d\n", lmin, lmax, lmax - lmin, rmin, rmax, rmax - rmin);
    return 0;
}

static int cmd_imu(int argc, char **argv)
{
    board_imu_data_t d = {0};
    if (!board_imu_present() || board_imu_read(&d) != ESP_OK) {
        printf("motion sensor not available\n");
        return 1;
    }
    printf("accel g: % .3f % .3f % .3f\n", d.accel_g[0], d.accel_g[1], d.accel_g[2]);
    printf("gyro dps: % .2f % .2f % .2f\n", d.gyro_dps[0], d.gyro_dps[1], d.gyro_dps[2]);
    printf("temp: %.1f C   raw steps: %u   steps today: %u\n", d.temp_c, (unsigned)board_imu_steps(),
           (unsigned)watch_steps_today());
    return 0;
}

/* Plays a tone for two seconds, then silence for one, while listening: the microphone should hear the tone. */
static int cmd_duplex(int argc, char **argv)
{
    if (board_audio_duplex_start() != ESP_OK) {
        printf("duplex start failed\n");
        return 1;
    }
    static int16_t out[320], in[320];
    int peak[2] = {0, 0};
    uint32_t phase = 0;
    for (int chunk = 0; chunk < 150; chunk++) {
        bool tone = chunk < 100;
        for (int i = 0; i < 320; i++) {
            /* A 500 Hz square wave, soft: 32 samples per period at 16 kHz. */
            out[i] = tone ? ((phase++ / 16) % 2 ? 3000 : -3000) : 0;
        }
        if (board_audio_duplex_write(out, 320) != ESP_OK || board_audio_duplex_read(in, 320) != ESP_OK) {
            printf("duplex read/write failed\n");
            break;
        }
        if (chunk >= 10 && (chunk < 95 || chunk >= 115)) { /* skip the start and the change-over */
            for (int i = 0; i < 320; i++) {
                int v = in[i] < 0 ? -in[i] : in[i];
                if (v > peak[tone ? 0 : 1]) {
                    peak[tone ? 0 : 1] = v;
                }
            }
        }
    }
    board_audio_duplex_stop();
    printf("duplex mic peak with tone %d, in silence %d\n", peak[0], peak[1]);
    return 0;
}

static int cmd_wifi(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "set")) {
        watch_wifi_set_credentials(argv[2], argc > 3 ? argv[3] : "");
        watch_wifi_set_enabled(true);
    } else if (argc >= 2 && !strcmp(argv[1], "on")) {
        watch_wifi_set_enabled(true);
    } else if (argc >= 2 && !strcmp(argv[1], "off")) {
        watch_wifi_set_enabled(false);
    } else if (argc >= 2 && !strcmp(argv[1], "scan")) {
        watch_wifi_ap_t aps[16];
        int n = watch_wifi_scan(aps, 16);
        for (int i = 0; i < n; i++) {
            printf("  %-32s %4d dBm %s\n", aps[i].ssid, aps[i].rssi, aps[i].open ? "open" : "locked");
        }
        printf("%d networks\n", n);
        return 0;
    }
    watch_wifi_status_t st;
    watch_wifi_get_status(&st);
    static const char *const words[] = {"off", "idle", "connecting", "connected", "failed"};
    printf("wifi %s ssid=\"%s\" ip=%s rssi=%d ch=%d time_synced=%d\n", words[st.state], st.ssid, st.ip,
           st.rssi, st.channel, st.time_synced);
    return 0;
}

static int cmd_bt(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "on")) {
        watch_bt_set_enabled(true);
    } else if (argc >= 2 && !strcmp(argv[1], "off")) {
        watch_bt_set_enabled(false);
    } else if (argc >= 3 && !strcmp(argv[1], "key")) {
        static const struct { const char *name; uint8_t key; } KEYS[] = {
            {"play", WATCH_MEDIA_PLAY_PAUSE}, {"next", WATCH_MEDIA_NEXT}, {"prev", WATCH_MEDIA_PREVIOUS},
            {"up", WATCH_MEDIA_VOLUME_UP}, {"down", WATCH_MEDIA_VOLUME_DOWN}, {"mute", WATCH_MEDIA_MUTE},
            {"stop", WATCH_MEDIA_STOP},
        };
        for (size_t i = 0; i < sizeof(KEYS) / sizeof(KEYS[0]); i++) {
            if (!strcmp(argv[2], KEYS[i].name)) {
                printf("key %s\n", watch_bt_media_key(KEYS[i].key) ? "sent" : "not sent");
            }
        }
    }
    printf("bluetooth %s, %s\n", watch_bt_is_enabled() ? "on" : "off",
           watch_bt_is_connected() ? "connected" : "not connected");
    return 0;
}

static int cmd_sip(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "";
    if (argc > 4 && !strcmp(what, "set")) {
        watch_sip_set_account(argv[2], argv[3], argv[4]);
    } else if (!strcmp(what, "on") || !strcmp(what, "off")) {
        watch_sip_set_enabled(!strcmp(what, "on"));
    } else if (argc > 2 && !strcmp(what, "call")) {
        esp_err_t err = watch_sip_call(argv[2]);
        if (err != ESP_OK) {
            printf("cannot call: %s\n", err == ESP_ERR_INVALID_STATE ? "not registered or already in a call" : "bad number");
            return 1;
        }
    } else if (!strcmp(what, "answer")) {
        watch_sip_answer();
    } else if (!strcmp(what, "hangup")) {
        watch_sip_hangup();
    } else if (argc > 2 && !strcmp(what, "dtmf")) {
        for (const char *digit = argv[2]; *digit; digit++) {
            watch_sip_dtmf(*digit);
        }
    } else if (argc > 2 && !strcmp(what, "mute")) {
        watch_sip_set_muted(!strcmp(argv[2], "on"));
    } else if (argc > 2 && !strcmp(what, "vol")) {
        watch_sip_volume_set(atoi(argv[2]));
    } else if (!strcmp(what, "stats")) {
        watch_sip_print_stats();
        return 0;
    } else if (argc > 1) {
        printf("usage: sip [set <server> <user> <password>|on|off|call <number>|answer|hangup|dtmf <digits>|"
               "mute on|off|vol <0-100>|stats]\n");
        return 1;
    }
    static const char *const regs[] = {"off", "no account", "no network", "registering", "ready", "failed"};
    static const char *const calls[] = {"idle", "dialing", "ringing", "incoming", "active", "ended"};
    watch_sip_status_t st;
    watch_sip_get_status(&st);
    char server[80], user[64];
    watch_sip_get_account(server, sizeof(server), user, sizeof(user));
    printf("sip %s account=%s@%s call=%s %s peer=\"%s\" reason=\"%s\" talk=%u ms muted=%d vol=%d\n", regs[st.reg], user,
           server, calls[st.call], st.outgoing ? "out" : "in", st.peer, st.reason, (unsigned)st.talk_ms, st.muted,
           watch_sip_volume_get());
    return 0;
}

static int cmd_gps(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "";
    if (argc > 2 && !strcmp(what, "sim") && (!strcmp(argv[2], "on") || !strcmp(argv[2], "off"))) {
        watch_gps_simulate(!strcmp(argv[2], "on"));
    } else if (argc > 6 && !strcmp(what, "feed")) {
        if (watch_gps_simulated()) {
            printf("the simulator is on: gps sim off first\n");
            return 1;
        }
        const watch_gps_fix_t fix = {
            .valid = true, .lat = atof(argv[2]), .lon = atof(argv[3]), .alt_m = atof(argv[4]),
            .speed_kmh = atof(argv[5]), .course_deg = atof(argv[6]), .accuracy_m = 5,
            .time_ms = (int64_t)time(NULL) * 1000,
        };
        watch_gps_feed(&fix);
    } else if (argc > 1) {
        printf("usage: gps [sim on|off|feed <lat> <lon> <alt> <speed_kmh> <course>]\n");
        return 1;
    }
    watch_gps_fix_t fix;
    bool fresh = watch_gps_get(&fix);
    printf("gps %s, %swanted, simulator %s\n", fresh ? "ok" : fix.valid ? "stale" : "no fix",
           watch_gps_wanted() ? "" : "not ", watch_gps_simulated() ? "on" : "off");
    if (fix.valid) {
        printf("fix %.6f %.6f alt %.1f m, %.1f km/h, course %.0f, accuracy %.0f m, %d satellites, %lld ms old\n", fix.lat,
               fix.lon, fix.alt_m, fix.speed_kmh, fix.course_deg, fix.accuracy_m, fix.satellites, (long long)fix.age_ms);
    }
    static const char *const phases[] = {"on the ground", "flying", "landed"};
    watch_flight_t f;
    watch_flight_get(&f);
    printf("flight: %s, %u s, height %.1f m (max %.1f), climb %.1f m/s, max %.1f km/h, %.0f m flown\n", phases[f.phase],
           (unsigned)f.time_s, f.height_m, f.max_height_m, f.climb_ms, f.max_speed_kmh, f.distance_m);
    if (f.phase != WATCH_FLIGHT_GROUND) {
        printf("takeoff %.6f %.6f alt %.1f m: %.0f m away, bearing %.0f\n", f.takeoff_lat, f.takeoff_lon, f.takeoff_alt_m,
               f.home_m, f.home_deg);
    }
    return 0;
}

static int cmd_vibrate(int argc, char **argv)
{
    int ms = argc > 1 ? atoi(argv[1]) : 500;
    board_vibrate(true);
    usleep(ms * 1000);
    board_vibrate(false);
    printf("vibrated for %d ms\n", ms);
    return 0;
}

static int cmd_sleep(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 5;
    printf("sleeping for up to %d s; the USB connection drops meanwhile\n", seconds);
    board_lvgl_lock(0);
    watch_sleep_test((uint32_t)seconds * 1000);
    board_lvgl_unlock();
    return 0;
}

static int cmd_poweroff(int argc, char **argv)
{
    printf("powering off\n");
    board_power_off();
    return 0;
}

void watch_console_start(void)
{
    static const esp_console_cmd_t commands[] = {
        {.command = "time", .help = "Show the time, or set it: time <seconds since 1970 UTC>", .func = cmd_time},
        {.command = "tz", .help = "Show or set the time zone (POSIX TZ string)", .func = cmd_tz},
        {.command = "shot", .help = "Dump a screenshot (use tools/watch.py shot)", .func = cmd_shot},
        {.command = "app", .help = "List apps, or open one: app <id>", .func = cmd_app},
        {.command = "swipe", .help = "Simulate a swipe: swipe left|right|up|down [edge] (edge = from the screen edge)", .func = cmd_swipe},
        {.command = "theme", .help = "Show or set the look: theme [<theme 0-6> [<background 0-3>]]", .func = cmd_theme},
        {.command = "tap", .help = "Simulate a tap or a long press: tap <x> <y> [long]", .func = cmd_tap},
        {.command = "button", .help = "Simulate a button press: button boot|pwr", .func = cmd_button},
        {.command = "screen", .help = "screen [on|off|timeout <s>|brightness <10-255>]", .func = cmd_screen},
        {.command = "info", .help = "Battery, touch chip, buttons, I2C scan, memory", .func = cmd_info},
        {.command = "timer", .help = "Show the countdown, start one or stop it: timer [<seconds>|cancel]", .func = cmd_timer},
        {.command = "alarm", .help = "List alarms, or set one: alarm <0-3> <hh> <mm> [off]", .func = cmd_alarm},
        {.command = "rec", .help = "Voice recorder: rec start | rec stop", .func = cmd_rec},
        {.command = "play", .help = "Play a WAV: play [file|stop]; no arg plays the latest recording", .func = cmd_play},
        {.command = "sd", .help = "SD card: sd | sd clean | sd unmount", .func = cmd_sd},
        {.command = "mic", .help = "Capture a short mic burst and print raw sample range (diagnostic)", .func = cmd_mic},
        {.command = "duplex", .help = "Test mic and speaker together: plays a tone and reports what the mic hears", .func = cmd_duplex},
        {.command = "imu", .help = "Motion sensor: accel, gyro, temperature, steps", .func = cmd_imu},
        {.command = "wifi", .help = "wifi [set <ssid> [pass]|on|off|scan]; no args shows status", .func = cmd_wifi},
        {.command = "mem", .help = "Memory and tasks: free and lowest-ever heap, stack left and CPU share per task", .func = cmd_mem},
        {.command = "bt", .help = "Bluetooth: bt [on|off|key play|next|prev|up|down|mute|stop]; no args shows status", .func = cmd_bt},
        {.command = "sip", .help = "Phone: sip [set <server> <user> <password>|on|off|call <number>|answer|hangup|dtmf <digits>|mute on|off|vol <0-100>|stats]", .func = cmd_sip},
        {.command = "gps", .help = "Position and flight: gps [sim on|off|feed <lat> <lon> <alt> <speed_kmh> <course>]", .func = cmd_gps},
        {.command = "vibrate", .help = "Run the motor: vibrate [ms]", .func = cmd_vibrate},
        {.command = "sleep", .help = "Test processor sleep: sleep [seconds]", .func = cmd_sleep},
        {.command = "poweroff", .help = "Switch the watch off", .func = cmd_poweroff},
    };
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t repl_cfg = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_cfg.prompt = "watch>";
    repl_cfg.task_stack_size = 6144;
    esp_console_dev_usb_serial_jtag_config_t dev_cfg = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    if (esp_console_new_repl_usb_serial_jtag(&dev_cfg, &repl_cfg, &repl) != ESP_OK) {
        ESP_LOGE("console", "console unavailable");
        return;
    }
    esp_console_register_help_command();
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        esp_console_cmd_register(&commands[i]);
    }
    esp_console_start_repl(repl);
}
