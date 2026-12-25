/*
 * Board layer for the Waveshare ESP32-S3-Touch-AMOLED-2.06.
 * Everything that knows a pin number or a chip register lives in this component.
 * See docs/hardware.md for the pin map and the sources behind it.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BOARD_LCD_H_RES 410
#define BOARD_LCD_V_RES 502
/* The glass has rounded corners (about 120 px, measured by an owner, not official). */
#define BOARD_LCD_CORNER_RADIUS 120

/* I2C bus, power chip, clock chip and buttons. Call once, first. */
esp_err_t board_init(void);

/* Panel, LVGL and touch. The panel starts dark: call board_display_set_brightness() after the first frame. */
lv_display_t *board_display_start(void);
lv_indev_t *board_touch_indev(void);
esp_err_t board_display_set_brightness(uint8_t level); /* 0-255 */
esp_err_t board_display_power(bool on);

/* LVGL runs in its own task. Any other task must hold this lock around lv_* calls. */
bool board_lvgl_lock(uint32_t timeout_ms); /* 0 = wait forever */
void board_lvgl_unlock(void);

typedef enum {
    BOARD_BUTTON_BOOT, /* lower side button */
    BOARD_BUTTON_PWR,  /* power button, also wired to the power chip */
    BOARD_BUTTON_COUNT,
} board_button_t;

bool board_button_pressed(board_button_t button);

typedef struct {
    bool battery_present;
    bool charging;
    bool usb_power;
    int percent;    /* 0-100, or -1 when unknown */
    int millivolts; /* battery voltage, or -1 when unknown */
} board_power_status_t;

esp_err_t board_power_get_status(board_power_status_t *status);
void board_power_off(void);

/* The vibration motor. */
void board_vibrate(bool on);

typedef enum {
    BOARD_WAKE_TIMER,  /* the time given to board_light_sleep() ran out */
    BOARD_WAKE_TOUCH,  /* a finger on the screen */
    BOARD_WAKE_BUTTON, /* one of the side buttons, still held when the call returns */
} board_wake_t;

/* Stops the processor until the screen is touched, a button is pressed or `max_ms` have passed. Memory and
   all running state are kept and the system time keeps counting. The USB connection drops while asleep. */
board_wake_t board_light_sleep(uint32_t max_ms);

/* ---- Motion sensor (QMI8658: accelerometer + gyroscope, no magnetometer) ---- */

typedef struct {
    float accel_g[3];  /* x, y, z in g */
    float gyro_dps[3]; /* x, y, z in degrees per second */
    float temp_c;      /* the sensor die temperature */
} board_imu_data_t;

esp_err_t board_imu_init(void);
bool board_imu_present(void);
esp_err_t board_imu_read(board_imu_data_t *out);
/* Steps counted by the sensor's own pedometer since it was started (it resets on power loss). */
uint32_t board_imu_steps(void);

/* The clock chip keeps UTC. `valid` is false when the chip reports that it lost power. */
esp_err_t board_rtc_get(struct tm *utc, bool *valid);
esp_err_t board_rtc_set(const struct tm *utc);

/* ---- Microphone (ES7210 over I2S) -------------------------------------- */

esp_err_t board_audio_mic_start(uint32_t sample_rate, uint8_t channels);
esp_err_t board_audio_mic_read(void *buffer, size_t bytes);
void board_audio_mic_stop(void);
void board_audio_mic_select(uint8_t mic_mask); /* ES7210_SEL_MICn bits; takes effect on next mic_start */

/* Speaker playback through the ES8311 DAC. Shares the I2S clock pins with the mic, so only one may be
 * open at a time; starting the speaker stops the mic. board_audio_spk_start enables the amplifier. */
esp_err_t board_audio_spk_start(uint32_t sample_rate, uint8_t channels);
esp_err_t board_audio_spk_write(const void *buffer, size_t bytes);
void board_audio_spk_set_volume(int percent);
void board_audio_spk_stop(void);

/* Microphone and speaker at the same time, for calls: 16 kHz, mono, 16 bit in both directions. Starting it
 * closes the one-way modes above, and they refuse to start (ESP_ERR_INVALID_STATE) while it is open.
 * Read and write block until the samples have moved; call them from one task or two, not from the UI. */
#define BOARD_AUDIO_DUPLEX_RATE 16000
esp_err_t board_audio_duplex_start(void);
esp_err_t board_audio_duplex_read(int16_t *samples, size_t count);
esp_err_t board_audio_duplex_write(const int16_t *samples, size_t count);
void board_audio_duplex_set_volume(int percent);
/* 0 to 37.5 dB; back to 37.5 at every start. The speaker sits next to the microphones: at full gain they clip on it. */
void board_audio_duplex_set_mic_gain(float db);
void board_audio_duplex_stop(void);
bool board_audio_duplex_open(void);

/* ---- microSD card (FAT at /sdcard) ------------------------------------- */

#define BOARD_SD_MOUNT "/sdcard"

esp_err_t board_sd_mount(void);
void board_sd_unmount(void);
bool board_sd_mounted(void);
esp_err_t board_sd_info(uint64_t *total_bytes, uint64_t *free_bytes);

/* Addresses that answer on the I2C bus, for diagnostics. Returns the count. */
int board_i2c_scan(uint8_t *addresses, int max);
const char *board_touch_name(void);
/* Number of touches since boot and where the last one landed, for diagnostics. */
uint32_t board_touch_stats(int *last_x, int *last_y);

#ifdef __cplusplus
}
#endif
