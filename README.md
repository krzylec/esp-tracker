# ESP Tracker

A pocket flight radar and smart desk gadget for the **Waveshare ESP32-S3-Touch-AMOLED-1.75-G** (round 466 x 466 AMOLED, touch,
8 MB PSRAM). Custom firmware: a launcher with apps, a live flight radar over a vector or satellite map, a rain radar overlay, clock,
calendar, Home Assistant control, a PC monitor and a settings web panel hosted by the board itself.

Everything is dark by default (black background: AMOLED friendly) and the whole UI is in English.

[Screenshots](#screenshots) · [Highlights](#highlights) · [Hardware](#hardware) · [Installation](#installation) · [Credits](#data-sources-and-credits)

## Screenshots
Taken from the board itself (`/api/screenshot`), 466 x 466.

**Flight radar**, vector map with rain overlay, in five of the seven colour themes:

| Vaporwave | Phosphor | Amber | Ice | Sunset |
|---|---|---|---|---|
| <img src="docs/img/radar.png" width="170"> | <img src="docs/img/radar_phosphor.png" width="170"> | <img src="docs/img/radar_amber.png" width="170"> | <img src="docs/img/radar_ice.png" width="170"> | <img src="docs/img/radar_sunset.png" width="170"> |

**Radar options**, every one of them switchable in the panel or on the device (here with the Vaporwave theme):

| Range rings, compass, own position | Labels (callsign + altitude of the highest aircraft) | Dual sweep beam | Aircraft only |
|---|---|---|---|
| <img src="docs/img/radar_rings.png" width="200"> | <img src="docs/img/radar_labels.png" width="200"> | <img src="docs/img/radar_sweep_dual.png" width="200"> | <img src="docs/img/radar_minimal.png" width="200"> |

**Zoom:** an edge slider and 2-5 editable presets, from a few nm up to 2500 nm; the view animates smoothly
between steps. The same radar at 250 nm and at 100 nm (rings and compass on):

| 250 nm | 100 nm |
|---|---|
| <img src="docs/img/radar_rings.png" width="260"> | <img src="docs/img/radar_zoom_100.png" width="260"> |

**Radar screensaver** with its own theme and the same look options as the awake radar (map lines and layers, brightness, trails, clock), each set separately (dimmed, with a slow pixel drift against burn-in):

| Vaporwave | Phosphor | Amber | Ice |
|---|---|---|---|
| <img src="docs/img/saver_vaporwave.png" width="200"> | <img src="docs/img/saver_phosphor.png" width="200"> | <img src="docs/img/saver_amber.png" width="200"> | <img src="docs/img/saver_ice.png" width="200"> |

**Web panel** on your phone or PC (`http://tracker.local/`): the dashboard with board health history, the radar options and
the calendar setup (the iCal links are write-only: the board never shows them again). Wi-Fi name, address and events are
placeholders in these shots.

| Dashboard | Radar options | Calendar setup |
|---|---|---|
| <img src="docs/img/panel_dashboard.png" width="240"> | <img src="docs/img/panel_radar.png" width="240"> | <img src="docs/img/panel_calendar.png" width="240"> |

**Launcher** (the clock, calendar, Home Assistant, PC monitor, calculator and game apps are listed under [Apps](#apps)):

<img src="docs/img/launcher.png" width="220">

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
- **Weather widget:** an icon strip of up to 3 widgets (temperature, wind, humidity, pressure, rain chance, feels-like, UV, air quality, cloud cover) and up to 2 named text lines (rain in 2 h, sunrise / sunset, gusts, today, air, UV, pressure), size 40-150 % and brightness 20-100 %, set in the panel or on the device (Settings, Weather, Radar widgets).
- **Weather overlay:** RainViewer rain radar on top of the map, with opacity, optional animation and a **colour choice** (original palette,
  gray, or any colour). It can also show on the **screensaver** as a dim, simplified newest frame.

### Launcher and screen
- All apps on one round screen of tiles, order and visibility editable in the panel.
- **Screensaver** (radar, clock or automatic day/night) with burn-in protection (slow pixel drift), brightness dimming and night mode.
- **Pixel cleaning** for even AMOLED wear, screen-fit margins and shift, automatic rotation from the IMU.
- Android-style swipe-up exit gesture, BOOT button = home.

### Apps
- **Clock:** SNTP time, time zones, digital/analog, world clocks, stopwatch, timer, 3 alarms.
- **Calendar:** reads your iCal links (Google, Outlook), shows today / tomorrow and pops toast notifications before events (a second, optional reminder and quiet hours).
- **Home Assistant:** lights, fans, switches, vacuum and scenes with favourites on the home app.
- **PC monitor:** CPU, RAM, GPU and network gauges fed by a small agent over USB.
- **Radio:** internet radio (MP3 over HTTP / Icecast), up to six stations edited in the panel, volume shared with the settings.
- **Calculator** and a tilt game.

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

## Installation

### What you need
- The board: Waveshare ESP32-S3-Touch-AMOLED-1.75-G and a USB-C cable.
- [ESP-IDF 5.5.x](https://docs.espressif.com/projects/esp-idf/en/v5.5/esp32s3/get-started/index.html) installed on Windows
  (the official installer puts it in `C:\esp\esp-idf`). Components (LVGL, BSP, ...) are downloaded on the first build.
- Git.

### Build and flash over USB
```powershell
git clone https://github.com/krzylec/esp-tracker.git
cd esp-tracker
```
The panel is also served over HTTPS. Nothing needs to be prepared before the build: on first boot each board creates its own
self-signed certificate and key and keeps them in its flash (the key is in no firmware image and in no backup). Browsers show
the self-signed warning once per board; a firmware update from an old build creates a new certificate, so the warning appears
once more after that update.

Build and flash:
```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File idf.ps1 build
powershell -NoProfile -ExecutionPolicy Bypass -File idf.ps1 -p COM4 flash
```
Use your own COM port. If ESP-IDF lives elsewhere, set `IDF_PATH` first (and `IDF_PYTHON_DIR` if Python is not on `PATH`).
`idf.ps1` is a thin wrapper that loads the ESP-IDF environment and runs `idf.py`, so any `idf.py` command works
(`monitor`, `menuconfig`, `fullclean`). Run it from PowerShell; Git Bash is not supported by ESP-IDF.
On Linux or macOS, set up ESP-IDF 5.5 as usual and run `idf.py build flash` directly (the project itself is not Windows specific,
only the `idf.ps1` wrapper and the helper scripts' default `COM4` are).

Optional: put default Wi-Fi credentials in a git-ignored `secrets.local` in the repo root so a fresh board connects at once:
```
WIFI_SSID=your-network
WIFI_PASS=your-password
```
They are compiled into your own build only. Without the file, use the setup access point below.

### First start
1. Without saved Wi-Fi the board opens an access point and shows a QR code on the screen. Join it and open `http://192.168.4.1`.
2. Choose your network and enter its password.
3. Open the panel at `http://tracker.local/` (or the IP shown on the screen) to set your location, radar, display and apps.
   Tokens (Home Assistant, calendar links) are entered there and never stored in the repo.

### Updating
- **Over the air:** build, then in the panel go to System -> Update and choose `build/esp-tracker.bin`. The update is validated
  and rolled back if the new firmware does not start.
- **Online (signed releases):** the panel checks GitHub releases and installs a newer version only if its `esp-tracker.bin.sig`
  verifies against the public key compiled into the firmware (`components/webui/ota_pubkey.h`). Manual upload remains as the fallback.
  - One-time key generation (needs `pip install cryptography`); keep the key outside the repo and back it up:
    `python tools/sign_firmware.py keygen --out <path>\ota_private.pem --header components/webui/ota_pubkey.h`
  - Publish a release: build, bump `PROJECT_VER`, set `ESP_TRACKER_SIGNING_KEY` to the key path (or pass `-KeyPath`), then run
    `.\tools\release.ps1 -Notes "What changed"`. It needs the GitHub CLI (`gh auth login`) and creates tag `v<version>` with the binary and signature.
  - The first firmware that contains the public key must be flashed manually once (USB or the upload below). Losing the key means
    generating a new one and flashing manually once more.
- **From the command line:** `curl -H "X-Tracker: 1" -X POST --data-binary @build/esp-tracker.bin http://tracker.local/api/ota`
- **New version of the code:** `git pull`, then build again.

### Helper tools
`tools/` has the optional PC agent for the PC monitor app (`README_pc_agent.md`), the map data builder (`build_mapdata.py`), and small
serial and screenshot helpers (`serial_monitor.py`, `serial_capture.py`, `screenshot_to_png.py`; set `ESP_PORT` to change the port).
The helpers need Python 3 with `pyserial`; the PC agent also needs `psutil`.
`ha-card/` has a Home Assistant package (`esp_radar.yaml`, the aircraft data source) and a Lovelace card (`esp-radar.js`) that draws the same radar in a dashboard.

## Data sources and credits
Weather data by RainViewer. Maps: Natural Earth (public domain), OurAirports (public domain), Esri World Imagery (optional).
Flight data: adsb.lol / airplanes.live. Built on ESP-IDF, LVGL and Espressif components (Apache-2.0 / MIT).
Check each service's terms before commercial use; several of them are free for personal use only.
This is an independent hobby project, not affiliated with Waveshare or Espressif.

## Status
Version 0.54.x. Works daily on the author's board. Known weak spot: a very weak Wi-Fi signal makes the connection flaky.
