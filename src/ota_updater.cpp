#include "ota_updater.h"
#ifdef OTA_ENABLED
#include "config.h"
#include "secrets.h"
#include "wifi_manager.h"
#include "mqtt_manager.h"
#include "logger.h"
#ifdef MODE_STATIONARY
#include "ntrip_broadcaster.h"
#endif
#ifdef MODE_ROVER
#include "ntrip_client.h"
#endif
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Update.h>
#include <esp_heap_caps.h>
#include <MD5Builder.h>

#ifdef MODE_STATIONARY
static uint32_t _lastCheck = 0;
static uint8_t  _failCount = 0;
static String   _lastFailedMd5;
static const uint8_t OTA_MAX_RETRIES = 3;
#endif

// Short reason of the last checkManifest()/performOta() failure (boot screen).
static char _failReason[40] = "";

enum class ManifestResult { Update, Current, Error };

static void logHeap(const char* when) {
    logMsg("[OTA] Heap %s: free=%u largest=%u min=%u", when,
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

// Fetch manifest JSON, extract md5, url and version for our mode.
// Update: the manifest version differs from FW_VERSION (or has none).
static ManifestResult checkManifest(String& outUrl, String& outMd5, String& outVersion) {
    WiFiClientSecure client;
    client.setInsecure();  // Skip cert validation; MD5 check guards integrity

    HTTPClient http;
    http.begin(client, String(OTA_MANIFEST_URL));
    http.setUserAgent(String("OTA-ESP32/1.0 (") + WiFi.getHostname() + ")");
    http.setAuthorization(OTA_USER, OTA_PASSWORD);
    http.setTimeout(10000);
    int code = http.GET();
    if (code != 200) {
        logMsg("[OTA] Manifest fetch failed: %d", code);
        if (code < 0) snprintf(_failReason, sizeof(_failReason), "server unreachable (%d)", code);
        else          snprintf(_failReason, sizeof(_failReason), "manifest HTTP %d", code);
        http.end();
        return ManifestResult::Error;
    }

    String body = http.getString();
    http.end();

    // Minimal JSON parsing — avoid pulling in ArduinoJson. The key is matched
    // with its quotes, so "rover" does not match "rover-cyd".
#if defined(MODE_STATIONARY)
    const char* modeKey = "\"stationary\"";
#elif defined(BOARD_CYD)
    const char* modeKey = "\"rover-cyd\"";
#else
    const char* modeKey = "\"rover\"";
#endif

    snprintf(_failReason, sizeof(_failReason), "bad manifest");
    int modePos = body.indexOf(modeKey);
    if (modePos < 0) {
        logMsg("[OTA] Mode not found in manifest");
        snprintf(_failReason, sizeof(_failReason), "no %s in manifest", modeKey);
        return ManifestResult::Error;
    }

    int md5Key = body.indexOf("\"md5\"", modePos);
    if (md5Key < 0) return ManifestResult::Error;
    int md5Start = body.indexOf('"', md5Key + 5) + 1;
    int md5End   = body.indexOf('"', md5Start);
    if (md5Start <= 0 || md5End <= md5Start) return ManifestResult::Error;
    outMd5 = body.substring(md5Start, md5End);

    int urlKey = body.indexOf("\"url\"", modePos);
    if (urlKey < 0) return ManifestResult::Error;
    int urlStart = body.indexOf('"', urlKey + 5) + 1;
    int urlEnd   = body.indexOf('"', urlStart);
    if (urlStart <= 0 || urlEnd <= urlStart) return ManifestResult::Error;
    outUrl = body.substring(urlStart, urlEnd);

    if (outMd5.length() != 32) {
        logMsg("[OTA] Invalid MD5 in manifest");
        return ManifestResult::Error;
    }
    _failReason[0] = '\0';

    // Compare version string from manifest against compiled-in FW_VERSION.
    int verKey = body.indexOf("\"version\"", modePos);
    if (verKey >= 0) {
        int verStart = body.indexOf('"', verKey + 9) + 1;
        int verEnd   = body.indexOf('"', verStart);
        if (verStart > 0 && verEnd > verStart) {
            String manifestVer = body.substring(verStart, verEnd);
            outVersion = manifestVer;
            if (manifestVer.equals(FW_VERSION)) {
                return ManifestResult::Current;   // Same version already running
            }
        }
    }

    return ManifestResult::Update;
}

// progress: nullptr on the base station; the rover's boot screen otherwise.
static bool performOta(const String& url, const String& expectedMd5, OtaProgressFn progress) {
    String fullUrl = String(OTA_BASE_URL) + url;
    logHeap("before download");
    logMsg("[OTA] Downloading %s", fullUrl.c_str());

    WiFiClientSecure client;
    client.setInsecure();

    HTTPClient http;
    http.begin(client, fullUrl);
    http.setUserAgent(String("OTA-ESP32/1.0 (") + WiFi.getHostname() + ")");
    http.setAuthorization(OTA_USER, OTA_PASSWORD);
    http.setTimeout(60000);
    int code = http.GET();
    if (code != 200) {
        logMsg("[OTA] Download failed: %d", code);
        snprintf(_failReason, sizeof(_failReason), "download HTTP %d", code);
        http.end();
        return false;
    }

    int contentLen = http.getSize();
    if (contentLen <= 0) {
        logMsg("[OTA] Invalid content length");
        snprintf(_failReason, sizeof(_failReason), "invalid content length");
        http.end();
        return false;
    }

    logMsg("[OTA] Firmware size: %d bytes", contentLen);

    if (!Update.begin(contentLen)) {
        logMsg("[OTA] Not enough space: %s", Update.errorString());
        snprintf(_failReason, sizeof(_failReason), "image too large");
        http.end();
        return false;
    }

    Update.setMD5(expectedMd5.c_str());

    // Stream directly to flash — no PSRAM involved.
    // All buffers (IO, TLS internal) stay in internal SRAM, avoiding the
    // PSRAM cache coherency issues that corrupt data on ESP32-S3.
    static constexpr size_t CHUNK = 2048;
    uint8_t* ioBuf = (uint8_t*)heap_caps_malloc(CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!ioBuf) {
        logMsg("[OTA] Cannot allocate IO buffer");
        snprintf(_failReason, sizeof(_failReason), "out of memory");
        http.end();
        Update.abort();
        return false;
    }

    MD5Builder md5;
    md5.begin();

    WiFiClient* stream = http.getStreamPtr();
    size_t written = 0;
    uint32_t lastActivity = millis();

    while (written < (size_t)contentLen) {
        size_t avail = stream->available();
        if (avail == 0) {
            if (millis() - lastActivity > 30000) {
                logMsg("[OTA] Download timeout (30s no data)");
                break;
            }
            delay(10);
            continue;
        }
        size_t toRead = min(avail, CHUNK);
        size_t bytesRead = stream->readBytes(ioBuf, toRead);
        if (bytesRead == 0) break;
        md5.add(ioBuf, bytesRead);
        size_t n = Update.write(ioBuf, bytesRead);
        if (n != bytesRead) {
            logMsg("[OTA] Flash write error at %u bytes", written);
            break;
        }
        written += n;
        lastActivity = millis();
        if (progress) progress(written, (size_t)contentLen);
        delay(2);  // Yield to RTOS
        if (written % (100 * 1024) < CHUNK) {
            logMsg("[OTA] Progress: %u / %d bytes (%u%%)",
                   written, contentLen, (written * 100) / contentLen);
        }
    }

    free(ioBuf);

    if (written != (size_t)contentLen) {
        logMsg("[OTA] Incomplete: %u / %d bytes", written, contentLen);
        snprintf(_failReason, sizeof(_failReason), "download incomplete");
        Update.abort();
        http.end();
        return false;
    }

    // Verify downloaded bytes match manifest MD5.
    md5.calculate();
    String computedMd5 = md5.toString();
    if (!computedMd5.equalsIgnoreCase(expectedMd5)) {
        Serial.printf("[OTA] Download MD5 mismatch! expected=%s computed=%s\n",
                      expectedMd5.c_str(), computedMd5.c_str());
        snprintf(_failReason, sizeof(_failReason), "MD5 mismatch");
        Update.abort();
        http.end();
        return false;
    }
    Serial.println("[OTA] Download MD5 verified OK");

    // Shut down WiFi before verification — prevents reconnect ticker from
    // calling WiFi.begin() during esp_image_verify() flash read-back.
    wifiStopReconnect();
    http.end();
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    delay(500);

    Serial.println("[OTA] Download complete, verifying image...");
    if (!Update.end()) {
        Serial.printf("[OTA] Update failed: %s\n", Update.errorString());
        snprintf(_failReason, sizeof(_failReason), "image verify failed");
        // Restore WiFi so the device can continue operating
        wifiResumeReconnect();
        return false;
    }

    Serial.println("[OTA] Update successful!");
    return true;
}

#ifdef MODE_STATIONARY
void otaInit() {
    _lastCheck = millis();
    logMsg("[OTA] Initialised (fw: %s), first check in %lus",
           FW_VERSION, OTA_CHECK_INTERVAL_MS / 1000);
}

void otaUpdate() {
    if (!wifiIsConnected()) return;

    uint32_t now = millis();
    if (now - _lastCheck < OTA_CHECK_INTERVAL_MS) return;
    _lastCheck = now;

    // Runs with the MQTT (and NTRIP) TLS sessions up: log heap headroom.
    logHeap("at manifest check");

    String url, md5, version;
    if (checkManifest(url, md5, version) != ManifestResult::Update) {
        logMsg("[OTA] No update available");
        return;
    }

    logMsg("[OTA] New firmware available (md5: %s)", md5.c_str());

    if (md5 != _lastFailedMd5) {
        _failCount = 0;  // New firmware on server, reset retries
    }

    if (_failCount >= OTA_MAX_RETRIES) {
        logMsg("[OTA] Skipping — %d consecutive failures, waiting for new manifest", _failCount);
        return;
    }

    logMsg("[OTA] Stopping network services before flash...");
    // Planned disconnect: casters closed, "offline" published, MQTT stopped
    // and freed. Frees the TLS sessions' heap for the download and keeps
    // esp_mqtt from reconnecting while OTA tears WiFi down.
    ntripBroadcasterStop();
    mqttPlannedDisconnect();
    delay(100);

    if (performOta(url, md5, nullptr)) {
        Serial.println("[OTA] Rebooting in 2 seconds...");
        delay(2000);
        ESP.restart();
    } else {
        _failCount++;
        _lastFailedMd5 = md5;
        // Bring MQTT back (mqttUpdate restarts it once WiFi is up again);
        // the NTRIP state machines reconnect on their own.
        mqttResume();
        logMsg("[OTA] Failure %d/%d", _failCount, OTA_MAX_RETRIES);
    }
}
#endif // MODE_STATIONARY

#ifdef MODE_ROVER
static OtaBootStatus _boot = {OtaBootState::Waiting, "", "", 0, 0};
static bool          _bootChecked = false;
static OtaProgressFn _bootProgress = nullptr;

// Records the download progress for otaBootStatus(), then notifies the display.
static void bootProgress(size_t written, size_t total) {
    _boot.written = written;
    _boot.total   = total;
    if (_bootProgress) _bootProgress(written, total);
}

void otaInit() {
    logMsg("[OTA] Initialised (fw: %s), one check at boot once WiFi + time are up",
           FW_VERSION);
}

const OtaBootStatus& otaBootStatus() { return _boot; }

void otaBootSkip(const char* reason) {
    _bootChecked = true;
    _boot.state  = OtaBootState::Skipped;
    snprintf(_boot.text, sizeof(_boot.text), "%s", reason);
    logMsg("[OTA] Boot check skipped: %s", reason);
}

void otaBootCheck(OtaProgressFn progress) {
    if (_bootChecked) return;    // exactly one check per boot
    _bootChecked = true;

    _boot.state = OtaBootState::Checking;
    if (progress) progress(0, 0);   // show "checking" before the blocking fetch

    // MQTT is not started yet (main.cpp holds it until this check is done),
    // so this is the only TLS session: log the headroom on the CYD (no PSRAM).
    logHeap("at manifest check");

    String url, md5, version;
    ManifestResult r = checkManifest(url, md5, version);
    if (r == ManifestResult::Current) {
        _boot.state = OtaBootState::Current;
        logMsg("[OTA] %s is current", FW_VERSION);
        if (progress) progress(0, 0);
        return;
    }
    if (r == ManifestResult::Error) {
        _boot.state = OtaBootState::Skipped;
        snprintf(_boot.text, sizeof(_boot.text), "%s", _failReason[0] ? _failReason : "manifest error");
        logMsg("[OTA] Boot check skipped: %s (no retry until next boot)", _boot.text);
        if (progress) progress(0, 0);
        return;
    }

    _boot.state = OtaBootState::Downloading;
    snprintf(_boot.newVersion, sizeof(_boot.newVersion), "%s",
             version.length() ? version.c_str() : "?");
    logMsg("[OTA] Update %s -> %s (md5: %s)", FW_VERSION, _boot.newVersion, md5.c_str());
    if (progress) progress(0, 0);

    // Planned disconnect: NTRIP closed, MQTT (if it were up) stopped and freed.
    ntripOnWifiDisconnect();
    mqttPlannedDisconnect();
    delay(100);

    _bootProgress = progress;
    bool ok = performOta(url, md5, bootProgress);
    _bootProgress = nullptr;
    if (ok) {
        _boot.state = OtaBootState::Rebooting;
        if (progress) progress(_boot.total, _boot.total);
        Serial.println("[OTA] Rebooting in 2 seconds...");
        delay(2000);
        ESP.restart();
    }

    // Failure: performOta() restored WiFi if it had shut it down; bring MQTT
    // back (mqttUpdate restarts it), NTRIP reconnects on its own. No retry
    // until the next boot.
    _boot.state = OtaBootState::Skipped;
    snprintf(_boot.text, sizeof(_boot.text), "update failed: %s",
             _failReason[0] ? _failReason : "error");
    mqttResume();
    logMsg("[OTA] %s (no retry until next boot)", _boot.text);
    if (progress) progress(0, 0);
}
#endif // MODE_ROVER

#endif // OTA_ENABLED
