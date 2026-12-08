#include "config.h"
#include "secrets.h"
#include "gnss.h"
#include "metrics.h"
#include "wifi_manager.h"
#include "mqtt_manager.h"
#include "logger.h"
#include "status_led.h"
#include "clock_sync.h"
#ifdef OTA_ENABLED
#include "ota_updater.h"
#endif

#ifdef MODE_STATIONARY
#include "ntrip_broadcaster.h"
#endif

#ifdef MODE_ROVER
#include "ntrip_client.h"
#include "rover_gate.h"
#include "display.h"
#ifdef BOARD_CYD
#include "display_cyd.h"
#include "touch_cyd.h"
#endif
#endif

#include <Arduino.h>
#include <time.h>

// ── Static globals ───────────────────────────────────────────────────────────
static char     _metricsBuf[METRICS_BUF_LEN];
static bool     _ntpSynced   = false;
static uint32_t _lastPublish = 0;

#ifdef MODE_ROVER
#ifdef BOARD_CYD
static CydDisplay  _cydDisplay;
static IDisplay*   display = &_cydDisplay;
#else
static NullDisplay _nullDisplay;
static IDisplay*   display = &_nullDisplay;
#endif
#endif

#if defined(MODE_ROVER) && defined(OTA_ENABLED)
// Rover OTA: exactly one check per boot, only while the boot screen is up
// (accuracy gate not passed yet), once WiFi and the clock are ready. MQTT is
// held back until this is settled so the CYD (no PSRAM) never runs the MQTT
// and the OTA TLS sessions at the same time.
static bool _bootOtaDone = false;

static void onOtaProgress(size_t written, size_t total) {
    display->otaProgress(written, total);
}

static void roverBootOta() {
    if (_bootOtaDone) return;
    if (gateGet().everPassed) {
        _bootOtaDone = true;
        otaBootSkip("main screen already up");
        return;
    }
#ifdef CYD_FAKE_STATE
    _bootOtaDone = true;
    otaBootSkip("CYD_FAKE_STATE build");
    return;
#endif
    if (!wifiIsConnected() || !clockIsSet()) return;
    _bootOtaDone = true;
    otaBootCheck(onOtaProgress);   // reboots on success; returns otherwise
}
#endif

// ── WiFi callbacks ───────────────────────────────────────────────────────────
static void onWifiConnect() {
#ifdef BOARD_CYD
    configTzTime(LOCAL_TZ, NTP_SERVER);   // local time on the display; time() stays UTC epoch
#else
    configTime(NTP_GMT_OFFSET_SEC, NTP_DAYLIGHT_OFFSET, NTP_SERVER);
#endif
    mqttOnWifiConnect();
}

static void onWifiDisconnect() {
    _ntpSynced = false;
    mqttOnWifiDisconnect();
#ifdef MODE_ROVER
    ntripOnWifiDisconnect();
#endif
}

// ── Arduino setup / loop ─────────────────────────────────────────────────────
void setup() {
    delay(1000);  // let power rails stabilize before initializing peripherals
    Serial.begin(115200);

#ifdef MODE_ROVER
    // Display init must run BEFORE WiFi/MQTT/NTRIP: those reserve large
    // contiguous chunks of internal DRAM, so a sprite-backed HUD driver
    // (e.g. CydDisplay) needs a fresh heap to get the biggest possible
    // contiguous block for its off-screen framebuffer.
    display->init();
#ifdef BOARD_CYD
    touchInit();
#endif
#endif

    ledInit();

    if (!gnssInit()) {
        logMsg("[GNSS] Init failed - check I2C wiring (SDA=%u, SCL=%u)",
               GNSS_SDA_PIN, GNSS_SCL_PIN);
    }

    mqttInit();
    wifiInit(onWifiConnect, onWifiDisconnect);

#ifdef MODE_STATIONARY
    ntripBroadcasterInit();
#endif

#ifdef MODE_ROVER
    ntripInit();
#endif

#ifdef OTA_ENABLED
    otaInit();
#endif

    logMsg("[MAIN] Setup complete");
}

