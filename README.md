# FlipperGuard

A receive-only wireless security dashboard for Flipper Zero (written against Unleashed 097).

## Features

| Menu item | What it does |
|---|---|
| Live Signal Radar | Animated sweep, signal blips, strength bars, frequency, recent detections |
| Signal Scanner | Live level and peak for 16 Sub-GHz frequencies |
| IR Detector | Protocol, address and command of remotes; unknown signals shown as RAW |
| NFC Inspector | Tag type, UID, and ATQA/SAK for ISO14443-A |
| Signal History | Timestamped log, kept on the SD card |
| Hardware Diagnostics | Battery, SD, RAM, firmware, region, radios, expansion, I2C |
| Security Tips | Short risk and fix notes per technology |

## Controls

- **Radar:** Left/Right set the detection threshold, OK opens the scanner
- **Scanner:** Up/Down scroll, OK resets peaks
- **IR / NFC:** Right opens the matching tip, OK rescans (NFC)
- **History:** OK for details, hold OK to clear
- **Back:** previous screen; from the menu, exit

## Reading the radar

- A Flipper has one antenna, so it **cannot tell direction**. A blip's angle is its
  place in the frequency list (lowest at 12 o'clock, going clockwise).
- Closer to the centre means a stronger signal.
- Solid blip = last 4 seconds, hollow = 4 to 8 seconds.
- The radio checks one frequency at a time. Very short bursts can be missed, so hold a
  remote's button for a second or two.

## Colours

The screen is 1-bit with an orange backlight, so the app draws a dark theme. The RGB LED
blinks green for a normal detection and orange for a warning (MIFARE Classic, unknown IR).

## Build

Upload this folder to GitHub and build it with your usual FAP builder, or run `ufbt`
inside the folder. Copy `flipperguard.fap` to `SD Card/apps/Tools/`.

Log file: `SD Card/apps_data/flipperguard/history.csv`

## Responsible use

FlipperGuard never transmits on Sub-GHz or IR and does not clone, write or emulate tags.
Reading NFC does power the tag, as any reader does. Only inspect things you own or have
permission to test.
