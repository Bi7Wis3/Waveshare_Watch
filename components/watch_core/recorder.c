/*
 * Voice recorder engine. Captures from the microphone and streams it to a WAV file on the SD card from its
 * own task, so recording keeps going whatever the UI is doing. The app reads state, elapsed time and a level
 * meter; writing audio in the LVGL task would stutter, so it lives here.
 */
#include <dirent.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "watch_core.h"

static const char *TAG = "recorder";

#define SAMPLE_RATE 16000
#define CHANNELS 1
#define BITS 16
#define CHUNK_BYTES 4096

static volatile bool s_recording;
static volatile bool s_stop_request;
static volatile int64_t s_start_us;
static volatile uint32_t s_bytes;
static volatile int s_level; /* 0..100, recent peak */
static char s_file[48];
static TaskHandle_t s_task;

watch_rec_state_t watch_recorder_state(void)
{
    return s_recording ? WATCH_REC_RECORDING : WATCH_REC_IDLE;
}

uint32_t watch_recorder_elapsed_ms(void)
{
    if (!s_recording) {
        return 0;
    }
    return (uint32_t)((esp_timer_get_time() - s_start_us) / 1000);
}

int watch_recorder_level(void)
{
    return s_level;
}

const char *watch_recorder_last_file(void)
{
    return s_file[0] ? s_file : NULL;
}

/* A 44-byte canonical PCM WAV header. Sizes are patched in when recording stops. */
static void write_wav_header(FILE *f, uint32_t data_bytes)
{
    uint32_t sample_rate = SAMPLE_RATE;
    uint16_t channels = CHANNELS, bits = BITS;
    uint32_t byte_rate = sample_rate * channels * bits / 8;
    uint16_t block_align = channels * bits / 8;
    uint32_t riff = 36 + data_bytes;

    fwrite("RIFF", 1, 4, f);
    fwrite(&riff, 4, 1, f);
    fwrite("WAVEfmt ", 1, 8, f);
    uint32_t fmt_len = 16;
    uint16_t pcm = 1;
    fwrite(&fmt_len, 4, 1, f);
    fwrite(&pcm, 2, 1, f);
    fwrite(&channels, 2, 1, f);
    fwrite(&sample_rate, 4, 1, f);
    fwrite(&byte_rate, 4, 1, f);
    fwrite(&block_align, 2, 1, f);
    fwrite(&bits, 2, 1, f);
    fwrite("data", 1, 4, f);
    fwrite(&data_bytes, 4, 1, f);
}

static void update_level(const int16_t *samples, size_t count)
{
    int32_t peak = 0;
    for (size_t i = 0; i < count; i++) {
        int32_t v = samples[i] < 0 ? -samples[i] : samples[i];
        if (v > peak) {
            peak = v;
        }
    }
    s_level = (int)(peak * 100 / 32768);
}

static void record_task(void *arg)
{
    FILE *f = fopen(s_file, "wb");
    if (!f) {
        ESP_LOGE(TAG, "cannot open %s", s_file);
        s_recording = false;
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    write_wav_header(f, 0); /* placeholder, patched at the end */

    static int16_t buf[CHUNK_BYTES / 2];
    uint32_t total = 0;
    while (!s_stop_request) {
        if (board_audio_mic_read(buf, sizeof(buf)) != ESP_OK) {
            break;
        }
        size_t written = fwrite(buf, 1, sizeof(buf), f);
        total += written;
        s_bytes = total;
        update_level(buf, sizeof(buf) / 2);
    }

    /* Patch the two size fields now that the length is known. */
    fflush(f);
    fseek(f, 4, SEEK_SET);
    uint32_t riff = 36 + total;
    fwrite(&riff, 4, 1, f);
    fseek(f, 40, SEEK_SET);
    fwrite(&total, 4, 1, f);
    fclose(f);

    board_audio_mic_stop();
    if (total == 0) {
        remove(s_file);
        ESP_LOGW(TAG, "discarded empty recording %s", s_file);
        s_file[0] = '\0';
    } else {
        ESP_LOGI(TAG, "saved %s (%" PRIu32 " bytes)", s_file, total);
    }
    s_level = 0;
    s_recording = false;
    s_task = NULL;
    vTaskDelete(NULL);
}

/* Fill names[] with up to max WAV file names found on the card (without the /sdcard prefix).
 * Returns the count. Sorted newest-first by name, which for REC_MMDD_HHMMSS files is chronological. */
int watch_recordings_list(char names[][WATCH_REC_NAME_MAX], int max)
{
    if (max <= 0 || board_sd_mount() != ESP_OK) {
        return 0;
    }
    DIR *dir = opendir(BOARD_SD_MOUNT);
    if (!dir) {
        return 0;
    }
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && count < max) {
        const char *name = ent->d_name;
        size_t len = strlen(name);
        if (len < 5 || len >= WATCH_REC_NAME_MAX || strcasecmp(name + len - 4, ".wav") != 0) {
            continue;
        }
        strcpy(names[count++], name);
    }
    closedir(dir);
    /* Simple insertion sort, descending (newest first). */
    for (int i = 1; i < count; i++) {
        char key[WATCH_REC_NAME_MAX];
        strcpy(key, names[i]);
        int j = i - 1;
        while (j >= 0 && strcmp(names[j], key) < 0) {
            strcpy(names[j + 1], names[j]);
            j--;
        }
        strcpy(names[j + 1], key);
    }
    return count;
}

