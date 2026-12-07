#ifdef MODE_STATIONARY

#include "ntrip_broadcaster.h"
#include "config.h"
#include "secrets.h"
#include "ca_bundle.h"
#include "clock_sync.h"
#include "gnss.h"
#include "logger.h"
#include "wifi_manager.h"
#include <WiFi.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <Arduino.h>

// ── Per-caster state machine ─────────────────────────────────────────────────
enum class NtripState { DISCONNECTED, CONNECTING, HANDSHAKING, STREAMING };

static constexpr int    MAX_CASTERS  = 8;
static constexpr size_t RESP_LINE_LEN = 96;

struct CasterConnection {
    // WiFiClientSecure for TLS entries, WiFiClient otherwise. Allocated once
    // at init; WiFiClientSecure derives from WiFiClient, so write()/available()/
    // connected()/stop() are the same virtual calls for both.
    WiFiClient* client         = nullptr;
    bool        tls            = false;
    NtripState  state          = NtripState::DISCONNECTED;
    uint32_t    lastDataMs     = 0;
    uint32_t    reconnectAfter = 0;
    uint8_t     failures       = 0;      // consecutive connect failures (back-off)
    bool        waitClockLogged = false;
    char        resp[RESP_LINE_LEN];     // first reply line being assembled
    size_t      respLen        = 0;
};

static CasterConnection _casters[MAX_CASTERS]; // actual count from secrets
static int              _casterCount = 0;
static uint8_t          _rtcmBuf[RTCM_BUF_LEN];
static uint32_t         _lastSuccessfulPushMs = 0;
static uint32_t         _corrCount = 0;

static bool timeReached(uint32_t t) {
    return (int32_t)(millis() - t) >= 0;
}

static void scheduleRetry(CasterConnection& c, uint32_t delayMs) {
    c.client->stop();
    c.state          = NtripState::DISCONNECTED;
    c.reconnectAfter = millis() + delayMs;
}

// Unreachable host / DNS / TLS failure: back off 5 s, 10 s, 20 s ... up to
// NTRIP_MAX_BACKOFF_MS, because each attempt blocks the loop (connect +
// handshake) and starves the other casters.
static void scheduleBackoff(CasterConnection& c) {
    uint32_t delayMs = NTRIP_RECONNECT_DELAY_MS;
    for (uint8_t i = 0; i < c.failures && delayMs < NTRIP_MAX_BACKOFF_MS; i++) delayMs *= 2;
    if (delayMs > NTRIP_MAX_BACKOFF_MS) delayMs = NTRIP_MAX_BACKOFF_MS;
    if (c.failures < 255) c.failures++;
    scheduleRetry(c, delayMs);
}

static void casterConnect(int idx) {
    const NtripCasterConfig& cfg = NTRIP_CASTERS[idx];
    CasterConnection& c = _casters[idx];

    // Certificate validity dates need the real time: wait for NTP.
    if (c.tls && !clockIsSet()) {
        if (!c.waitClockLogged) {
            logMsg("[NTRIP] %s:%d waiting for NTP before TLS connect", cfg.host, cfg.port);
            c.waitClockLogged = true;
        }
        c.state          = NtripState::DISCONNECTED;
        c.reconnectAfter = millis() + 1000;
        return;
    }

    logMsg("[NTRIP] Connecting to %s:%d/%s%s", cfg.host, cfg.port, cfg.mountpoint,
           c.tls ? " (TLS)" : "");
    uint32_t t0 = millis();
    IPAddress ip;
    if (!WiFi.hostByName(cfg.host, ip)) {   // resolve first: clear log, lwIP caches it
        logMsg("[NTRIP] DNS lookup for %s failed after %lu ms", cfg.host,
               (unsigned long)(millis() - t0));
        scheduleBackoff(c);
        return;
    }
    if (!c.client->connect(cfg.host, cfg.port, (int32_t)NTRIP_CONNECT_TIMEOUT_MS)) {
        if (c.tls) {
            char err[80] = "";
            static_cast<WiFiClientSecure*>(c.client)->lastError(err, sizeof(err));
            logMsg("[NTRIP] TLS connect to %s:%d failed after %lu ms: %s",
                   cfg.host, cfg.port, (unsigned long)(millis() - t0), err);
        } else {
            logMsg("[NTRIP] Connection to %s:%d failed after %lu ms",
                   cfg.host, cfg.port, (unsigned long)(millis() - t0));
        }
        scheduleBackoff(c);
        return;
    }

    // NTRIP v1 SOURCE protocol. Source-Agent must start with "NTRIP".
    String request =
        String("SOURCE ") + cfg.password + " /" + cfg.mountpoint + "\r\n" +
        "Source-Agent: NTRIP ESP32Caster/1.0 (" + WiFi.getHostname() + ")\r\n" +
        "\r\n";
    c.client->print(request);
    c.state      = NtripState::HANDSHAKING;
    c.respLen    = 0;
    c.lastDataMs = millis();
}

