# esp-watch

Our own watch firmware for the Waveshare ESP32-S3-Touch-AMOLED-2.06: a clock first, with an app framework
that later grows into a private app store.

## Screens

| | | | |
|:-:|:-:|:-:|:-:|
| ![Clock](docs/screenshots/clock.png) | ![Quick settings](docs/screenshots/quick.png) | ![Apps](docs/screenshots/launcher.png) | ![Themes and backgrounds](docs/screenshots/theme.png) |
| Clock | Quick settings | Apps | Themes and backgrounds |
| ![Calculator](docs/screenshots/calculator.png) | ![Calendar](docs/screenshots/calendar.png) | ![Breathe](docs/screenshots/breathe.png) | ![Metronome](docs/screenshots/metronome.png) |
| Calculator | Calendar | Breathe | Metronome |
| ![Dice](docs/screenshots/dice.png) | ![Tilt](docs/screenshots/tilt.png) | ![Timer](docs/screenshots/timer.png) | ![Alarms](docs/screenshots/alarms.png) |
| Dice | Tilt | Timer | Alarms |
| ![Steps](docs/screenshots/steps.png) | ![Wi-Fi](docs/screenshots/wifi.png) | ![Sensors & I/O](docs/screenshots/sensors.png) | ![Hardware](docs/screenshots/hardware.png) |
| Steps | Wi-Fi | Sensors & I/O | Hardware |

## What works

- **Clock** home screen with five faces (Digital, Minimal, Stack, Analog, Words); long-press to pick one.
  The chosen face is remembered.
- **Quick settings**, pulled down from the top: Wi-Fi and Bluetooth on/off, keep the screen on, flashlight,
  theme, settings and brightness, with the date, battery and connection status.
- **Apps:** Stopwatch (laps), Timer (countdown), Alarms (four, with repeat days), Steps, Flight, Wi-Fi, Calculator,
  Calendar, Flashlight, Breathe, Metronome, Dice, Tilt, Voice recorder, Audio, Sensors & I/O, Hardware info,
  Settings. Swipe left or right to go from app to app, or open the list by pulling up from the bottom edge
  or pressing the lower button.
- **Default package:** the firmware ships with every app above, seven themes and four backgrounds built in;
  nothing needs installing. Out of the box all apps are listed, the theme is Ember and the background is Black.
- **Apps shown:** Settings > Apps shown switches single apps out of the list (and back in).
- **Themes:** Settings > Theme cycles the accent colour used by the clock faces and every app: Ember (orange),
  Ocean, Mint, Rose, Violet, Gold, Mono.
- **Backgrounds:** Settings > Background cycles Black, Glow (the theme colour rising from the bottom), Dawn
  (from the top) and Tint (a dark wash of the theme colour). Black keeps the AMOLED pixels off and uses the
  least power.
- **Calculator:** works left to right; percent, sign change and backspace.
- **Calendar:** month view with week numbers; swipe up or down for the next or previous month, tap the title
  for today.
- **Flashlight:** full-brightness screen light; tap for off/on, swipe up or down for white, red, warm or SOS.
- **Breathe:** guided breathing (Calm 4-6, Box 4-4-4-4, Relax 4-7-8) for 1 to 10 minutes, with a buzz at each
  breath in and out.
- **Metronome:** 30-240 BPM with clicks, vibration or both; tap the number to set the tempo by tapping.
- **Dice:** one or two dice; shake your wrist or tap to roll.
- **Flight:** an instrument for paramotor flights: ground speed, height above the takeoff, climb rate and flight
  time; the track with the way back to the takeoff; a summary. Swipe up or down or tap the dots to change page.
  It needs positions from a phone (the watch has no GPS); `gps sim on` on the console feeds a made-up flight.
  Tracks are saved as GPX files in `flights/` on the SD card.
- **Tilt:** a small game: tilt your wrist to roll a marble to the green dots, away from the red rings.
- **Timer and alarms** keep running whatever app is open or while asleep; when one fires it shows a full-screen
  alert and buzzes the vibration motor until dismissed.
