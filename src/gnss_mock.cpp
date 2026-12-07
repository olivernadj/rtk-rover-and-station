#ifdef GNSS_MOCK

#include "gnss_mock.h"
#include "config.h"
#include <Arduino.h>
#include <esp_system.h>
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <WiFi.h>

// Position the real base reports (Prometheus, fw 0.12.1, TIME mode).
static constexpr int32_t MOCK_LAT    = 461566930;   // deg x 1e-7
static constexpr int8_t  MOCK_LAT_HP = 0;           // deg x 1e-9
static constexpr int32_t MOCK_LON    = 199614664;
static constexpr int8_t  MOCK_LON_HP = 1;
static constexpr int32_t MOCK_ALT_MM = 133241;      // mm above ellipsoid

static int32_t jitter(int32_t span) {   // uniform in [-span, +span]
    return (int32_t)(esp_random() % (uint32_t)(2 * span + 1)) - span;
}

bool gnssMockUpdate(GnssData& d) {
    static uint32_t lastMs = 0;
    if (d.valid && millis() - lastMs < 1000) return false;
    lastMs = millis();

    d.lat       = MOCK_LAT;
    d.latHp     = (int8_t)(MOCK_LAT_HP + jitter(3));
    d.lon       = MOCK_LON;
    d.lonHp     = (int8_t)(MOCK_LON_HP + jitter(3));
    d.alt       = MOCK_ALT_MM + jitter(2);
    d.siv       = (uint8_t)(24 + jitter(2));
    d.fix_type  = 5;     // TIME only: what a ZED-F9P in fixed-base mode reports
    d.carr_soln = 0;
    d.pdop      = (uint16_t)(90 + jitter(10));
    d.valid     = true;
    return true;
}

#ifdef MODE_STATIONARY

// ── RTCM3 framing ────────────────────────────────────────────────────────────
static void setBitsU(uint8_t* buf, int pos, int len, uint64_t val) {
    for (int i = len - 1; i >= 0; i--, pos++) {
        uint8_t mask = (uint8_t)(0x80u >> (pos % 8));
        if ((val >> i) & 1u) buf[pos / 8] |= mask;
        else                 buf[pos / 8] &= (uint8_t)~mask;
    }
}

static void setBitsS(uint8_t* buf, int pos, int len, int64_t val) {
    setBitsU(buf, pos, len, (uint64_t)val & ((len == 64) ? ~0ULL : ((1ULL << len) - 1)));
}

static uint32_t crc24q(const uint8_t* data, size_t len) {
    uint32_t crc = 0;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i] << 16;
        for (int b = 0; b < 8; b++) {
            crc <<= 1;
            if (crc & 0x1000000u) crc ^= 0x1864CFBu;
        }
    }
    return crc & 0xFFFFFFu;
}

// Wrap payload as D3 | 6 bits 0 + 10-bit length | payload | CRC-24Q.
static constexpr size_t MAX_PAYLOAD = 160;

static void emitFrame(const uint8_t* payload, size_t len, void (*push)(uint8_t)) {
    uint8_t frame[3 + MAX_PAYLOAD + 3];
    if (len > MAX_PAYLOAD) return;
    frame[0] = 0xD3;
    frame[1] = (uint8_t)((len >> 8) & 0x03);
    frame[2] = (uint8_t)(len & 0xFF);
    memcpy(frame + 3, payload, len);
    uint32_t crc = crc24q(frame, 3 + len);
    frame[3 + len]     = (uint8_t)(crc >> 16);
    frame[3 + len + 1] = (uint8_t)(crc >> 8);
    frame[3 + len + 2] = (uint8_t)crc;
    for (size_t i = 0; i < len + 6; i++) push(frame[i]);
}

// WGS84 geodetic -> ECEF in units of 0.1 mm (RTCM DF025-DF027).
static void ecef01mm(int64_t& x, int64_t& y, int64_t& z) {
    const double a  = 6378137.0;
    const double f  = 1.0 / 298.257223563;
    const double e2 = f * (2.0 - f);
    const double lat = (MOCK_LAT * 1e-7 + MOCK_LAT_HP * 1e-9) * M_PI / 180.0;
    const double lon = (MOCK_LON * 1e-7 + MOCK_LON_HP * 1e-9) * M_PI / 180.0;
    const double h   = MOCK_ALT_MM / 1000.0;
    const double n   = a / sqrt(1.0 - e2 * sin(lat) * sin(lat));
    x = llround((n + h) * cos(lat) * cos(lon) * 10000.0);
    y = llround((n + h) * cos(lat) * sin(lon) * 10000.0);
    z = llround((n * (1.0 - e2) + h) * sin(lat) * 10000.0);
}

