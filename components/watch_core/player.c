/*
 * WAV playback engine. Reads a PCM WAV file from the SD card and streams it to the ES8311 speaker from its
 * own task, so the UI stays responsive. Handles the canonical 44-byte header the recorder writes and scans
 * chunks for the "fmt " and "data" sections so ordinary WAV files play too.
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "watch_core.h"

static const char *TAG = "player";

static volatile bool s_playing;
static volatile bool s_stop_request;
static volatile uint32_t s_total_ms;
static volatile uint32_t s_pos_ms;
static volatile int s_level;
static char s_path[300];
static TaskHandle_t s_task;

watch_play_state_t watch_player_state(void)
{
    return s_playing ? WATCH_PLAY_PLAYING : WATCH_PLAY_IDLE;
}

uint32_t watch_player_elapsed_ms(void) { return s_pos_ms; }
uint32_t watch_player_total_ms(void) { return s_total_ms; }
int watch_player_level(void) { return s_level; }

const char *watch_player_now(void)
{
    return (s_playing && s_path[0]) ? s_path : NULL;
}

static uint32_t rd_u32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint16_t rd_u16(const uint8_t *p) { return p[0] | (p[1] << 8); }

/* Parse enough of the WAV header to find the format and the start/length of the sample data.
 * Returns ESP_OK and leaves the file positioned at the first sample byte. */
static esp_err_t parse_wav(FILE *f, uint32_t *rate, uint16_t *channels, uint16_t *bits, uint32_t *data_bytes)
{
    uint8_t hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    bool got_fmt = false;
    for (;;) {
        uint8_t ch[8];
        if (fread(ch, 1, 8, f) != 8) {
            return ESP_ERR_INVALID_ARG;
        }
        uint32_t size = rd_u32(ch + 4);
        if (memcmp(ch, "fmt ", 4) == 0) {
            uint8_t fmt[16];
            uint32_t want = size < sizeof(fmt) ? size : sizeof(fmt);
            if (fread(fmt, 1, want, f) != want) {
                return ESP_ERR_INVALID_ARG;
            }
            *channels = rd_u16(fmt + 2);
            *rate = rd_u32(fmt + 4);
            *bits = rd_u16(fmt + 14);
            got_fmt = true;
            if (size > want) {
                fseek(f, size - want, SEEK_CUR);
            }
        } else if (memcmp(ch, "data", 4) == 0) {
            *data_bytes = size;
            return got_fmt ? ESP_OK : ESP_ERR_INVALID_ARG;
        } else {
            fseek(f, (size + 1) & ~1u, SEEK_CUR); /* chunks are word-aligned */
        }
    }
}

static void play_task(void *arg)
{
    FILE *f = fopen(s_path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "cannot open %s", s_path);
        goto done;
    }
    uint32_t rate = 16000, data_bytes = 0;
    uint16_t channels = 1, bits = 16;
    if (parse_wav(f, &rate, &channels, &bits, &data_bytes) != ESP_OK || bits != 16 || channels < 1 ||
        channels > 2) {
        ESP_LOGE(TAG, "unsupported WAV %s", s_path);
        fclose(f);
        goto done;
    }

    uint32_t byte_rate = rate * channels * (bits / 8);
    s_total_ms = byte_rate ? (uint32_t)((uint64_t)data_bytes * 1000 / byte_rate) : 0;

    if (board_audio_spk_start(rate, (uint8_t)channels) != ESP_OK) {
        ESP_LOGE(TAG, "speaker start failed");
        fclose(f);
        goto done;
    }

    static int16_t buf[1024];
    uint32_t played = 0;
    size_t n;
    while (!s_stop_request && played < data_bytes && (n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (played + n > data_bytes) {
            n = data_bytes - played; /* do not play padding past the data chunk */
        }
        board_audio_spk_write(buf, n);
        played += n;
        s_pos_ms = byte_rate ? (uint32_t)((uint64_t)played * 1000 / byte_rate) : 0;

        int32_t peak = 0;
        for (size_t i = 0; i < n / 2; i++) {
            int32_t v = buf[i] < 0 ? -buf[i] : buf[i];
            if (v > peak) peak = v;
        }
        s_level = (int)(peak * 100 / 32768);
    }

    board_audio_spk_stop();
    fclose(f);
    ESP_LOGI(TAG, "played %s (%" PRIu32 " ms)", s_path, s_pos_ms);
done:
    s_level = 0;
    s_playing = false;
    s_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t watch_player_play(const char *path)
{
    if (s_playing) {
        watch_player_stop();
    }
    if (!path || !path[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    strncpy(s_path, path, sizeof(s_path) - 1);
    s_path[sizeof(s_path) - 1] = '\0';
    s_stop_request = false;
    s_pos_ms = 0;
    s_total_ms = 0;
    s_level = 0;
    s_playing = true;
    if (xTaskCreate(play_task, "play", 4096, NULL, 5, &s_task) != pdPASS) {
        s_playing = false;
        return ESP_FAIL;
    }
    return ESP_OK;
}

void watch_player_stop(void)
{
    if (!s_playing) {
        return;
    }
    s_stop_request = true;
    for (int i = 0; i < 300 && s_playing; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
