#pragma once

#include "driver/i2c_master.h"

#define BOARD_PIN_I2C_SCL 14
#define BOARD_PIN_I2C_SDA 15
#define BOARD_I2C_HZ 400000

#define BOARD_PIN_LCD_D0 4
#define BOARD_PIN_LCD_D1 5
#define BOARD_PIN_LCD_D2 6
#define BOARD_PIN_LCD_D3 7
#define BOARD_PIN_LCD_RST 8
#define BOARD_PIN_LCD_CLK 11
#define BOARD_PIN_LCD_CS 12

#define BOARD_PIN_TOUCH_RST 9
#define BOARD_PIN_TOUCH_INT 38

#define BOARD_PIN_BTN_BOOT 0 /* low while pressed */
#define BOARD_PIN_BTN_PWR 10 /* high while pressed */

#define BOARD_PIN_SD_CMD 1
#define BOARD_PIN_SD_CLK 2
#define BOARD_PIN_SD_D0 3
#define BOARD_PIN_SD_D3 17

/* I2S to the ES8311 codec (mic ADC and speaker DAC). Pins per Waveshare's example
 * i2s.setPins(bclk 41, ws 45, dout 40, din 42, mclk 16). */
#define BOARD_PIN_I2S_MCLK 16
#define BOARD_PIN_I2S_BCLK 41
#define BOARD_PIN_I2S_WS 45
#define BOARD_PIN_I2S_DOUT 40 /* ESP -> ES8311 (speaker playback) */
#define BOARD_PIN_I2S_DIN 42  /* ES8311 ADC -> ESP (microphone) */
#define BOARD_PIN_SPK_EN 46   /* speaker amplifier enable, active high */

#define BOARD_PIN_MOTOR 18 /* high = on; powered from ALDO3 */

#define BOARD_ADDR_PMU 0x34
#define BOARD_ADDR_RTC 0x51
#define BOARD_ADDR_IMU 0x6B
#define BOARD_ADDR_TOUCH_FT 0x38
#define BOARD_ADDR_TOUCH_CST 0x15

i2c_master_bus_handle_t board_i2c_bus(void);
