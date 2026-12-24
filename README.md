# esp-watch

Our own watch firmware for the Waveshare ESP32-S3-Touch-AMOLED-2.06: a clock first, with an app framework
that later grows into a private app store.

## What works

- Clock as the home screen with three watch faces (Digital, Stack, Analog); swipe left or right to change.
- App list (swipe up on the clock, or the lower button), Stopwatch with laps, Settings.
- Time kept by the clock chip across reboots and power-off; time zone Europe/Amsterdam by default.
- Battery level and charging state, brightness, screen off after a timeout, wake by touch or button.
- USB console for setting the time, screenshots and diagnostics.

## Using the watch

| Action | Result |
|---|---|
| Swipe left / right on the clock | Next / previous watch face |
| Swipe up on the clock, or lower button | App list |
| Swipe right in an app, or any button | Back to the clock |
| Power button on the clock | Screen off |
| Touch or any button while dark | Screen on |

## Build and flash

Needs ESP-IDF v5.5.7 in `~/esp/esp-idf-v5.5.7`.

```sh
. tools/env.sh
idf.py build
idf.py -p /dev/ttyACM0 flash
python tools/watch.py settime          # set the watch to this computer's time
python tools/watch.py shot shot.png    # screenshot
python tools/watch.py cmd help         # all console commands
```

If the watch does not respond to flashing, hold the lower (BOOT) button while switching it on.

If the watch is stuck in download mode (dark screen, silent on USB, usually after a program opened the USB port
carelessly), a normal reset keeps it there. This restart gets it out:

```sh
esptool.py --port /dev/ttyACM0 --before no_reset --after watchdog_reset chip_id
```

The watch's `/dev/ttyACM` number can change after a restart; `tools/watch.py` finds it by itself.

To go back to Waveshare's firmware, write the backup:
`esptool.py --port /dev/ttyACM0 write_flash 0 backups/factory-<mac>.bin`

## Layout

| Folder | What is in it |
|---|---|
| `main/` | Boot order |
| `components/board/` | Everything that knows a pin or a chip: display, touch, power chip, clock chip, buttons |
| `components/watch_core/` | App manager, settings, time, screen and buttons, fonts, USB console |
| `components/apps/` | The apps: `clock/` (with its faces), `launcher/`, `stopwatch/`, `settings/` |
| `tools/` | `env.sh` (build environment), `watch.py` (talk to the watch over USB) |
| `docs/hardware.md` | Pin map, chips and known traps |
| `backups/` | Factory firmware images (not in git) |

## Adding things

- **A watch face:** write `components/apps/clock/face_<name>.c` following `face_digital.c`, add it to the
  list in `clock_app.c` and to `components/apps/CMakeLists.txt`.
- **An app:** write it in its own folder following `stopwatch/stopwatch_app.c`, add it to
  `components/apps/CMakeLists.txt` and register it in `components/apps/apps.c`.

The font is Montserrat (SIL Open Font License, see `assets/fonts/OFL.txt`).
