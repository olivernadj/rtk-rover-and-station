#ifdef MODE_ROVER

#include "ntrip_client.h"
#include "config.h"
#include "secrets.h"
#include "gnss.h"
#include "wifi_manager.h"
#include "logger.h"
#include <SparkFun_u-blox_GNSS_v3.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <Arduino.h>

// ── Base64 encoder ───────────────────────────────────────────────────────────
static String base64Encode(const String& input) {
    static const char* chars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    String result;
    result.reserve((input.length() + 2) / 3 * 4);
    int i = 0;
    uint8_t c3[3], c4[4];
    int len = (int)input.length();
    const uint8_t* bytes = (const uint8_t*)input.c_str();
    while (len--) {
        c3[i++] = *bytes++;
        if (i == 3) {
            c4[0] = (c3[0] & 0xfc) >> 2;
            c4[1] = ((c3[0] & 0x03) << 4) | ((c3[1] & 0xf0) >> 4);
            c4[2] = ((c3[1] & 0x0f) << 2) | ((c3[2] & 0xc0) >> 6);
            c4[3] = c3[2] & 0x3f;
            for (int j = 0; j < 4; j++) result += chars[c4[j]];
            i = 0;
        }
    }
    if (i) {
        for (int j = i; j < 3; j++) c3[j] = 0;
        c4[0] = (c3[0] & 0xfc) >> 2;
        c4[1] = ((c3[0] & 0x03) << 4) | ((c3[1] & 0xf0) >> 4);
        c4[2] = ((c3[1] & 0x0f) << 2) | ((c3[2] & 0xc0) >> 6);
        c4[3] = c3[2] & 0x3f;
        for (int j = 0; j < i + 1; j++) result += chars[c4[j]];
        while (i++ < 3) result += '=';
    }
    return result;
}

// ── State machine ────────────────────────────────────────────────────────────
enum class NtripState { DISCONNECTED, CONNECTING, HANDSHAKING, STREAMING };

static WiFiClient  _client;
static NtripState  _state          = NtripState::DISCONNECTED;
static uint32_t    _lastDataMs     = 0;
static uint32_t    _reconnectAfter = 0;
static uint8_t     _rtcmBuf[RTCM_BUF_LEN];
static uint32_t    _corrCount      = 0;
static uint32_t    _byteCount      = 0;
static char        _lastError[48]  = "";