esp_err_t watch_recording_delete(const char *name)
{
    if (!name || !name[0] || strchr(name, '/')) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[300];
    snprintf(path, sizeof(path), "%s/%s", BOARD_SD_MOUNT, name);
    return remove(path) == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t watch_recording_rename(const char *oldname, const char *newname)
{
    if (!oldname || !newname || !oldname[0] || !newname[0] || strchr(oldname, '/') || strchr(newname, '/')) {
        return ESP_ERR_INVALID_ARG;
    }
    char a[300], b[300];
    snprintf(a, sizeof(a), "%s/%s", BOARD_SD_MOUNT, oldname);
    snprintf(b, sizeof(b), "%s/%s", BOARD_SD_MOUNT, newname);
    return rename(a, b) == 0 ? ESP_OK : ESP_FAIL;
}

/* Remove left-over WAV files on the card that hold no audio (header-only, <= 44 bytes, or empty). */
int watch_recorder_cleanup(void)
{
    if (board_sd_mount() != ESP_OK) {
        return 0;
    }
    DIR *dir = opendir(BOARD_SD_MOUNT);
    if (!dir) {
        return 0;
    }
    int removed = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        const char *name = ent->d_name;
        size_t len = strlen(name);
        if (len < 5 || strcasecmp(name + len - 4, ".wav") != 0) {
            continue;
        }
        char path[288];
        snprintf(path, sizeof(path), "%s/%s", BOARD_SD_MOUNT, name);
        struct stat st;
        if (stat(path, &st) == 0 && st.st_size <= 44) {
            if (remove(path) == 0) {
                removed++;
                ESP_LOGI(TAG, "removed empty %s (%ld bytes)", path, (long)st.st_size);
            }
        }
    }
    closedir(dir);
    return removed;
}

esp_err_t watch_recorder_start(void)
{
    if (s_recording) {
        return ESP_OK;
    }
    if (board_sd_mount() != ESP_OK) {
        return ESP_ERR_NOT_FOUND; /* no card */
    }
    if (board_audio_mic_start(SAMPLE_RATE, CHANNELS) != ESP_OK) {
        return ESP_FAIL;
    }

    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    strftime(s_file, sizeof(s_file), BOARD_SD_MOUNT "/REC_%m%d_%H%M%S.wav", &lt);

    s_stop_request = false;
    s_bytes = 0;
    s_level = 0;
    s_start_us = esp_timer_get_time();
    s_recording = true;
    if (xTaskCreate(record_task, "rec", 4096, NULL, 5, &s_task) != pdPASS) {
        s_recording = false;
        board_audio_mic_stop();
        return ESP_FAIL;
    }
    return ESP_OK;
}

void watch_recorder_stop(void)
{
    if (!s_recording) {
        return;
    }
    s_stop_request = true;
    /* The task clears s_recording and stops the mic once the file is closed. */
    for (int i = 0; i < 200 && s_recording; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
