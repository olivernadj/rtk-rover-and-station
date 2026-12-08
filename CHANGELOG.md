# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [0.16.2] - 2026-12-08

Rover accuracy gate tuning. The base station only picks up the version.

### Changed
- Rover accuracy gate: correction age limit raised from 5 s to 10 s (`ACC_GATE_CORR_AGE_S` in `config.h`; update local copies). In the field the 5 s limit raised `NOT ACCURATE · CORRECTIONS 5 s` about every 4–5 minutes. The phone hotspot delivers corrections in bursts with gaps of a few seconds, while the ZED-F9P stayed RTK fixed throughout. A laptop NTRIP client on the same mountpoint saw no gaps

## [0.16.1] - 2026-12-08

First over-the-air update of the field CYD. The base station only picks up the version.

### Changed
- CYD: the header clock and the boot screen `Time` line show local time (`LOCAL_TZ` in `config.h`, POSIX TZ string, default `CET-1CEST,M3.5.0,M10.5.0/3`; DST is automatic). The boot line names the zone (`CET` / `CEST`). Metrics, logs and RTCM stay UTC. New `config.h` constant: add `LOCAL_TZ` to local copies

## [0.16.0] - 2026-12-08

Rover release for the field CYD (USB-flashed once, then updated over the air): OTA on both rovers, 4 Hz navigation, an accuracy gate in front of the HUD and a Linux-style boot screen. The base station only picks up the version (it keeps 1 Hz, 5-minute OTA polling and its watchdog rules).

### Added
- Rover OTA (`-D OTA_ENABLED` in `[env:rover]` and `[env:rover-cyd]`). Manifest keys: `stationary`, `rover` (ESP32-S3), `rover-cyd` (`MODE_ROVER` + `BOARD_CYD`). The rover checks **once per boot**, only while the boot screen is up (accuracy gate not passed yet), after WiFi and the clock are ready; MQTT starts only after that check, so the CYD never holds two TLS sessions at once. No periodic polling on the rover. A failure (server unreachable, bad MD5, flash error) shows `[SKIP]`, restores WiFi/MQTT/NTRIP and is not retried until the next boot. An update shows its progress and `DO NOT POWER OFF` on the boot screen, then reboots
- `performOta()` takes a progress callback (plain function pointer; null on the base station)
- Accuracy gate (`src/rover_gate.{h,cpp}`): the HUD shows positions only while RTK fixed, corrections < 5 s old, hAcc <= 20 mm and vAcc <= 30 mm (and live PVT data no older than 2 s) have held for 2 s. It uses the **live** solution, not the cached last-RTK position (the cache stays for MQTT metrics). Constants in `config.h`: `ROVER_NAV_RATE_HZ`, `ACC_GATE_H_MM`, `ACC_GATE_V_MM`, `ACC_GATE_CORR_AGE_S`, `ACC_GATE_HOLD_MS`, `ACC_GATE_GNSS_STALE_MS`, `LIVE_AVG_SAMPLES`, `PRESET_AVG_WINDOW_MS`
- Gate lost on the main screen: the numbers blank at once (`--.--`), a red bar names the failing item (`NOT ACCURATE · RTK FLOAT`, `NOT ACCURATE · vAcc 4.1 cm`, `NOT ACCURATE · CORRECTIONS 12 s`); they return after the gate holds 2 s again. Presets cannot be saved while the gate is down
- CYD boot screen (GLCD 6x8 font, one line per stage: GNSS, WiFi, Time, Update, MQTT, NTRIP, Satellites, RTK float, RTK fixed; `[ OK ]` / `[WARN]` / `[FAIL]` / `[SKIP]` / `[ .. ]`). Update and MQTT never block; the main HUD appears when the gate passes. Design reference: `docs/boot-screen-drafts.html`
- `GnssData` gains `itow`, `h_acc`, `v_acc` (rover: from NAV-PVT); `gnssGetLiveData()`, `gnssLiveAgeMs()`, `gnssCorrAgeS()` (rover)
- Rover NTRIP client: byte counter and last-error text for the boot screen
- `CYD_FAKE_STATE` drives fake boot stages, the gate (including a periodic simulated gate loss) and the HUD for bench tests without a ZED-F9P; the real OTA check is skipped in that build

