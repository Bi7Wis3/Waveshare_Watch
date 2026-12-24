# Hardware: Waveshare ESP32-S3-Touch-AMOLED-2.06

ESP32-S3R8 (8 MB octal PSRAM), 32 MB flash, 2.06" 410 x 502 AMOLED.
Facts below come from Waveshare's schematic V1.0, their example code and board support source, checked on
2026-12-24. Items marked "report" come from other owners and are not confirmed by Waveshare.

Sources:
- Docs: https://docs.waveshare.com/ESP32-S3-Touch-AMOLED-2.06
- Schematic and examples: https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-2.06
- Board support source: https://github.com/waveshareteam/Waveshare-ESP32-components (bsp/esp32_s3_touch_amoled_2_06)

## Pins

| GPIO | Function |
|---|---|
| 0 | BOOT button, low while pressed |
| 10 | PWR button, high while pressed (some boards lack the external pull-up: use the internal one) |
| 4 / 5 / 6 / 7 | Display QSPI data 0-3 |
| 11 / 12 | Display QSPI clock / chip select |
| 8 | Display reset |
| 13 | Display tearing signal (unused) |
| 9 | Touch reset, active low |
| 38 | Touch interrupt, active low |
| 14 / 15 | I2C SCL / SDA, 400 kHz |
| 16 / 41 / 45 | Audio I2S master clock / bit clock / word select |
| 40 / 42 | Audio data out (to ES8311) / data in (from ES7210) |
| 46 | Speaker amplifier enable, active high |
| 18 | Vibration motor (may not be fitted: report) |
| 21 | Motion sensor interrupt |
| 39 | Clock chip interrupt (open drain, needs the internal pull-up) |
| 1 / 2 / 3 / 17 | SD card CMD / CLK / D0 / D3 |
| 19 / 20 | USB D- / D+ |

## I2C devices

| Address | Device |
|---|---|
| 0x34 | AXP2101 power chip |
| 0x51 | PCF85063A clock chip |
| 0x6B | QMI8658 motion sensor |
| 0x38 or 0x15 | Touch: FT-family part, or CST820B. Boards ship with either one |
| 0x18 | ES8311 audio codec |
| 0x40 | ES7210 microphone converter |

## Display

- Controller CO5300 over QSPI (SPI2, mode 0, 40 MHz), driven by the `waveshare/esp_lcd_sh8601` component.
- First visible column is 22 (x gap 22, y gap 0). RGB565, bytes swapped on the wire.
- Drawn areas must start on an even pixel and have an even size.
- Brightness: command 0x51 with one byte, 0-255.
- No rotation support in the driver. Corner radius of the glass is about 120 px (report).
- Use pure black backgrounds: dark greys shimmer (report).

## Power

| AXP2101 rail | Feeds | Rule |
|---|---|---|
| DCDC1 3.3 V | ESP32, display logic, touch, motion sensor, SD | Never off |
| ALDO1 3.3 V | Audio chips | Keep on: unpowered, the ES7210 hangs the I2C bus (report) |
| ALDO2 3.3 V | Panel supply enable | On whenever the display is used |
| ALDO3 3.0 V | Vibration motor | Only for haptics |

- The power chip's interrupt is not wired to the ESP32: poll it.
- Power off: set bit 0 of register 0x10. The clock chip keeps running from the battery.
- Only GPIO 0-21 can wake the chip from deep sleep: PWR (10), motion sensor (21) or a timer. Touch cannot.
- Waveshare's examples charge at 400 mA; owners estimate the cell at 100-200 mAh. We leave the charger at its
  power-on defaults.

## Traps we avoid

- Waveshare's board package 2.0.1 registers this panel with the wrong LVGL call, which shows as horizontal
  stripes (report). We register it ourselves in `components/board/board_display.c`.
- Waveshare's clock-chip driver stores years from 1970, which breaks the chip's leap-year logic. We store years
  from 2000 in `components/board/board.c`.
- Code above 16 MB in flash needs an experimental ESP-IDF option, so `partitions.csv` stays below 16 MB.