- **Time** kept by the clock chip across reboots and power-off, and set over the network (SNTP) when Wi-Fi is on.
  Time zone is picked in Settings (Amsterdam by default).
- **Wi-Fi** station: switch it on, pick a network from the scan, type the password on-screen; a live status
  panel (SSID, IP, signal). The passwords of the last eight networks are remembered (a tick marks them; tap
  to join, hold to type a new password). Works alongside Bluetooth.
- **Steps** counted by the motion sensor's hardware pedometer; a daily total that rolls over at midnight.
- **Power:** battery level and charging, brightness, screen off after a timeout, and the processor sleeps while
  the screen is dark on battery (wakes on touch, button or in time for the next alarm). Stays awake on USB.
- **Bluetooth** (Low Energy), switched on and off in the quick settings or on its own page; off by default.
  The watch shows up as "Wave-Watch" in a phone's or computer's Bluetooth settings and pairs without a code;
  the pairing is remembered, and the Bluetooth page can forget it. To the phone it is a small media remote
  (play/pause, next, previous, volume: `watch_bt_media_key()`, console `bt key play`), which is also what
  makes phones list it. It offers the standard battery and current-time services too. While Bluetooth is on
  the processor does not sleep, which costs battery.
- **Phone**: calls over Wi-Fi with a SIP account (from a VoIP provider or your own exchange): dial pad, incoming
  calls with ring and buzz, mute, volume, keypad tones, recent numbers and contacts from `contacts.txt` on the
  SD card. The account is typed in on the watch (Phone, list button, Account) or read from `sip.txt` on the
  SD card. It is not a mobile phone: it needs Wi-Fi (a phone hotspot works) and cannot use the phone's own
  number. `tools/sip_peer.py` is a small test exchange for a computer on the same network.
- **USB console** for setting the time, screenshots and diagnostics.

## Using the watch

| Action | Result |
|---|---|
| Swipe left / right | Next / previous app, through all the apps shown in the list (the clock is the first) |
| Long press on the clock | Pick a watch face |
| Pull down from the top edge (anywhere on the clock) | Quick settings: Wi-Fi, Bluetooth, stay on, light, theme, settings, brightness |
| Hold the Wi-Fi or Bluetooth tile in the quick settings | Its page (networks, paired phones) |
| Pull up from the bottom edge (anywhere on the clock) | App list, with Settings at the end |
| Swipe up in the quick settings, sideways in either menu | Put the menu away |
| Any button in an app | Back to the clock (sub-screens step back first) |
| Lower button on the clock | App list |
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
python tools/watch.py cmd tap 205 395  # press the screen at x y (also: cmd swipe up, cmd app <id>)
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
| `components/watch_core/` | App manager, settings, themes, time, screen/buttons/sleep, steps, Wi-Fi, timer & alarms, fonts, USB console |
| `components/apps/` | The apps: `clock/` (with its faces), `launcher/`, `panel/` (quick settings), `stopwatch/`, `timer/`, `alarms/`, `steps/`, `flight/`, `wifi/`, `bluetooth/`, `phone/`, `calculator/`, `calendar/`, `flashlight/`, `breathe/`, `metronome/`, `dice/`, `tilt/`, `recorder/`, `audio/`, `sensors/`, `sysinfo/`, `settings/` |
| `tools/` | `env.sh` (build environment), `watch.py` (talk to the watch over USB) |
| `docs/hardware.md` | Pin map, chips and known traps |
| `backups/` | Factory firmware images (not in git) |

## Adding things

- **A watch face:** write `components/apps/clock/face_<name>.c` following `face_digital.c`, add it to the
  list in `clock_app.c` and to `components/apps/CMakeLists.txt`.
- **An app:** write it in its own folder following `stopwatch/stopwatch_app.c`, add it to
  `components/apps/CMakeLists.txt` and register it in `components/apps/apps.c`.
- **A theme or background:** add a line to the table at the top of `components/watch_core/theme.c`.
  Apps take their colours from `WATCH_COLOR_ACCENT` and `WATCH_COLOR_SURFACE`, so they follow the theme
  without further work.

The font is Montserrat (SIL Open Font License, see `assets/fonts/OFL.txt`).