### Changed
- Rover navigation rate 4 Hz (`ROVER_NAV_RATE_HZ`); the base stays at 1 Hz. MQTT metrics keep `GPS_SAMPLE_INTERVAL_MS`
- Rover: NMEA output on I2C is switched off (as on the base) so 4 Hz NMEA does not flood the I2C reads
- HUD averaging: a sample is appended only when a new position (new iTOW) arrives and the gate conditions hold (before, every 250 ms redraw appended one, so a 1 Hz fix counted ~4x). Live readout (delta band, current coordinates) = average of the last 2 positions; preset save (long-press) = average of the last 10 s. Preset A is auto-saved when the gate first passes, not on the first 3D fix
- Rover health watchdog counts only GNSS I2C errors and NTRIP/corrections problems (NTRIP down or live corrections older than 60 s). WiFi alone and MQTT are ignored. Base station unchanged
- Rover status LED / HUD NTRIP dot use the live correction age instead of the age of the cached RTK position
- `[env:rover-cyd]` uses `board_build.partitions = min_spiffs.csv`: two 0x1E0000 (1.875 MB) app slots instead of 0x140000. `nvs` stays at 0x9000/0x5000, so presets survive; nothing uses SPIFFS. The first flash of 0.16.0 must be a normal `pio run -e rover-cyd -t upload` (writes the new partition table), never `erase_flash`
- `config.h` and `secrets.cpp` (gitignored) need the new rover constants and `OTA_USER` / `OTA_PASSWORD` in rover builds; see the `.example` files

## [0.15.1] - 2026-12-07

Version-only release, published only to `iot.katatai.com/ota`. It proves the base station updates through the new server before `rtk-ota.top` is retired. No functional change.

## [0.15.0] - 2026-12-07

Bridge release: moves OTA to the katatai Swarm. No other functional change.

### Changed
- OTA server moved from `rtk-ota.top` to `https://iot.katatai.com/ota`: `OTA_BASE_URL` = `https://iot.katatai.com`, production manifest `/ota/manifest.json`, bench manifest (`BENCH_BUILD`) `/ota/bench/manifest.json`; manifest `url`s are `/ota/...` paths. New `OTA_USER` / `OTA_PASSWORD` in `secrets.cpp` (sops `OTA_*` in mqtt-monitoring `deploy/swarm/secrets/iot.env`). `config.h` must be updated from `config.h.example`. TLS handling is unchanged (`setInsecure()`, MD5-checked)
- Releases go to the new server only through mqtt-monitoring `deploy/swarm/deploy.sh ota` (committed rtk-ota-server `firmware/`, `/firmware/` urls rewritten to `/ota/`). `rtk-ota.top` is retired once every device has updated through the new server

## [0.14.0] - 2026-12-06

Moves MQTT and the base station's NTRIP push to the katatai Swarm (`iot.katatai.com`), both over TLS.