static void setError(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void setError(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(_lastError, sizeof(_lastError), fmt, args);
    va_end(args);
}

// Log NTRIP state changes without flooding: repeat the same message at most
// once a minute (the client retries every NTRIP_RECONNECT_DELAY_MS).
static void logThrottled(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void logThrottled(const char* fmt, ...) {
    static char     last[LOG_BUF_LEN] = "";
    static uint32_t lastMs = 0;
    char buf[LOG_BUF_LEN];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (strcmp(buf, last) == 0 && millis() - lastMs < 60000UL) return;
    strncpy(last, buf, sizeof(last) - 1);
    lastMs = millis();
    logMsg("%s", buf);
}

static void scheduleRetry() {
    _client.stop();
    _state          = NtripState::DISCONNECTED;
    _reconnectAfter = millis() + NTRIP_RECONNECT_DELAY_MS;
}

static void startConnect() {
    _client.stop();
    if (!_client.connect(NTRIP_HOST, NTRIP_PORT, (int32_t)NTRIP_CONNECT_TIMEOUT_MS)) {
        logThrottled("[NTRIP] Connection to %s:%d failed", NTRIP_HOST, NTRIP_PORT);
        setError("cannot connect");
        scheduleRetry();
        return;
    }
    _client.setTimeout(1);   // seconds: bounds readStringUntil() in the handshake

    String request =
        String("GET /") + NTRIP_MOUNTPOINT + " HTTP/1.1\r\n" +
        "Host: " + NTRIP_HOST + "\r\n" +
        "Ntrip-Version: Ntrip/2.0\r\n" +
        "User-Agent: NTRIP ESP32Client/1.0 (" + WiFi.getHostname() + ")\r\n";
    if (NTRIP_USER[0] != '\0') {
        // Open mountpoints (e.g. iot.katatai.com:2101) need no login.
        request += "Authorization: Basic " +
                   base64Encode(String(NTRIP_USER) + ":" + NTRIP_PASSWORD) + "\r\n";
    }
    request += "\r\n";
    _client.print(request);
    _state      = NtripState::HANDSHAKING;
    _lastDataMs = millis();
}

// Only "ICY 200" / "HTTP/1.1 200" means streaming. Anything else (a sourcetable
// when no base is connected, "ERROR - ...", 401/404) is a failure: log it and
// retry at the normal rate.
static void processHandshake() {
    if (!_client.available()) {
        if (!_client.connected()) {
            logThrottled("[NTRIP] %s:%d/%s closed without a reply",
                         NTRIP_HOST, NTRIP_PORT, NTRIP_MOUNTPOINT);
            setError("closed without a reply");
            scheduleRetry();
        } else if (millis() - _lastDataMs > NTRIP_TIMEOUT_MS) {
            logThrottled("[NTRIP] Handshake timeout (no reply in %lu ms)",
                         (unsigned long)NTRIP_TIMEOUT_MS);
            setError("no reply from caster");
            scheduleRetry();
        }
        return;
    }

    String line = _client.readStringUntil('\n');
    line.trim();
    if (line.startsWith("ICY 200") || line.startsWith("HTTP/1.1 200")) {
        // Drain remaining HTTP headers
        while (_client.available()) {
            String h = _client.readStringUntil('\n');
            if (h == "\r" || h.length() == 0) break;
        }
        logMsg("[NTRIP] Streaming %s:%d/%s (%s)", NTRIP_HOST, NTRIP_PORT,
               NTRIP_MOUNTPOINT, line.c_str());
        _state      = NtripState::STREAMING;
        _lastDataMs = millis();
        _lastError[0] = '\0';
        return;
    }

    if (line.startsWith("SOURCETABLE")) {
        logThrottled("[NTRIP] /%s not available (no base connected?): %s",
                     NTRIP_MOUNTPOINT, line.c_str());
        setError("no base on /%s", NTRIP_MOUNTPOINT);
    } else {
        logThrottled("[NTRIP] /%s refused: %s", NTRIP_MOUNTPOINT, line.c_str());
        setError("%s", line.length() ? line.c_str() : "refused");
    }
    scheduleRetry();
}

static void processStream() {
    int avail = _client.available();
    if (avail <= 0) {
        if (!_client.connected()) {
            logThrottled("[NTRIP] Stream closed by caster");
            setError("stream closed by caster");
            scheduleRetry();
        } else if (millis() - _lastDataMs > NTRIP_TIMEOUT_MS) {
            logThrottled("[NTRIP] No data for %lu ms, reconnecting",
                         (unsigned long)NTRIP_TIMEOUT_MS);
            setError("no data for %lu s", (unsigned long)(NTRIP_TIMEOUT_MS / 1000));
            scheduleRetry();
        }
        return;
    }

    size_t toRead = ((size_t)avail < RTCM_BUF_LEN) ? (size_t)avail : RTCM_BUF_LEN;
    size_t nRead  = _client.read(_rtcmBuf, toRead);
    if (nRead > 0) {
        gnssGetHandle().pushRawData(_rtcmBuf, nRead);
        gnssNotifyCorrPush();
        _corrCount++;
        _byteCount += nRead;
        _lastDataMs = millis();
    }
}

// ── Public API ───────────────────────────────────────────────────────────────
void ntripInit() {
    _state          = NtripState::DISCONNECTED;
    _reconnectAfter = 0;
}

void ntripUpdate() {
    if (!wifiIsConnected()) return;

    switch (_state) {
        case NtripState::DISCONNECTED:
            if ((int32_t)(millis() - _reconnectAfter) >= 0) {
                _state = NtripState::CONNECTING;
                startConnect();
            }
            break;
        case NtripState::CONNECTING:
            break;
        case NtripState::HANDSHAKING:
            processHandshake();
            break;
        case NtripState::STREAMING:
            processStream();
            break;
    }
}

bool ntripIsConnected() {
    return _state == NtripState::STREAMING;
}

void ntripOnWifiDisconnect() {
    _client.stop();
    _state          = NtripState::DISCONNECTED;
    _reconnectAfter = 0;
}

uint32_t ntripGetCorrCount() {
    return _corrCount;
}

uint32_t ntripBytesReceived() {
    return _byteCount;
}

const char* ntripLastError() {
    return (_state == NtripState::STREAMING) ? "" : _lastError;
}

#endif // MODE_ROVER