// Assemble the first reply line without blocking. Only "ICY 200" or
// "HTTP/1.1 200" means success; casters answer errors with plain lines such as
// "ERROR - Bad Password" or "ERROR - Mount Point Taken or Invalid".
static void casterProcessHandshake(int idx) {
    const NtripCasterConfig& cfg = NTRIP_CASTERS[idx];
    CasterConnection& c = _casters[idx];

    bool lineDone = false;
    while (!lineDone && c.client->available() > 0) {
        int ch = c.client->read();
        if (ch < 0) break;
        if (ch == '\n') { lineDone = true; break; }
        if (ch != '\r' && c.respLen < RESP_LINE_LEN - 1) c.resp[c.respLen++] = (char)ch;
    }
    c.resp[c.respLen] = '\0';

    if (!lineDone) {
        if (!c.client->connected() && c.client->available() <= 0) {
            logMsg("[NTRIP] %s:%d/%s closed without a reply%s%s", cfg.host, cfg.port,
                   cfg.mountpoint, c.respLen ? ": " : "", c.resp);
            scheduleBackoff(c);
        } else if (millis() - c.lastDataMs > NTRIP_TIMEOUT_MS) {
            logMsg("[NTRIP] %s:%d handshake timeout (no reply in %lu ms)",
                   cfg.host, cfg.port, (unsigned long)NTRIP_TIMEOUT_MS);
            scheduleBackoff(c);
        }
        return;
    }

    if (strncmp(c.resp, "ICY 200", 7) == 0 || strncmp(c.resp, "HTTP/1.1 200", 12) == 0) {
        logMsg("[NTRIP] %s:%d/%s accepted: %s", cfg.host, cfg.port, cfg.mountpoint, c.resp);
        c.state      = NtripState::STREAMING;
        c.failures   = 0;
        c.lastDataMs = millis();
        return;
    }

    logMsg("[NTRIP] %s:%d/%s refused: %s", cfg.host, cfg.port, cfg.mountpoint, c.resp);
    if (strstr(c.resp, "Bad Password") != nullptr) {
        // Retrying won't fix the password.
        logMsg("[NTRIP] Bad password for %s:%d, retry in %lu s", cfg.host, cfg.port,
               (unsigned long)(NTRIP_AUTH_BACKOFF_MS / 1000));
        scheduleRetry(c, NTRIP_AUTH_BACKOFF_MS);
    } else {
        // e.g. "Mount Point Taken": after a base power loss the caster frees the
        // mountpoint only after ~30 s, so keep retrying at the normal rate.
        scheduleRetry(c, NTRIP_RECONNECT_DELAY_MS);
    }
}

static void casterCheckStreamAlive(int idx) {
    CasterConnection& c = _casters[idx];

    // Broadcasting is one-way; discard anything the caster sends (e.g. the rest
    // of an HTTP header block) so the receive buffer never fills.
    while (c.client->available() > 0) {
        if (c.client->read() < 0) break;
    }

    if (!c.client->connected()) {
        logMsg("[NTRIP] Connection to caster #%d (%s) lost", idx, NTRIP_CASTERS[idx].host);
        scheduleRetry(c, NTRIP_RECONNECT_DELAY_MS);
    }
    // No receive timeout -- the caster sends nothing back.
}

// ── Public API ───────────────────────────────────────────────────────────────
void ntripBroadcasterInit() {
    _casterCount = (NTRIP_CASTER_COUNT < MAX_CASTERS) ? NTRIP_CASTER_COUNT : MAX_CASTERS;
    for (int i = 0; i < _casterCount; i++) {
        CasterConnection& c = _casters[i];
        c.tls = NTRIP_CASTERS[i].tls;
        if (c.tls) {
            auto* s = new WiFiClientSecure();
            s->setCACert(CA_BUNDLE_PEM);   // chain + host name check; never setInsecure()
            s->setHandshakeTimeout(NTRIP_TLS_HANDSHAKE_TIMEOUT_S);
            c.client = s;
        } else {
            c.client = new WiFiClient();
        }
        c.state          = NtripState::DISCONNECTED;
        c.reconnectAfter = millis();
    }
}

void ntripBroadcasterUpdate() {
    if (!wifiIsConnected()) return;

    // 1. Advance each caster's state machine
    for (int i = 0; i < _casterCount; i++) {
        CasterConnection& c = _casters[i];
        switch (c.state) {
            case NtripState::DISCONNECTED:
                if (timeReached(c.reconnectAfter)) {
                    c.state = NtripState::CONNECTING;
                    casterConnect(i);
                }
                break;
            case NtripState::CONNECTING:
                // handled synchronously in casterConnect()
                break;
            case NtripState::HANDSHAKING:
                casterProcessHandshake(i);
                break;
            case NtripState::STREAMING:
                casterCheckStreamAlive(i);
                break;
        }
    }

    // 2. Read RTCM bytes from ZED-F9P once per loop
    size_t nRead = gnssReadRtcm(_rtcmBuf, RTCM_BUF_LEN);
    if (nRead == 0) return;

    // 3. Forward to every STREAMING caster
    for (int i = 0; i < _casterCount; i++) {
        if (_casters[i].state == NtripState::STREAMING) {
            _casters[i].client->write(_rtcmBuf, nRead);
            _casters[i].lastDataMs = millis();
            _lastSuccessfulPushMs  = millis();
        }
    }
    _corrCount++;
}

void ntripBroadcasterStop() {
    for (int i = 0; i < _casterCount; i++) {
        CasterConnection& c = _casters[i];
        if (c.state != NtripState::DISCONNECTED) {
            c.client->stop();
        }
        c.state          = NtripState::DISCONNECTED;
        c.reconnectAfter = millis();
    }
}

bool ntripBroadcasterAnyConnected() {
    for (int i = 0; i < _casterCount; i++) {
        if (_casters[i].state == NtripState::STREAMING) return true;
    }
    return false;
}

uint16_t ntripBroadcasterCorrAgeSec() {
    if (_lastSuccessfulPushMs == 0) return 0;
    uint32_t elapsed = (millis() - _lastSuccessfulPushMs) / 1000;
    return (elapsed < 0xFFFF) ? (uint16_t)elapsed : 0xFFFF;
}

uint32_t ntripGetCorrCount() {
    return _corrCount;
}

#endif // MODE_STATIONARY