### Added
- `src/ca_bundle.h`: ISRG Root X1/X2 and Root YE/YR (the hand-off's `ca.pem` without comments), shared by MQTT and NTRIP. Let's Encrypt renewals need no reflash
- MQTT status topic `mqtt/status/<mode>/<hostname>`: last will `offline` (QoS 1, retained), `online` (QoS 1, retained) on every connect
- Planned MQTT disconnect (`mqttPlannedDisconnect()`): publishes `offline`, waits for the PUBACK, disconnects cleanly (the broker discards the will) and frees the client. Used before an OTA download and before the health-watchdog restart
- Stationary: `bool tls` in `NtripCasterConfig`; TLS entries use `WiFiClientSecure` verified against the CA bundle (no `setInsecure()`), connect only after NTP sync. Production secrets push only to iot.katatai.com:2102 (TLS); the copmonitoring.com caster is dropped
- `ntripBroadcasterStop()`: closes all caster connections before OTA / planned reboot so the casters free the mountpoints at once
- `[env:stationary-bench]`: stationary firmware for a bare ESP32-S3 without ZED-F9P. `-D GNSS_MOCK` fakes TIME-mode position data near the real base and emits valid RTCM3 (1006 + 1029 text every second, 1230 every 5 s, CRC-24Q, ~150 B/s) into the broadcaster's ring buffer; `-D BENCH_BUILD` selects a bench-only caster list (test mountpoint) and OTA manifest (`firmware/bench/manifest.json`). Neither flag is in `[env:stationary]`
- OTA logs internal heap (free / largest block / minimum) at every manifest check and before the download

### Changed
- MQTT client: AsyncMqttClient (no TLS on ESP32) replaced by ESP-IDF `esp_mqtt`: `mqtts://iot.katatai.com:8883`, user `rtk`, client id = hostname, keepalive 60 s, MQTT 3.1.1 clean session. The client starts only after NTP sync and reconnects by itself; after `Not authorized` it backs off for `MQTT_AUTH_BACKOFF_MS` (5 min). New secrets `MQTT_USER` / `MQTT_PASSWORD`; `MQTT_PORT` is 8883. `mqtt_manager.h` keeps its API and adds `mqttUpdate()`, `mqttPlannedDisconnect()`, `mqttResume()`
- Metrics are published only once the clock is set (no `timestamp: 0` samples)
- NTRIP handshake (base and rover): only a first line of `ICY 200` / `HTTP/1.1 200` counts as success; anything else (`ERROR - Bad Password`, `ERROR - Mount Point Taken or Invalid`, a sourcetable, a close without reply) is logged via `logMsg` and retried. `Bad Password` backs off for `NTRIP_AUTH_BACKOFF_MS` (5 min); connect/TLS/DNS failures back off exponentially (5 s, 10 s, 20 s ...) up to `NTRIP_MAX_BACKOFF_MS` (5 min), since each attempt blocks the loop; `Mount Point Taken` keeps the normal 5 s retry
- Rover NTRIP client: no `Authorization` header when `NTRIP_USER` is empty (iot.katatai.com:2101 needs no login)
- `config.h` needs the new constants from `config.h.example` (`MQTT_NETWORK_TIMEOUT_MS`, `MQTT_AUTH_BACKOFF_MS`, `MQTT_OFFLINE_ACK_TIMEOUT_MS`, `NTRIP_CONNECT_TIMEOUT_MS`, `NTRIP_TLS_HANDSHAKE_TIMEOUT_S`, `NTRIP_MAX_BACKOFF_MS`, `NTRIP_AUTH_BACKOFF_MS`); `MQTT_RECONNECT_DELAY_MS` is now 10 s

### Fixed
- NTRIP connect timeouts: `WiFiClient::setTimeout()` takes seconds, so the old `setTimeout(3000)` meant 3000 s. Connects now use an explicit `NTRIP_CONNECT_TIMEOUT_MS` (5 s) and TLS handshakes `NTRIP_TLS_HANDSHAKE_TIMEOUT_S` (10 s)
- `HEALTH_REBOOT_TIMEOUT_MS` comment and reboot log message now match the configured 15 min

### Removed
- `marvinroger/AsyncMqttClient` from all environments

## [0.13.0] - 2026-04-19

### Added
- New `[env:rover-cyd]` PlatformIO environment: runs the rover on an ESP32-2432S028 USB-C "CYD" (Cheap Yellow Display) -- 320x240 ILI9341 TFT, resistive XPT2046 touch, onboard active-LOW RGB status LED, ~930 KB binary on plain WROOM-32's 4 MB flash
- Full rover HUD driver `CydDisplay` (`src/display_cyd.cpp`): header (WiFi bars + SSID/RSSI, NTRIP status dot, UTC clock), preset pill with RTCM-age-coded color, target + current coord cells, hero delta band (horiz/vert distance to selected preset, 10 s rolling-average smoothed), SATS/AGE/HDOP stats row, A/B/C/D tap-to-select + long-press-to-save button row
- XPT2046 touch driver on a dedicated soft-SPI bus (`src/touch_cyd.{h,cpp}`); gesture state machine distinguishes tap (<250 ms press) from long-press (>=700 ms press with minimal movement)
- NVS-backed preset persistence in the `rover-pres` namespace -- A/B/C/D slots survive reboot
- `pdop` field on `GnssData`, populated from NAV-PVT each cycle and surfaced as the HUD's DOP indicator
- Virtual `selectPreset` / `savePreset` methods on `IDisplay` (default no-op) for touch-driven display drivers

### Changed
- `src/config.h.example` gates I2C and status-LED pin constants on a new `BOARD_CYD` build flag (CYD uses SDA=22 / SCL=27 on the CN1 header, and a three-GPIO RGB LED at 4/16/17 instead of the S3 NeoPixel at 48)
- `src/status_led.cpp` gains a `BOARD_CYD` path driving the three-GPIO active-LOW RGB LED; blink state machine is shared with the NeoPixel path
- `src/main.cpp` moves `display->init()` ahead of WiFi/MQTT/NTRIP init so sprite-backed drivers claim a freshly contiguous chunk of internal DRAM before those modules reserve their buffers
- Long-press save captures the 10 s averaged position rather than a single sample, so a stored point can't be biased by a noisy fix

### Docs
- README hardware section documents the URTK1.2 ZED-F9P breakout (power options, I2C address, backup battery, onboard LEDs, antenna connectors, u-center setup)
- New README section covers the CYD rover HUD (layout, interaction model, flashing instructions)

## [0.12.1] - 2026-04-08

### Changed
- Switch NTRIP caster from caster.emlid.com to self-hosted copmonitoring.com:2101

## [0.12.0] - 2026-04-08

### Added
- Health watchdog: auto-reboot when system status is non-OK for >1 minute (`HEALTH_REBOOT_TIMEOUT_MS`)
- `wifiResumeReconnect()` API to restore WiFi after failed OTA
- OTA download MD5 verification before flash — distinguishes download corruption from flash issues
- Custom board definition `esp32-s3-devkitc-1-n16r8` matching actual hardware (16MB flash, 8MB PSRAM)

### Fixed
- WiFi permanently dead after failed OTA verification — now calls `wifiResumeReconnect()` to restore connectivity

## [0.10.0] - 2026-04-07

### Added
- `corr_count` counter in MQTT metrics — increments each time RTK corrections are sent (stationary) or received (rover); Prometheus-compatible monotonic counter
- 1000ms boot delay for power rail stabilization before peripheral init

### Changed
- Status LED log messages (`[STATUS]`) now only print when status flags change, reducing serial/MQTT log noise
- MQTT log topic now includes version, mode, and hostname: `mqtt/logs/v{FW_VERSION}/{mode}/{hostname}` (was `mqtt/logs/v1`)

### Fixed
- MQTT log topic and client ID used default hostname `esp32s3-000001` because `mqttInit()` ran before `wifiInit()` set the MAC-derived hostname; now resolved lazily after WiFi is up
- Rover position cache rejected valid RTK fixes when correction push was younger than 1s; removed the `>= 1000ms` lower bound and simplified to single-timestamp check

## [0.9.0] - 2026-04-07

### Added
- `logger.h` — header-only dual-backend logging (Serial + MQTT `mqtt/logs/v1`), controlled by `LOG_SERIAL_ENABLED` / `LOG_MQTT_ENABLED` in `config.h`
- `wifiStopReconnect()` API to disable WiFi auto-reconnect (used by OTA before flash write)
- `mqttLog()` function for publishing to `mqtt/logs/v1`
- OTA download progress logging every ~100 KB
- OTA stops after 3 consecutive failures for the same firmware MD5, resets when new firmware appears

### Changed
- Migrate `Serial.printf()` to `logMsg()` across gnss, ntrip_broadcaster, status_led, ota_updater, and main — logs now go to both Serial and MQTT
- OTA: stream directly to flash using internal SRAM IO buffer via `heap_caps_malloc(MALLOC_CAP_INTERNAL)`, shut down WiFi before `Update.end()` verification

### Fixed
- OTA image verification failure on ESP32-S3 — WiFi reconnect ticker and active TLS session caused SPI bus contention during `esp_image_verify()` flash read-back; now calls `wifiStopReconnect()`, tears down HTTP/WiFi, and waits before verify
- OTA: WiFi recovers after failed update (only shuts down WiFi on the success path)

## [0.8.0] - 2026-04-07

### Changed
- Rover GNSS cache requires recent RTCM push (1–5 s window) in addition to `carr_soln > 0`, preventing stale cached positions when corrections stop flowing

### Added
- `GPS_ACCEPTABLE_CORR_AGE_MS` config constant (default 5 s) for max correction push age
- `gnssNotifyCorrPush()` to track last two RTCM push timestamps
- OTA download progress logging every ~100KB

### Fixed
- OTA "Image hash failed" — verify and finalise flash before TLS teardown to avoid SPI bus contention during `esp_image_verify()` read-back; reduce write buffer to 2 KB and increase RTOS yield
- OTA download corruption — replaced unreliable `writeStream()` with chunked reads and 30s inactivity timeout for reliable large transfers over TLS
- OTA retries infinitely on persistent failure — stops after 3 consecutive failures for the same firmware MD5, resets when new firmware is uploaded

## [0.7.0] - 2026-04-07

### Changed
- OTA update check compares manifest `version` field against compiled-in `FW_VERSION` instead of MD5 — `ESP.getSketchMD5()` differs from file-level MD5 due to ESP32 image format
- OTA check interval reduced to 1 minute

### Fixed
- NTRIP client sent `Connection: close` header, causing the caster to drop the RTCM stream and triggering repeated reconnect cycles with RTK loss
- Socket leak in NTRIP client reconnection path causing ESP32 crashes every ~20 minutes
- Missing NTRIP cleanup on WiFi disconnect leaving stale sockets
- OTA flash corruption ("Image hash failed") — disconnect MQTT and NTRIP before OTA download to prevent AsyncMqttClient TCP task from interfering with flash writes
- Duplicate `[WIFI] Disconnected` log spam during AP cycling — only log and act on the first disconnect event per reconnect cycle

## [0.6.0] - 2026-04-06

### Added
- WiFi SSID (`wifi_ssid`) label and signal strength (`wifi_rssi`) sample in MQTT metrics payload
- Device hostname in User-Agent for NTRIP and OTA HTTP clients

### Changed
- Rover caches last RTK-corrected position (carr_soln > 0) and keeps publishing it when corrections stop
- Rover `corr_age` now represents seconds since last RTK-quality fix, not raw ZED-F9P correction age

### Fixed
- Stationary `corr_age` spiking to 65535 on startup before first RTCM push

## [0.5.0] - 2026-04-05

### Added
- Basic authentication on OTA server to protect firmware binaries containing credentials
- OTA client sends auth credentials from secrets.h/secrets.cpp

## [0.4.0] - 2026-04-05

### Added
- Firmware version (`fw_version`) label in MQTT metrics payload, read from CHANGELOG.md at build time
- OTA (Over-The-Air) firmware update support, opt-in via `-D OTA_ENABLED` build flag
- Device polls a manifest URL every 5 minutes, compares MD5, and auto-updates

## [0.3.0] - 2026-04-05

### Added
- Correction age metric (`corr_age`) in MQTT JSON payload
- LED warning: yellow 2x blink when RTCM corrections are stale (>30s for stationary, >60s for rover)

## [0.2.0] - 2026-04-05

### Added
- High-resolution latitude/longitude fields (`lat_hr`, `lon_hr`) in MQTT payload (degrees x10^-9)

### Fixed
- Device hostname now derived from MAC address (`esp32s3-XXYYZZ`) instead of default

## [0.1.0] - 2026-04-03

### Added
- ESP32-S3 firmware for ZED-F9P RTK positioning with two compile-time modes: stationary base station and rover
- Stationary mode: survey-in or fixed position, RTCM output to multiple NTRIP casters simultaneously
- Rover mode: NTRIP correction client, pluggable display interface (`IDisplay`)
- Multi-AP WiFi manager with automatic reconnection
- MQTT metrics publishing (JSON to `mqtt/metrics/v2`)
- NeoPixel status LED with priority-based blink patterns
- NTP time synchronisation

[Unreleased]: https://github.com/olivernadj/rtk-rover-and-station/compare/v0.12.0...HEAD
[0.12.0]: https://github.com/olivernadj/rtk-rover-and-station/compare/v0.10.0...v0.12.0
[0.10.0]: https://github.com/olivernadj/rtk-rover-and-station/compare/v0.9.0...v0.10.0
[0.9.0]: https://github.com/olivernadj/rtk-rover-and-station/compare/v0.8.0...v0.9.0
[0.8.0]: https://github.com/olivernadj/rtk-rover-and-station/compare/v0.7.0...v0.8.0
[0.7.0]: https://github.com/olivernadj/rtk-rover-and-station/compare/v0.6.0...v0.7.0
[0.6.0]: https://github.com/olivernadj/rtk-rover-and-station/compare/v0.5.0...v0.6.0
[0.5.0]: https://github.com/olivernadj/rtk-rover-and-station/compare/v0.4.0...v0.5.0
[0.4.0]: https://github.com/olivernadj/rtk-rover-and-station/compare/v0.3.0...v0.4.0
[0.3.0]: https://github.com/olivernadj/rtk-rover-and-station/compare/v0.2.0...v0.3.0
[0.2.0]: https://github.com/olivernadj/rtk-rover-and-station/compare/v0.1.0...v0.2.0
[0.1.0]: https://github.com/olivernadj/rtk-rover-and-station/releases/tag/v0.1.0
