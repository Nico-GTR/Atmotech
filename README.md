# Atmotech: a DIY indoor air-quality station

Atmotech is a small connected station that watches the air in a room. It measures air quality, temperature, humidity, pressure, noise and presence continuously, shows them on a little OLED screen and uploads a summary every minute to a cloud database. A web dashboard then turns this into live readings, history charts and a comparison with the outdoor weather.

It's a personal project: ESP32 firmware, a 3D-printed enclosure, a Supabase backend and a static website, all built from scratch.

<p align="center">
  <img src="docs/photos/station-front.jpg" width="640" alt="The Atmotech station on a desk, showing the time, date, temperature and humidity on its OLED screen">
</p>

## Contents

- [Features](#features)
- [Gallery](#gallery)
- [Web dashboard](#web-dashboard)
- [Hardware](#hardware)
- [3D-printed enclosure](#3d-printed-enclosure)
- [How each value is measured](#how-each-value-is-measured)
- [Software architecture](#software-architecture)
- [On-device interface](#on-device-interface)
- [How I built it, step by step](#how-i-built-it-step-by-step)
- [Getting started](#getting-started)
- [Repository layout](#repository-layout)
- [Limitations and lessons learned](#limitations-and-lessons-learned)
- [Possible improvements](#possible-improvements)
- [Credits and license](#credits-and-license)

## Features

- **Six things measured**: an air-quality index (MQ135 gas sensor), temperature, humidity and pressure (BME280), noise level (KY-037 microphone) and presence (HC-SR501 PIR motion sensor).
- **Self-calibrating air index**: 100 is the cleanest hour of the last 3 days, and higher values mean staler air. The sensor reading is compensated for temperature and humidity.
- **Software correction of self-heating**: the electronics warm the closed enclosure by about 1.4 °C, and the firmware removes this with a time-based model.
- **Live dashboard**: current values, charts over 6 h, 24 h, 7 days or 30 days, outdoor weather and outdoor air quality from Open-Meteo, detected window openings, reboot history, and a light and dark theme.
- **Always-on 128×64 OLED screen** with a night mode (screen and alert LED off), and an RGB LED that turns orange or red when the room needs ventilating.
- **Updates over the internet**: the box is closed with no USB access. The station downloads new firmware from cloud storage, with an anti-loop guard and an **automatic rollback** if the new version keeps crashing.
- **Remote settings**: calibration values, night hours and LED brightness live in a database table that the station reads every hour.
- **Self-diagnostics**: every reboot is logged with its cause (power-on, brownout, watchdog, update…), together with minimum free heap and stack.
- **Offline buffer**: up to 4 hours of measurements are kept in RAM and uploaded when the WiFi comes back.

## Gallery

<table>
  <tr>
    <td width="50%"><img src="docs/photos/station-night.jpg" alt="The station at night, lit by its red ventilation alert LED and the blue power button"></td>
    <td width="50%"><img src="docs/photos/inside-wiring.jpg" alt="The open enclosure: perfboard, ESP32 and sensor wiring"></td>
  </tr>
  <tr>
    <td align="center"><sub>At night, the red LED asks for some fresh air</sub></td>
    <td align="center"><sub>Inside: ESP32, sensors and a perfboard carrying the shared power rails</sub></td>
  </tr>
  <tr>
    <td><img src="docs/photos/top-controls.jpg" alt="Top view: OLED screen, four buttons and the status LED"></td>
    <td><img src="docs/photos/side-power-button.jpg" alt="Side view: illuminated metal power button and cable entry"></td>
  </tr>
  <tr>
    <td align="center"><sub>Screen, navigation buttons and status LED; the PIR dome is on the right</sub></td>
    <td align="center"><sub>Illuminated power button and cable entry on the side</sub></td>
  </tr>
</table>

## Web dashboard

The dashboard is a single static page (HTML, CSS and JavaScript with [Chart.js](https://www.chartjs.org/)) that reads the database directly with a read-only key. The screenshots below use the built-in **demo mode** with made-up data.

<p align="center"><img src="docs/screenshots/dashboard.png" alt="Dashboard: current values cards and the air-quality index chart"></p>

<table>
  <tr>
    <td width="65%"><img src="docs/screenshots/charts.png" alt="History charts: air index with detected window opening, temperature and humidity indoor vs outdoor, noise, room occupancy"></td>
    <td width="35%"><img src="docs/screenshots/mobile.png" alt="Dashboard on a phone"></td>
  </tr>
  <tr>
    <td><img src="docs/screenshots/events.png" alt="Detected window openings, reboot log with causes, and the remote settings of the station"></td>
    <td><img src="docs/screenshots/dashboard-dark.png" alt="Dashboard in dark mode"></td>
  </tr>
</table>

What the dashboard shows:

- **Cards**: the current values. Each one also shows a min/max, the outdoor value, the dew point, an estimated CO₂ trend, today's occupancy, the pressure trend over 3 h and the station uptime.
- **Charts**:
  - the air index, with the "fair" and "ventilate" thresholds and the detected window openings shown as blue bands;
  - indoor vs outdoor temperature and humidity;
  - noise level vs room noise floor;
  - room occupancy;
  - station pressure vs the official sea-level pressure.
- **Event panels**:
  - **window openings**, detected when the temperature drops by at least 0.4 °C in 10 minutes;
  - **reboots**, with their cause;
  - **station settings**, as currently stored.

## Hardware

| Part | Role | Connection |
|---|---|---|
| ESP32-WROOM-32D dev board (HW-394) | Microcontroller, WiFi | USB 5 V through the power switch |
| BME280 | Temperature, humidity, pressure | I²C: SDA GPIO 21, SCL GPIO 22 (0x76/0x77) |
| SSD1306 OLED 128×64 (yellow/blue) | Display | Same I²C bus (0x3C) |
| MQ135 module | Air quality (VOC, CO₂, NH₃… mixed response) | AO → 10 kΩ / 15.1 kΩ divider → GPIO 34; heater on 5 V |
| KY-037 microphone module | Noise level | AO → GPIO 35 |
| HC-SR501 PIR | Motion / presence | OUT → GPIO 33 |
| RGB LED (common cathode) | Status / ventilation alert | GPIO 25 (R), 26 (G), 27 (B), 5 kHz PWM |
| 3 push buttons | Navigation (left, right, down) | GPIO 18, 19, 17 to GND, internal pull-ups |
| Illuminated metal push switch | Power on/off | In series with the 5 V supply |
| 5 × 7 cm perfboard | Shared power and ground rails | — |

Notes:

- The analog sensors use **ADC1** pins (32–39), because ADC2 can't be used while WiFi is on.
- The MQ135 output can reach 5 V, so it goes through a voltage divider (×0.6) to stay within the ESP32's 3.3 V input range. The firmware switches the ADC attenuation automatically: 0 dB for a precise reading around 0.2 V, 11 dB if the voltage gets high.
- All pins are defined in [`firmware/include/config.h`](firmware/include/config.h).

## 3D-printed enclosure

<table>
  <tr>
    <td width="33%"><img src="docs/3d/enclosure-front.png" alt="Enclosure, front view"></td>
    <td width="33%"><img src="docs/3d/enclosure-inside.png" alt="Enclosure, rear view without the back panel"></td>
    <td width="33%"><img src="docs/3d/enclosure-side.png" alt="Enclosure, side view"></td>
  </tr>
  <tr>
    <td align="center"><sub>Front: screen window, buttons, LED, vents, PIR opening</sub></td>
    <td align="center"><sub>Inside, back panel removed: mounting posts and screw bosses</sub></td>
    <td align="center"><sub>Side: power button and cable entry</sub></td>
  </tr>
</table>

- **Size**: about 150 × 70 × 70 mm. The front is slanted so the screen faces the user on a desk.
- **Ventilation**: vent slots on the front and on top let room air reach the sensors.
- **Back panel**: screwed in place, so the box can be closed for good.
- **Files**: in [`hardware/enclosure/`](hardware/enclosure/).
  - STL files for printing: body, back panel and button caps. GitHub shows STL files in an interactive 3D viewer, so click one to rotate it.
  - A STEP file for editing in any CAD tool.

## How each value is measured

The sensors are sampled continuously, averaged every minute, corrected, then uploaded. Raw values are uploaded too, so any correction can be redone later in the database.

### Temperature, humidity, pressure (BME280)

- The BME280 runs in **forced mode**: it takes one measurement on demand, so the sensor doesn't warm itself up.
- **Self-heating correction.** Inside a closed box, the ESP32, the screen and above all the MQ135 heater warm the air around the sensor. I measured it by switching the station off for about an hour (so everything cooled to room temperature), then switching it back on and fitting the curve:

  `T_room = T_raw − G · (1 − e^(−t/τ)) + offset`

  The fit gave **G ≈ 1.4 °C** and **τ ≈ 15 min** with WiFi power saving on (about 2.0 °C with WiFi always on). After a warm reboot (where the box is still warm) the full correction applies at once. G, τ and the offset can be changed remotely.
- **Humidity** is recalculated for the corrected temperature with the Magnus formula: the amount of water vapour is the same, only the temperature differs.
- **Pressure** is reduced to sea level using the altitude, and compared on the dashboard with the official value from Open-Meteo.

### Air quality (MQ135)

The MQ135 is a cheap metal-oxide sensor. Its resistance drops when reducing gases are present: VOCs, alcohol, ammonia, and indirectly CO₂ through the air people breathe out. It **can't tell these gases apart**, so the station gives a **relative index** rather than a concentration in ppm:

1. **Rs** = (Vc / V_AO − 1), proportional to the sensor resistance. It is compensated for temperature and humidity with the curves from the datasheet.
2. **R0**, the reference, is the **best hour of the last 72 hours** (the highest hourly mean Rs). This is usually a moment when the room was empty or the window was open. It is stored in flash memory so it survives reboots.
3. **Index = R0 / Rs × 100**. So 100 means "as clean as the best recent hour".
   - Above 130 counts as "fair": the LED turns orange.
   - Above 180 counts as "ventilate": the LED blinks red.
   - The thresholds have hysteresis so the status doesn't flicker.
4. After a cold start, the heater needs time to stabilise. The index is shown after 3 minutes, but the reference isn't updated for the first 30 minutes.

The dashboard also shows an **estimated CO₂** (`420 ppm × (index/100)²`). It's only a trend indicator, not a measurement: a real CO₂ value needs an NDIR sensor (see [Possible improvements](#possible-improvements)).

### Noise (KY-037)

- The microphone output is sampled continuously in **250 ms windows**. The **peak-to-peak amplitude** of each window is the sound level, in raw ADC units, **not** calibrated dB.
- The **noise floor** is the lowest 1-minute average over the last hour: it captures background sounds such as a fan, a PC or the street. Labels are relative to it: *quiet* below floor + 25, *activity* in between, *loud* above floor + 200.
- **Loud events**: 250 ms windows more than 150 above the floor are counted, for example "loud noises last night".

### Presence (HC-SR501)

- Each minute, the station records how many motion detections happened and how long ago the last one was. The dashboard turns this into a **room occupancy** percentage.
- I validated it during a known 2-hour absence: zero false detections.
- The sensor ignores its first minute after power-on, while the PIR settles.

### Window openings

- There is no window sensor. An opening is **inferred** from the data: a temperature drop of at least 0.4 °C within 10 minutes, usually with a sudden improvement of the air index.
- This is computed in SQL on the server (`window_events()`) and drawn as blue bands on the charts.

## Software architecture

```mermaid
flowchart LR
  subgraph Station["ESP32 station"]
    SENS["Sensors"] --> FW["Firmware<br/>(FreeRTOS tasks)"]
    FW --> UI["OLED + RGB LED"]
  end
  FW -- "HTTPS POST, 1 row/min<br/>+ write key header" --> DB[("Supabase<br/>Postgres")]
  DB -- "station_config<br/>(read hourly)" --> FW
  STO[("Supabase Storage<br/>public 'firmware' bucket")] -- "version.txt + firmware.bin" --> FW
  PC["Developer PC<br/>PlatformIO env:cloud"] -- "cloud_upload.py<br/>(secret key, local only)" --> STO
  WEB["Static dashboard<br/>(any static host)"] -- "read-only REST + RPC" --> DB
  WEB -- "weather + air quality" --> OM["Open-Meteo API"]
```

### Firmware (C++ / Arduino on ESP32, PlatformIO)

The firmware is split into FreeRTOS tasks:

| Task | Core | What it does |
|---|---|---|
| `sensorTask` | 0 | Continuous microphone sampling (250 ms windows) and MQ135 reading with automatic ADC attenuation |
| `ledTask` | 0 | RGB LED animations; it keeps working even while the WiFi portal is blocking |
| `netTask` | 0 | Uploads queued measurements in batches over HTTPS and fetches the remote settings every hour |
| `loop` | 1 | BME280, display, buttons, WiFi management, per-minute processing, update checks |

Other parts of the firmware:

- **WiFi setup**: on first boot (or with LEFT + RIGHT held for 5 s), the station opens a WiFi access point called `Atmotech-Setup` with a configuration page ([WiFiManager](https://github.com/tzapu/WiFiManager)). The station name and altitude are set there too.
- **Time**: from NTP, with automatic daylight-saving time.
- **Updates**:
  - **Cloud**: the station checks `version.txt` in the storage bucket 2 minutes after connecting, then every 6 hours, or on demand from the settings menu. It downloads the binary into the inactive OTA partition and reboots.
  - **Anti-loop**: at most 3 automatic attempts per version.
  - **Rollback**: after 5 crash-reboots in a row, each within 30 minutes of boot, the station switches back to the previous partition.
  - **Local**: ArduinoOTA over the local network.
- **Persistence**: settings and the 72-hour air-reference ring live in NVS (flash memory).

### Backend (Supabase)

- **`measurements` table**: one row per minute, with corrected values, raw values and diagnostics.
- **Row-level security**:
  - anyone can **read** (the dashboard is public);
  - only a request that carries the station's write key in an `x-atmotech-key` header can **insert**;
  - nobody can update or delete with the public keys.
- **SQL functions** for the dashboard:
  - `series()` aggregates measurements into time buckets, so the browser never downloads thousands of rows;
  - `window_events()` detects window openings;
  - `reboots()` lists reboots with their cause;
  - `stations()` lists the active stations.
- **`station_config` table**: the remote settings. Edit it in the Supabase Table Editor; the station reads it every hour.

**Which key goes where**

| Key | Where it lives | What it allows |
|---|---|---|
| Publishable / anon key | Station and website | Read, plus insert only together with the write key |
| Write key (random string) | Station (`secrets.h`) and the RLS policy | Insert measurements |
| Secret / service_role key | Developer PC only (`secrets.ini`) | Upload firmware to storage |

## On-device interface

The yellow band at the top of the screen shows the title, WiFi status and time. Use the **left/right** buttons to switch screens and **down** to act on the current screen:

| Screen | Content |
|---|---|
| Home (always on) | Name, WiFi, large clock, date, temperature, humidity, air status. It shifts by 1 pixel every minute to avoid OLED burn-in. |
| Climate | Temperature, humidity, sea-level pressure, current self-heating correction |
| Air | Air status, index with a bar and thresholds, reference type, raw voltage |
| Sound | Current level vs noise floor |
| Presence | Time since last motion, occupancy over the last hour |
| Chart 2H | 2-hour mini chart of temperature, humidity, air index or sound (down = next) |
| Network | WiFi network, IP address, signal, last upload, firmware version, upload queue |
| Settings | Calibrate air reference, automatic reference, temperature ±0.1 °C, LED brightness, check for update, WiFi setup |

At night (default 22:00 → 6:00) the screen and the alert LED switch off. The first button press only wakes the screen, for 2 minutes.

## How I built it, step by step

1. **Testing each module on a breadboard.** Each module was first brought up on its own with small test sketches: I²C scanner, BME280 + OLED, MQ135, buttons and screen. Two design constraints came out of this stage: the 5 V MQ135 output needs a voltage divider, and the analog sensors must use ADC1 pins because ADC2 is unavailable while WiFi is on.
2. **Firmware.** I wrote the measurement loop first, then the screens and buttons, then WiFi, the upload queue and the database. FreeRTOS tasks keep the microphone sampled continuously while the network does slow HTTPS requests.
3. **Enclosure.** I modelled the box in CAD with a slanted front for the screen, cut-outs for the buttons, LED, PIR dome, power button and cable, and vent slots. Then I 3D-printed it.
4. **Wiring and assembly.** A perfboard carries the shared power rails, and the modules are wired point to point. The back panel is screwed shut. Since the USB port can't be reached once the box is closed, the over-the-internet update had to work **before** closing it.
5. **Backend and dashboard.** I set up a Supabase project with an RLS policy that only lets the station write, SQL functions for the charts, and a static page with Chart.js. The outdoor comparison comes from the free Open-Meteo API.
6. **Calibration with real data.** After a few days of data I exported it and analysed it in Python (pandas, curve fitting):
   - **Self-heating**: an off/on test gave the exponential model above.
   - **MQ135 reference**: the first version took its reference once and it got stuck at a moment when the window was open, which inflated the index by about 45 %. This led to the 72-hour rolling reference.
   - **PIR**: checked against a known absence.
   - **Noise floor**: the background level turned out to change in steps over the day, which led to the floor-relative labels.
   - **Reboots**: the firmware now logs their cause. This exposed two problems, described in the next section.
7. **Iterating remotely.** Firmware 1.2 added the corrections, the remote settings table, the rollback safety net and the redesigned dashboard. All of it was installed over the internet with the box closed.

## Getting started

### 1. Database (Supabase, free plan)

1. Create a Supabase project.
2. Generate a random write key, for example with `openssl rand -hex 16`.
3. Open [`supabase/setup.sql`](supabase/setup.sql), replace `CHANGE_ME_WRITE_KEY` with your key, then run the whole file in **SQL Editor**.
4. Note your **project URL** and **publishable key** (Project Settings → API).

### 2. Firmware (PlatformIO)

1. Copy `firmware/include/secrets.example.h` to `firmware/include/secrets.h` and fill in:
   - the Supabase URL,
   - the publishable key,
   - the write key (the same as in `setup.sql`),
   - an OTA password.
2. Copy `firmware/secrets.example.ini` to `firmware/secrets.ini`. The secret key in it is only needed for cloud updates.
3. Adjust the pins and the time zone in `firmware/include/config.h` if needed.
4. Flash over USB with `pio run -e usb -t upload`, with the station's power switch OFF so the board is powered only by the USB cable.
5. On first boot, connect to the **`Atmotech-Setup`** WiFi network with a phone and choose your WiFi. You can also set a station name and altitude there.

### 3. Dashboard

1. Copy `site/config.example.js` to `site/config.js`.
2. Fill in the URL and publishable key. Optionally add `lat`/`lon` for the outdoor weather.
3. Deploy the `site/` folder to any static host (Netlify, GitHub Pages, …).

Without `config.js`, the page runs in **demo mode** with made-up data, which is handy to try it out.

### 4. Updates without a cable

- Bump `FW_VERSION` in `config.h`, then run `pio run -e cloud -t upload`.
- The station installs the new version within 6 hours, or immediately from Settings → Update.

### 5. Remote settings

- Add a row for your station in the `station_config` table. The station ID (`atmotech-xxxxxx`, from the ESP32 MAC address) is in the `station` column of `measurements` and in the dashboard footer.
- Any column left empty keeps the station's own value.

## Repository layout

```
firmware/                 PlatformIO project (ESP32, Arduino core 2.0.17)
  src/main.cpp            all the firmware
  include/config.h        pins, thresholds, timings
  include/secrets.example.h
  secrets.example.ini
  tools/cloud_upload.py   publishes firmware.bin + version.txt to Supabase Storage
supabase/setup.sql        tables, row-level security, SQL functions
site/                     static dashboard (index.html, Chart.js, config.example.js)
hardware/enclosure/       STL (print) and STEP (edit) files of the enclosure
docs/                     photos, 3D renders, dashboard screenshots
```

## Limitations and lessons learned

- **The MQ135 isn't a CO₂ sensor.** It reacts to many gases at once, drifts with temperature and humidity, and needs a long warm-up. A self-calibrating relative index is the most honest thing it can give.
- **The air reference matters.** Taking it at the wrong moment, such as while airing the room, skews every reading after it. A rolling window of several days works much better.
- **A closed box measures itself.** The ESP32 and especially the MQ135 heater add 1.4 to 2 °C. Correcting it in software works, but separating the sensor thermally would be better.
- **Power quality shows up everywhere.** A worn USB-A plug caused brownout reboots, and its changing contact resistance also caused **steps in the microphone noise floor**: electrical ripple, not sound. Logging the reset reason was what made this visible. The fix is hardware: a sound connector, and ideally a bulk capacitor.
- **Busy loops and the watchdog.** Continuous ADC sampling on core 0, combined with back-to-back TLS handshakes on the same core, can starve the idle task and trigger the task watchdog about once an hour. The fix (move the network task to core 1, make the sampling yield) is planned for the next version.
- **The microphone is relative.** The KY-037 gives no calibrated dB SPL, only levels relative to the room's own background.
- **A PIR sees motion, not presence.** Someone sitting very still isn't detected.
- **TLS certificates aren't verified** (`setInsecure()`). This is acceptable for non-sensitive hobby data, but a weakness for the update channel.
- **Plan updates before closing the box.** Without a USB port, the update path, the anti-loop guard and the rollback had to be correct before the box was closed for good.

## Possible improvements

> These are ideas, not commitments.

- **Real CO₂**: add a Sensirion SCD40/SCD41 (NDIR, I²C) on the existing bus. It would also give a ground truth to calibrate the MQ135 index against.
- **Particulate matter**: add a PM2.5/PM10 sensor (e.g. Sensirion SPS30 or Plantower PMS5003), to compare with the outdoor PM2.5 the dashboard already shows.
- **Better power input**: a USB-C socket (with 5.1 kΩ CC resistors) and a 470–1000 µF capacitor on the 5 V rail, plus logging of the supply voltage.
- **Thermal redesign**: move the BME280 into a separate vented chamber, or onto a short external lead away from the MQ135 heater.
- **Fix the hourly watchdog resets**: move the network task to core 1 and make the ADC sampling cooperative.
- **Smarter air index**:
  - make the thresholds tunable from `station_config`;
  - use a percentile-based reference;
  - classify events by the shape of the curve: slow overnight build-up, short spikes such as a deodorant, ventilation.
- **Secure settings page**: sign in on the dashboard (Supabase Auth, sign-ups disabled) to edit `station_config` from the browser instead of the Supabase console.
- **Notifications**: a push or email alert when the room needs ventilating or the humidity stays high.
- **Home Assistant / MQTT** integration.
- **Signed firmware or certificate pinning** for the update channel.
- **Multi-room**: the database and the dashboard already support several stations; a second station would make room-to-room comparisons possible.

## Credits and license

- **Libraries**:
  - [Adafruit BME280, SSD1306 and GFX](https://github.com/adafruit);
  - [WiFiManager](https://github.com/tzapu/WiFiManager);
  - [Chart.js](https://www.chartjs.org/) (MIT, bundled in `site/`).
- **Outdoor weather and air quality**: [Open-Meteo.com](https://open-meteo.com/) (CC BY 4.0).
- **Backend**: [Supabase](https://supabase.com/).

The project is released under the [MIT License](LICENSE).