void loop() {
    uint32_t now = millis();

    // 1. Read GNSS (non-blocking: returns immediately if no fresh PVT)
    gnssUpdate();

#ifdef MODE_STATIONARY
    // 2a. Read RTCM from ZED-F9P and push to all configured NTRIP casters
    ntripBroadcasterUpdate();
#endif

#ifdef MODE_ROVER
    // 2b. Fetch RTCM corrections from caster and push to ZED-F9P
    ntripUpdate();
    // Accuracy gate on the live solution (boot screen -> HUD, blanking)
    gateUpdate();
#ifdef BOARD_CYD
    // Poll touch first so a tap in this loop iteration is reflected by
    // display->update() below in the same frame.
    TouchEvent ev = touchPoll();
    if (ev.button >= 0) {
        if      (ev.gesture == TouchGesture::Tap)       display->selectPreset((uint8_t)ev.button);
        else if (ev.gesture == TouchGesture::LongPress) display->savePreset  ((uint8_t)ev.button);
    }
#endif
    // The HUD shows the live solution; gnssGetData() (cached last RTK
    // position) is for MQTT metrics only.
    display->update(gnssGetLiveData());
#endif

#if defined(MODE_ROVER) && defined(OTA_ENABLED)
    // 2c. Rover: the one OTA check of this boot, then MQTT
    roverBootOta();
    if (_bootOtaDone) mqttUpdate();
#else
    // 2c. MQTT: start once WiFi + NTP are up, report events, auth back-off
    mqttUpdate();
#endif

    // 3. Check NTP sync (latches true; reset on WiFi disconnect)
    if (!_ntpSynced && wifiIsConnected()) {
        _ntpSynced = clockIsSet();
    }

#ifdef MODE_STATIONARY
    // Update correction age from broadcaster (seconds since last successful RTCM push)
    gnssSetCorrAge(ntripBroadcasterCorrAgeSec());
#endif

    // 4. Publish metrics at configured interval. Only with the clock set:
    //    the exporter stores samples at the payload timestamp (0 = 1970).
    if (now - _lastPublish >= GPS_SAMPLE_INTERVAL_MS) {
        _lastPublish = now;
        const GnssData& data = gnssGetData();
        if (data.valid && clockIsSet() && mqttIsConnected()) {
            size_t len = metricsFormat(_metricsBuf, sizeof(_metricsBuf), data);
            if (len > 0) {
                mqttPublish(_metricsBuf);
            }
        }
    }

#if defined(OTA_ENABLED) && defined(MODE_STATIONARY)
    // 5. Check for OTA firmware update (base station: periodic poll)
    otaUpdate();
#endif

    // 6. Update status LED state machine
    bool ntripOk;
#ifdef MODE_STATIONARY
    ntripOk = ntripBroadcasterAnyConnected();
#elif defined(MODE_ROVER)
    // Live correction age (not the age of the cached RTK position).
    ntripOk = ntripIsConnected() && gnssCorrAgeS() < 60.0f;
#else
    ntripOk = true;
#endif

    ledUpdate(
        wifiIsConnected(),
        !gnssHasError(),
        _ntpSynced,
        mqttIsConnected(),
        ntripOk
    );

    // 7. Reboot if status has been non-OK for too long
    if (healthCheckReboot()) {
        logMsg("[MAIN] Status non-OK for >%lu min, rebooting",
               (unsigned long)(HEALTH_REBOOT_TIMEOUT_MS / 60000UL));
        // Planned: close the casters and publish "offline" before going down.
#ifdef MODE_STATIONARY
        ntripBroadcasterStop();
#endif
        mqttPlannedDisconnect();
        Serial.flush();
        ESP.restart();
    }
}
