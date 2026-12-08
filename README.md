# RTK Rover and Station

PlatformIO firmware for ESP32-S3 + u-blox ZED-F9P providing centimeter-level GNSS positioning. One codebase, two compile-time modes:

- **Stationary (Base Station)** -- uses a known fixed position (or survey-in) to generate RTCM corrections broadcast to one or more NTRIP casters simultaneously, while publishing position metrics via MQTT.
- **Rover (Mobile Unit)** -- receives NTRIP RTK corrections and feeds them to the ZED-F9P for cm-level accuracy. Runs on either a headless ESP32-S3 devkit or an ESP32-2432S028 USB-C "CYD" with a full 320x240 touchscreen HUD (preset A/B/C/D registers, live ↔/↕ distance to selected preset).

Both modes share: ZED-F9P I2C driver, multi-AP WiFi manager, NTP sync, MQTT telemetry over TLS (`iot.katatai.com:8883`), and a status LED (NeoPixel on S3, three-GPIO RGB on CYD).

## Hardware

| Component | Module | Link |
|-----------|--------|------|
| MCU (S3) | ESP32-S3-WROOM1 N16R8 Dev Board | [<img src="docs/images/esp32-s3.webp" width="80">](https://www.aliexpress.com/item/1005006418608267.html) |
| MCU (CYD, rover-only) | ESP32-2432S028 USB-C "Cheap Yellow Display" (ESP32-WROOM-32, 320x240 ILI9341, XPT2046 touch, onboard RGB LED) | -- |
| GNSS | ZED-F9P Development Board (URTK1.2, I2C, SDA=GPIO 8/22, SCL=GPIO 9/27, 400 kHz) | [<img src="docs/images/zed-f9p.webp" width="80">](https://www.aliexpress.com/item/1005007991451892.html) |
| Antenna | Multi-band GNSS Antenna (L1/L2/L5, GPS/Galileo/GLONASS/BeiDou, SMA) | [<img src="docs/images/gnss-antenna.webp" width="80">](https://www.aliexpress.com/item/1005006699317206.html) |
| Status LED | NeoPixel on GPIO 48 (S3) / active-LOW RGB on GPIO 4/16/17 (CYD) | -- |

### GNSS board notes (URTK1.2)

The linked breakout is silkscreened `URTK1.2` and carries a `ZED-F9P-01B-01` module (u-blox HPG firmware family).

- **Power:** 5V via USB-C (`J1`) or the `5V` pad through an onboard LDO, **or** 3V3 directly on the `3V3` pad (bypasses the LDO -- use this when hosting from a 3V3-only MCU rail). Do not drive both simultaneously.
- **I2C:** slave address `0x42` (u-blox factory default). Pull-ups are populated on the breakout.
- **Backup battery:** onboard rechargeable MS621FE retains ephemeris/almanac and RTC -- hot-start TTFF ~1-2 s vs. ~30 s cold after brief power loss.
- **Onboard status LEDs:** `PWR`, `PPS`, `RTK`, `FENCE` -- verify power, 1 PPS pulse, and RTK fix without a serial monitor. Handy for field bring-up.
- **Antenna connectors:** `J2` SMA through-hole and `J4` u.FL/IPEX. The linked antenna uses SMA.
- **Configuration:** the USB-C port enumerates as USB CDC (`/dev/ttyACM0` on Linux); [u-blox u-center](https://www.u-blox.com/en/product/u-center) connects directly to configure update rate, constellations, and output protocols. Settings persist in the module's flash and battery-backed RAM -- no MCU needed.
- **Protocols used by this firmware:** UBX (telemetry + RTCM push) and RTCM3 (corrections in/out). NMEA is available but not consumed.

## Quick Start

### 1. Clone and configure secrets

```bash
git clone https://github.com/olivernadj/rtk-rover-and-station.git
cd rtk-rover-and-station
cp src/secrets.h.example src/secrets.h
cp src/secrets.cpp.example src/secrets.cpp
```

Edit `src/secrets.cpp` with your WiFi credentials, MQTT broker, and NTRIP caster details.

You also need to copy the config file:
```bash
cp src/config.h.example src/config.h
```
Edit `src/config.h` to set your base station coordinates and other site-specific constants.

### 2. Build and flash

```bash
pio run -e stationary -t upload   # Base station (ESP32-S3)
pio run -e rover -t upload        # Rover on ESP32-S3 devkit (headless + NullDisplay)
pio run -e rover-cyd -t upload    # Rover on ESP32-2432S028 CYD with touchscreen HUD
pio run -e stationary-bench -t upload  # Bench rig: stationary on a bare S3, no ZED-F9P (see below)
pio device monitor --baud 115200  # Serial monitor
```

## Architecture

Mode is selected at compile time via `build_flags` in `platformio.ini` (`-D MODE_STATIONARY` or `-D MODE_ROVER`). Mode-specific code is guarded with `#ifdef`.

**Design pattern:** Cooperative multitasking in Arduino `loop()`. Each module exposes a non-blocking `update()` call. Reconnections use `Ticker` one-shot timers.

### Data flow

```
                    Both modes
                    ----------
ZED-F9P (I2C) --> gnss.cpp --> metrics.cpp --> mqtt_manager.cpp --(TLS)--> MQTT broker

                    Stationary only
                    ----------------
ZED-F9P (RTCM) --> gnss.cpp (processRTCM callback) --> ntrip_broadcaster.cpp --(TCP or TLS)--> NTRIP caster(s)

                    Rover only
                    ----------
NTRIP caster --> ntrip_client.cpp --> ZED-F9P (pushRawData)
```

### Source files

| File | Mode | Purpose |
|------|------|---------|
| `main.cpp` | both | Setup + cooperative loop |
| `config.h` | both | Compile-time constants |
| `secrets.h` / `.cpp` | both | Credentials (gitignored) |
| `gnss.h` / `.cpp` | both | ZED-F9P I2C driver; stationary enables RTCM output via `processRTCM` callback |
| `metrics.h` / `.cpp` | both | JSON payload formatter (stack buffer, no heap) |
| `wifi_manager.h` / `.cpp` | both | Multi-AP WiFi with Ticker reconnect |
| `mqtt_manager.h` / `.cpp` | both | ESP-IDF `esp_mqtt` over TLS: status topic + last will, planned disconnect, auth back-off |
| `ca_bundle.h` | both | Root CAs (ISRG X1/X2, Root YE/YR) for MQTT and NTRIP TLS |
| `clock_sync.h` | both | `clockIsSet()`: NTP gate for TLS and metrics |
| `status_led.h` / `.cpp` | both | NeoPixel blink state machine |
| `ntrip_broadcaster.h` / `.cpp` | stationary | NTRIP v1 SOURCE protocol, simultaneous multi-caster RTCM broadcast (plain TCP or TLS per caster) |
| `gnss_mock.h` / `.cpp` | bench | Fake GNSS data + RTCM3 generator (`-D GNSS_MOCK`, `env:stationary-bench` only) |
| `ntrip_client.h` / `.cpp` | rover | NTRIP correction client |
| `display.h` | rover | `IDisplay` abstract interface + `NullDisplay` default |
| `logger.h` | both | Header-only dual-backend logging (Serial + MQTT) |
| `ota_updater.h` / `.cpp` | both (opt-in) | Poll-based OTA firmware updater (requires `-D OTA_ENABLED`) |

## Configuration

All compile-time constants live in `src/config.h`: I2C pins, GPS sample interval, MQTT topic, NTRIP timeouts, LED timing, buffer sizes, and fixed base station coordinates.

### Secrets

`secrets.h` declares extern symbols; `secrets.cpp` defines the values. This split avoids multiple-definition linker errors.

**MQTT secrets (both modes):** `MQTT_HOST` (`iot.katatai.com` -- connect by name, the broker routes on SNI), `MQTT_PORT` (8883, TLS only), `MQTT_USER` (`rtk`), `MQTT_PASSWORD`.

**Stationary secrets:** WiFi credentials, `NtripCasterConfig NTRIP_CASTERS[]` array (host, port, mountpoint, user, password, tls -- one entry per caster). `tls = true` uses `WiFiClientSecure` verified against `ca_bundle.h`; use it for iot.katatai.com:2102. Never send an encoder password to a plain-TCP port of a caster that offers TLS. A `#ifdef BENCH_BUILD` block holds the bench rig's own caster list (test mountpoint only).

**Rover secrets:** WiFi credentials, single NTRIP caster fields. iot.katatai.com:2101 is plain TCP and needs no login: leave `NTRIP_USER` empty and no `Authorization` header is sent.

**OTA secrets** (when `OTA_ENABLED`): `OTA_USER` and `OTA_PASSWORD` for HTTP Basic Auth against your OTA server.

### Fixed position vs. survey-in

Set `USE_FIXED_POSITION = true` in `config.h` to skip survey-in and use known coordinates (recommended for permanent installations). Coordinates use ZED-F9P raw units: lat/lon in degrees x 10^-7, altitude in mm above ellipsoid.

Example (Stonehenge):
```cpp
constexpr int32_t  FIXED_LAT     = 511788630;   // 51.1788630°
constexpr int32_t  FIXED_LON     = -18262170;   // -1.8262170°
constexpr int32_t  FIXED_ALT_MM  = 102000;      // 102.000 m
```

## Status LED

Blink burst every 5 seconds, highest priority first:

| Pattern | Meaning |
|---------|---------|
| Red 2x | GNSS I2C error |
| Red 1x | WiFi disconnected |
| Yellow 1x | NTP not synced |
| Yellow 2x | NTRIP down |
| Yellow 3x | MQTT down |
| Blue 1x | All systems OK |

Status changes are logged (serial + MQTT):
```
[STATUS] OK (wifi=1 gnss=1 ntp=1 mqtt=1 ntrip=1)
```

If the status stays non-OK for `HEALTH_REBOOT_TIMEOUT_MS` (15 min), the device closes its casters, publishes MQTT `offline` and reboots. OTA keeps polling every `OTA_CHECK_INTERVAL_MS` in between, so a faulty build can always be replaced over the air.

## MQTT

TLS to `iot.katatai.com:8883` (ESP-IDF `esp_mqtt`, MQTT 3.1.1, clean session, keepalive 60 s, user `rtk`, client id = hostname). The client starts only after NTP sync (certificate dates) and reconnects by itself; after `Not authorized` it backs off for 5 minutes.

| Topic | QoS | Retain | Payload |
|---|---|---|---|
| `mqtt/metrics/v2` | 0 | no | Metrics JSON (below), only once the clock is set |
| `mqtt/logs/v<fw>/<mode>/<hostname>` | 0 | no | `logMsg()` lines |
| `mqtt/status/<mode>/<hostname>` | 1 | yes | `online` on every connect; `offline` before a planned disconnect (OTA, health reboot) and as the last will (power/WiFi loss: broker publishes it after ~90 s) |

### Metrics

Published to `mqtt/metrics/v2` as JSON:

```json
{"metric_type":"gauge","samples":{"lat":"511788630","lat_hp":"42","long":"-18262170","long_hp":"-15","alt":"102000","corr_age":"0","siv":"24","fix_type":"3","carr_soln":"2","wifi_rssi":"-52","corr_count":"142"},"timestamp":1775400000,"client":"rtk-stationary","labels":{"device":"esp32s3-74696F","mode":"stationary","fw_version":"0.12.1","wifi_ssid":"MyNetwork","project":"GPS"}}
```

| Field | Location | Description |
|-------|----------|-------------|
| `lat`, `long` | samples | degrees x 10^-7 (e.g. 511788630 = 51.1788630) |
| `lat_hp`, `long_hp` | samples | high-precision digits (x 10^-9, int8 range) |
| `alt` | samples | mm above ellipsoid |
| `corr_age` | samples | Stationary: seconds since last RTCM push to caster. Rover: seconds since last RTK-corrected position |
| `siv` | samples | Satellites in view |
| `fix_type` | samples | 0=none, 3=3D, 5=time-only |
| `carr_soln` | samples | 0=none, 1=float RTK, 2=fixed RTK |
| `wifi_rssi` | samples | WiFi signal strength in dBm |
| `corr_count` | samples | Monotonic counter of RTCM corrections sent (stationary) or received (rover) |
| `device` | labels | Hostname (MAC-derived, e.g. esp32s3-314A2C) |
| `mode` | labels | "stationary" or "rover" |
| `fw_version` | labels | Firmware version from CHANGELOG.md |
| `wifi_ssid` | labels | Connected WiFi access point name |

## Rover on the CYD (`env:rover-cyd`)

An alternate rover host targeting the **ESP32-2432S028 USB-C** "Cheap Yellow Display" (plain ESP32-WROOM-32 + 320x240 ILI9341 TFT + resistive XPT2046 touch + onboard active-LOW RGB LED). Ships a full interactive HUD; the ESP32-S3 rover env is unchanged and still supported.

**Heap note (0.14.0):** the CYD has no PSRAM. MQTT over TLS adds one TLS session (~40-50 KB of internal heap while connected) plus the 6 KB esp_mqtt task stack; NTRIP stays plain TCP (iot.katatai.com:2101), so no second session. `display->init()` runs before WiFi/MQTT so the HUD sprite still gets its contiguous block; check `[MQTT] Connected ... (heap free=... largest=...)` in the log on the first boot.

**Partitions + OTA (0.16.0):** `env:rover-cyd` uses `board_build.partitions = min_spiffs.csv`: two 0x1E0000 (1.875 MB) OTA app slots instead of the stock 0x140000 (the 0.16.0 binary is ~1.16 MB, which would be ~88 % of the old slot). `nvs` stays at 0x9000/0x5000, so the saved presets survive; nothing uses SPIFFS. The first 0.16.0 flash must be a normal USB `pio run -e rover-cyd -t upload` (it writes the new partition table) -- **never `erase_flash`**, that wipes the presets. After that the CYD updates over the air: **one** manifest check (key `rover-cyd`) per boot while the boot screen is up, once WiFi + time are ready; MQTT starts after it (so only one TLS session at a time; see the `[OTA] Heap at manifest check` line). A failed check shows `[SKIP]` and is not retried until the next boot.

### Wiring

GNSS I2C comes out on the CYD's **CN1** header (not P3 -- P3's `IO35` is input-only and can't drive SDA):

| CN1 pin | -> | URTK1.2 pad |
|---------|----|-------------|
| `GND`   | -> | `GND` |
| `IO22`  | -> | `SDA` |
| `IO27`  | -> | `SCL` |

The URTK1.2 ZED-F9P is fine on its own 5V USB-C for power (dedicated phone charger works); share only `GND + SDA + SCL` with the CYD so WiFi noise from the CYD rail doesn't ride into the ZED's supply.

### Boot screen + accuracy gate

At power-up the CYD shows a Linux-style boot log (GLCD 6x8 font, design reference [docs/boot-screen-drafts.html](docs/boot-screen-drafts.html)), one line per stage, updated in place: `GNSS`, `WiFi`, `Time`, `Update`, `MQTT`, `NTRIP`, `Satellites`, `RTK float`, `RTK fixed` with `[ OK ]` green, `[WARN]` yellow, `[FAIL]` red, `[SKIP]` grey, `[ .. ]` cyan. The failing line is the cue (colour + value, e.g. `[FAIL] NTRIP  ERROR - Bad Password, retrying`, over-limit hAcc/vAcc in yellow); the bottom line names the first unmet gate condition and the time since boot. `Update` and `MQTT` never block; `Time` is only needed for OTA/MQTT TLS.

The HUD appears when the **accuracy gate** has held for 2 s (`ACC_GATE_*` in `config.h`): RTK fixed, correction age < 10 s, hAcc <= 2.0 cm, vAcc <= 3.0 cm, fresh 4 Hz PVT data. It is evaluated on the live solution (never the cached last-RTK position). If the gate is lost during operation the HUD stays (no layout jump), the numbers blank at once (`--.--`) and a red bar names the failing item (`NOT ACCURATE · RTK FLOAT`, `NOT ACCURATE · vAcc 4.1 cm`, `NOT ACCURATE · CORRECTIONS 12 s`); they return after the gate holds 2 s again. The boot screen only comes back after a reboot.

### HUD layout

- **Header** -- WiFi bars + SSID + RSSI, NTRIP status dot (green when corrections are flowing), local clock (`LOCAL_TZ` in `config.h`)
- **Pill (`A/B/C/D`)** -- background color encodes RTCM correction freshness: green <5 s, amber <15 s, red beyond
- **Target + current cells** -- selected preset's saved coords next to the live rover coords
- **Hero `↔/↕` band** -- horizontal + vertical distance from the rover to the selected preset, from the average of the last 2 positions (0.5 s at 4 Hz, one sample per new position). `↕` is signed: positive = rover above the reference, negative = below
- **Stats row** -- total SATS, AGE (RTCM correction age, color-coded like the pill), DOP
- **Button row** -- four buttons A/B/C/D with three visual states: empty outline (no saved position), filled (saved), accent ring (selected)

### Interaction

- **Tap** `A`/`B`/`C`/`D` -> select that register (pill letter, target cell, hero band all retarget)
- **Long-press** (>= 700 ms) `A`/`B`/`C`/`D` -> save the rover's current position (average of the accurate positions of the last 10 s) into that slot; button flashes accent-filled as confirmation. Ignored while the gate does not hold
- Saved presets persist across reboot (NVS `rover-pres` namespace)
- When the gate first passes and slot `A` is empty, it is auto-populated so the delta band has something to show immediately

### Build + flash

```bash
pio run -e rover-cyd -t upload --upload-port /dev/ttyUSB0
```

Never add `-t erase` / `erase_flash`: the presets live in NVS.

Bench-test without a ZED attached by uncommenting `-D CYD_FAKE_STATE` in the env's `build_flags`: the boot stages advance on a timer, the gate passes after ~19 s, a simulated vAcc excursion every 45 s shows the red bar, and `display_cyd.cpp`'s rotator cycles `selected`, `corr_age`, and delta values on the HUD. The real OTA check is skipped in that build. (Without a ZED the real GNSS stays in error, so the health watchdog still reboots after 15 min.)

## Adding a Display Driver (Rover)

1. Create `src/display_<name>.h` subclassing `IDisplay` from `src/display.h`
2. Implement `void init()` and `void update(const GnssData& data)`. Interactive drivers can also override `selectPreset(uint8_t)` and `savePreset(uint8_t)` (both default to no-op)
3. In `src/main.cpp`, replace `NullDisplay` with your driver instance -- guard with `#ifdef BOARD_<name>` if you're adding a new env

## OTA (Over-The-Air) Updates

OTA is opt-in. Add `-D OTA_ENABLED` to `build_flags` in `platformio.ini` to enable it. Without this flag, zero OTA code is compiled.

When enabled, the base station polls a manifest URL every 5 minutes over HTTPS with Basic Auth; rovers check once per boot (while the boot screen is up). Manifest keys: `stationary`, `rover`, `rover-cyd`. If the firmware version has changed, it closes its NTRIP connections, publishes MQTT `offline` and stops the MQTT client (planned disconnect, frees the TLS heap), streams the new binary directly to flash using an internal SRAM IO buffer, shuts down WiFi to ensure exclusive SPI bus access, verifies the image hash, and reboots automatically. Each check logs the internal heap (`[OTA] Heap at manifest check: free=... largest=... min=...`).

Configure the server URL in `src/config.h` and credentials in `src/secrets.cpp`. See [docs/OTA.md](docs/OTA.md) for full instructions on setting up your own OTA server.

## Bench rig (`env:stationary-bench`)

Stationary firmware for a bare ESP32-S3 with no ZED-F9P, for testing MQTT, NTRIP and OTA end to end:

- `-D GNSS_MOCK` (`src/gnss_mock.cpp`): fake TIME-mode data near the real base (fix_type 5, carr_soln 0, siv ~24, small jitter) and valid RTCM3 at 1 Hz into the broadcaster's ring buffer: 1006 (antenna position), 1029 (text with a sequence number) and 1230 every 5 s, ~150 B/s. The 1029 padding matters: the caster relays a ~30 B/s source only in ~3 s bunches.
- `-D BENCH_BUILD`: the bench caster list from `secrets.cpp` (a test mountpoint such as `BENCH1`, **never** the production mountpoint: one base per mountpoint) and the bench OTA manifest `firmware/bench/manifest.json`.

Neither flag is in `env:stationary`; with them absent the production image is unchanged. Check the stream with the hand-off tools in `mqtt-monitoring/deploy/swarm/clients/rtk`: `uv run mock_rover.py --mountpoint BENCH1 --duration 120` (expect 0 gaps) and `uv run watch.py`.

## Measured Accuracy

Tested 2026-04-08 with rover antenna stationary, ~261 cm from the base station antenna. 74 samples over 20 minutes, RTK Fixed (carr_soln=2) 100% of the time, 30--32 satellites, correction age 0s.

### Horizontal (relative to mean position)

| Metric | Value |
|--------|-------|
| Std dev (2D) | 0.34 cm |
| CEP50 (50% of points within) | 0.26 cm |
| CEP95 (95% of points within) | 0.63 cm |
| Max error | 0.70 cm |

### Vertical (relative to mean altitude)

| Metric | Value |
|--------|-------|
| Std dev | 0.64 cm |
| 95th percentile | 1.34 cm |
| Max error | 2.06 cm |
| Total range | 3.6 cm |

Sub-centimeter horizontal precision, ~1.3 cm vertical (95%). Vertical error is roughly 2x horizontal, which is typical for GNSS.

## Dependencies

| Library | Version |
|---------|---------|
| [SparkFun u-blox GNSS v3](https://github.com/sparkfun/SparkFun_u-blox_GNSS_v3) | >= 3.1.13 |
| ESP-IDF `esp_mqtt` | built into Arduino-ESP32 2.x |
| [Adafruit NeoPixel](https://github.com/adafruit/Adafruit_NeoPixel) | >= 1.12.0 |

## License

MIT