// RTCM 1006: stationary antenna reference point with antenna height (21 bytes).
static size_t build1006(uint8_t* p) {
    static int64_t x = 0, y = 0, z = 0;
    if (x == 0) ecef01mm(x, y, z);
    memset(p, 0, 21);
    int i = 0;
    setBitsU(p, i, 12, 1006); i += 12;   // DF002 message number
    setBitsU(p, i, 12, 0);    i += 12;   // DF003 reference station id
    setBitsU(p, i, 6, 0);     i += 6;    // DF021 ITRF realization year
    setBitsU(p, i, 1, 1);     i += 1;    // DF022 GPS
    setBitsU(p, i, 1, 1);     i += 1;    // DF023 GLONASS
    setBitsU(p, i, 1, 1);     i += 1;    // DF024 Galileo
    setBitsU(p, i, 1, 0);     i += 1;    // DF141 physical reference station
    setBitsS(p, i, 38, x);    i += 38;   // DF025 ECEF-X
    setBitsU(p, i, 1, 0);     i += 1;    // DF142 single receiver oscillator
    setBitsU(p, i, 1, 0);     i += 1;    // DF001 reserved
    setBitsS(p, i, 38, y);    i += 38;   // DF026 ECEF-Y
    setBitsU(p, i, 2, 0);     i += 2;    // DF364 quarter cycle indicator
    setBitsS(p, i, 38, z);    i += 38;   // DF027 ECEF-Z
    setBitsU(p, i, 16, 0);    i += 16;   // DF028 antenna height
    return (size_t)(i + 7) / 8;          // 168 bits = 21 bytes
}

// RTCM 1230: GLONASS code-phase biases with no signals (4 bytes).
static size_t build1230(uint8_t* p) {
    memset(p, 0, 4);
    setBitsU(p, 0, 12, 1230);   // DF002
    setBitsU(p, 12, 12, 0);     // DF003 reference station id
    setBitsU(p, 24, 1, 0);      // DF421 bias indicator
    setBitsU(p, 25, 3, 0);      // DF001 reserved
    setBitsU(p, 28, 4, 0);      // DF422 FDMA signals mask (none)
    return 4;
}

// RTCM 1029: Unicode text string. Carries a sequence number, and pads the
// stream to a realistic volume: the caster relays a source that sends only
// ~30 B/s in ~3 s bunches (seen as "gaps" by mock_rover.py), while >= ~120 B/s
// is relayed every second. A real ZED-F9P base sends ~1 KB/s of MSM.
static size_t build1029(uint8_t* p, uint32_t seq) {
    char text[112];
    int n = snprintf(text, sizeof(text),
                     "BENCH MOCK %s seq=%06lu fw=%s -- not a real base, test data only ..........",
                     WiFi.getHostname(), (unsigned long)seq, FW_VERSION);
    if (n < 0) n = 0;
    if (n > (int)sizeof(text) - 1) n = sizeof(text) - 1;
    time_t now = time(nullptr);
    memset(p, 0, 9);
    setBitsU(p, 0, 12, 1029);                          // DF002
    setBitsU(p, 12, 12, 0);                            // DF003 reference station id
    setBitsU(p, 24, 16, (uint64_t)(now / 86400 + 40587)); // DF051 modified Julian day
    setBitsU(p, 40, 17, (uint64_t)(now % 86400));      // DF052 seconds of day (UTC)
    setBitsU(p, 57, 7, (uint64_t)n);                   // DF138 characters (ASCII: 1 each)
    setBitsU(p, 64, 8, (uint64_t)n);                   // DF139 UTF-8 code units
    memcpy(p + 9, text, (size_t)n);
    return 9 + (size_t)n;
}

void gnssMockRtcm(void (*push)(uint8_t)) {
    static uint32_t lastMs = 0;
    static uint32_t seconds = 0;
    if (lastMs != 0 && millis() - lastMs < 1000) return;
    lastMs = millis();

    uint8_t payload[MAX_PAYLOAD];
    emitFrame(payload, build1006(payload), push);
    emitFrame(payload, build1029(payload, seconds), push);
    if (seconds % 5 == 0) emitFrame(payload, build1230(payload), push);
    seconds++;
}

#endif // MODE_STATIONARY
#endif // GNSS_MOCK
