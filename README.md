# ESP Tracker

A pocket flight radar and smart desk gadget for the **Waveshare ESP32-S3-Touch-AMOLED-1.75-G** (round 466 x 466 AMOLED, touch,
8 MB PSRAM). Custom firmware: a launcher with apps, a live flight radar over a vector or satellite map, a rain radar overlay, clock,
calendar, Home Assistant control, a PC monitor and a settings web panel hosted by the board itself.

Everything is dark by default (black background: AMOLED friendly) and the whole UI is in English.

## Highlights

### Flight radar
- Live aircraft around you (adsb.lol by default, airplanes.live or a custom URL as options), refresh 5-300 s, up to 100 aircraft, demo mode.
- Radar look: range rings, N/E/S/W marks, a rotating **sweep** (4 styles), trails, aircraft silhouettes coloured by altitude or speed,
  labels (nearest / lowest / fastest / highest), emergency, military and proximity alerts. List view and a detail card per aircraft
  (route and city names looked up on demand).
- **Zoom** from a few nm to 2500 nm with an edge slider, **editable zoom presets** (2-5), smooth zoom animation and optional auto zoom.
- **7 colour themes** (Classic, Vaporwave, Phosphor, Amber, Ice, Mono, Sunset) that colour the map, labels, sweep and aircraft.

### Maps
- **Vector map (default, offline):** coastlines, borders, regions, rivers, lakes, roads, runways, **built-up areas**, ~5,000 cities
  and ~4,500 airports from Natural Earth and OurAirports. City and airport names are drawn by the firmware as vector labels
  (bigger font for big cities), no text baked into images. Layers, line brightness and width are adjustable.
- **Satellite photo (option):** full-colour Esri imagery tiles, downloaded once for your area, cached as JPEG in flash and decoded on demand.
- **Weather overlay:** RainViewer rain radar on top of the map, with opacity, optional animation and a **colour choice** (original palette,
  gray, or any colour). It can also show on the **screensaver** as a dim, simplified newest frame.

### Launcher and screen
- All apps on one round screen of tiles, order and visibility editable in the panel.
- **Screensaver** (radar, clock, pet or automatic day/night) with burn-in protection (slow pixel drift), brightness dimming and night mode.
- **Pixel cleaning** for even AMOLED wear, screen-fit margins and shift, automatic rotation from the IMU.
- Android-style swipe-up exit gesture, BOOT button = home.

### Apps
- **Clock:** SNTP time, time zones, digital/analog, world clocks, stopwatch, timer, 3 alarms.
- **Calendar:** reads your iCal links (Google, Outlook), shows today / tomorrow and pops toast notifications before events.
- **Home Assistant:** lights, fans, switches, vacuum and scenes with favourites on the home app.
- **PC monitor:** CPU, RAM, GPU and network gauges fed by a small agent over USB.
- **Pet** screensaver companion, calculator, tilt game.

### Web panel and connectivity
- Mobile-first dark panel at `http://tracker.local/` (dashboard, radar, display and clock, menu, network, system) with backup and restore.
- Up to 5 saved Wi-Fi networks, picks the strongest in range; falls back to a setup access point with a QR code.
- Over-the-air updates with validation and rollback, optional panel password.
- Diagnostics built in: memory, map cache, decoder timings, boot-hang guard, screenshot endpoint for debugging.

## Hardware
ESP32-S3R8 (dual core 240 MHz, Wi-Fi + BLE), 16 MB flash, 8 MB octal PSRAM, CO5300 AMOLED over QSPI, CST9217 touch, QMI8658 IMU,
AXP2101 power management, ES8311 audio codec with speaker, LC76G GPS (the position is usually set manually; GPS fix is untested).

## Tech
ESP-IDF 5.5, LVGL 9.6 (PSRAM allocator), embedded web server, NVS settings with append-only migration, custom partition table
(2 x 6 MB OTA, SPIFFS tile cache). Memory is the hard part: internal RAM is small, so large buffers and task stacks live in PSRAM.

## Build and flash
Build with the ESP-IDF PowerShell environment (`idf.ps1` wrapper in the repo root):

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File idf.ps1 build
powershell -NoProfile -ExecutionPolicy Bypass -File idf.ps1 -p COM4 flash
```

Later updates can go over the air from the panel (System -> Update). Put default Wi-Fi credentials in the git-ignored
`secrets.local`; tokens (Home Assistant, calendar links) are entered in the panel and never stored in the repo.

## Data sources and credits
Weather data by RainViewer. Maps: Natural Earth (public domain), OurAirports (public domain), Esri World Imagery (optional).
Flight data: adsb.lol / airplanes.live. Built on ESP-IDF, LVGL and Espressif components (Apache-2.0 / MIT).
Check each service's terms before commercial use; several of them are free for personal use only.

## Status
Version 0.46.x. Works daily on the author's board. Known weak spot: a very weak Wi-Fi signal makes the connection flaky.
