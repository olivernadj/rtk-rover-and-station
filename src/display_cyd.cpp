#if defined(MODE_ROVER) && defined(BOARD_CYD)

#include "display_cyd.h"
#include "display_cyd_palette.h"
#include "ntrip_client.h"
#include "rover_gate.h"
#include "config.h"
#include "secrets.h"
#include "clock_sync.h"
#include "mqtt_manager.h"
#ifdef OTA_ENABLED
#include "ota_updater.h"
#endif
#include <Arduino.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <Preferences.h>
#include <time.h>
#include <stdio.h>
#include <math.h>
#include <string.h>

// NVS-backed preset persistence. Namespace stays open for the life of the
// process so writes after each savePreset are cheap.
static Preferences _prefs;
static constexpr const char* NVS_NAMESPACE = "rover-pres";

// Haptic flash duration after a tap or long-press. 250 ms matches the
// HUD's redraw interval -- guarantees at least one frame shows the flashed
// state even in the worst-case phase alignment.
static constexpr uint32_t FLASH_MS = 250;

// Rolling position buffer: one sample per NEW position (new NAV-PVT iTOW)
// that meets the accuracy gate conditions; cleared whenever a new position
// fails them, so an average never mixes in float / inaccurate positions.
// 64 slots = 16 s at 4 Hz, enough for the 10 s preset window (~40 samples).
namespace {
struct PositionSample {
    double   lat_deg;
    double   lon_deg;
    float    alt_m;
    uint32_t ms;
};
constexpr size_t   POSBUF_SIZE    = 64;
static_assert(POSBUF_SIZE >= (PRESET_AVG_WINDOW_MS / 1000 + 2) * ROVER_NAV_RATE_HZ,
              "position buffer too small for the preset averaging window");
PositionSample _posBuf[POSBUF_SIZE];
size_t _posBufHead  = 0;
size_t _posBufCount = 0;

void appendPositionSample(double lat, double lon, float alt) {
    _posBuf[_posBufHead] = {lat, lon, alt, millis()};
    _posBufHead = (_posBufHead + 1) % POSBUF_SIZE;
    if (_posBufCount < POSBUF_SIZE) _posBufCount++;
}

void clearPositionSamples() {
    _posBufCount = 0;
}

struct AvgPosition { double lat_deg; double lon_deg; float alt_m; size_t n; bool valid; };

// Average of the newest samples: at most maxN of them, and only those within
// the last windowMs. valid=false when the buffer is empty.
AvgPosition computeAvgPosition(size_t maxN, uint32_t windowMs) {
    uint32_t now = millis();
    double sumLat = 0.0, sumLon = 0.0, sumAlt = 0.0;
    size_t n = 0;
    for (size_t i = 0; i < _posBufCount && n < maxN; ++i) {
        const PositionSample& s = _posBuf[(_posBufHead + POSBUF_SIZE - 1 - i) % POSBUF_SIZE];
        if (now - s.ms > windowMs) break;
        sumLat += s.lat_deg;
        sumLon += s.lon_deg;
        sumAlt += s.alt_m;
        n++;
    }
    if (n == 0) return {0, 0, 0, 0, false};
    return {sumLat / n, sumLon / n, (float)(sumAlt / n), n, true};
}

// Live readout: the last LIVE_AVG_SAMPLES positions (0.5 s at 4 Hz).
AvgPosition liveAvg()   { return computeAvgPosition(LIVE_AVG_SAMPLES, PRESET_AVG_WINDOW_MS); }
// Preset save: every position of the last PRESET_AVG_WINDOW_MS (10 s).
AvgPosition presetAvg() { return computeAvgPosition(POSBUF_SIZE, PRESET_AVG_WINDOW_MS); }
} // namespace

// ---- 4-bit sprite with custom palette --------------------------------------
//
// ESP32-WROOM-32 max contiguous DRAM is ~110 KB, so a 320x240x16bpp sprite
// (153 KB) won't fit. Instead we use a 4-bit sprite with a 16-entry custom
// palette: 320*240/2 = 38 KB, fits comfortably and gives us one atomic SPI
// burst per frame. pushSprite expands the 4-bit indices through the palette
// to RGB565 as it transfers to the panel.
//
// All drawing calls on `frame` take palette INDICES (0..15) as the color
// argument, not RGB565 values.

static TFT_eSPI    tft;
static TFT_eSprite frame(&tft);
static bool        _spriteReady = false;

static constexpr int W = 320;
static constexpr int H = 240;

// Palette indices -- order doesn't matter, but must match `palette16[]` below.
enum : uint8_t {
    PI_BG         = 0,
    PI_SURFACE    = 1,
    PI_BORDER     = 2,
    PI_TEXT       = 3,
    PI_TEXT_DIM   = 4,
    PI_ACCENT     = 5,
    PI_OK_GREEN   = 6,
    PI_WARN_AMBER = 7,
    PI_BAD_RED    = 8,
    PI_IDLE_GRAY  = 9,
    PI_BLACK      = 10,
    // Boot screen (terminal look)
    PI_TERM       = 11,   // default terminal text
    PI_T_GREEN    = 12,   // [ OK ]
    PI_T_CYAN     = 13,   // [ .. ]
    PI_T_YELLOW   = 14,   // [WARN], DO NOT POWER OFF
    PI_T_RED      = 15,   // [FAIL]
};

static uint16_t palette16[16] = {
    palette::BG,         // 0
    palette::SURFACE,    // 1
    palette::BORDER,     // 2
    palette::TEXT,       // 3
    palette::TEXT_DIM,   // 4
    palette::ACCENT,     // 5
    palette::OK_GREEN,   // 6
    palette::WARN_AMBER, // 7
    palette::BAD_RED,    // 8
    palette::IDLE_GRAY,  // 9
    TFT_BLACK,           // 10 (pill letter on colored pill)
    RGB565(200, 200, 200), // 11 terminal text
    RGB565( 59, 209, 111), // 12 boot [ OK ]
    RGB565( 60, 200, 230), // 13 boot [ .. ]
    RGB565(242, 194,  48), // 14 boot [WARN]
    RGB565(255,  90,  90), // 15 boot [FAIL]
};

static uint8_t ageColorIdx(float age_s) {
    if (age_s < 5.0f)  return PI_OK_GREEN;
    if (age_s < 15.0f) return PI_WARN_AMBER;
    return PI_BAD_RED;
}

// ---- formatting helpers ----------------------------------------------------

static void fmtDist(char* out, size_t n, float m) {
    float mag = fabsf(m);
    if (mag < 100.0f)        snprintf(out, n, "%.2f m", m);
    else if (mag < 1000.0f)  snprintf(out, n, "%.1f m", m);
    else                     snprintf(out, n, "%.2f km", m / 1000.0f);
}

static void fmtLat(char* out, size_t n, double lat) {
    snprintf(out, n, "%.6f %c", fabs(lat), lat >= 0 ? 'N' : 'S');
}

static void fmtLon(char* out, size_t n, double lon) {
    snprintf(out, n, "%.6f %c", fabs(lon), lon >= 0 ? 'E' : 'W');
}

static void fmtAlt(char* out, size_t n, float alt) {
    snprintf(out, n, "%.2f m", alt);
}

static int wifiBars(int rssi) {
    int bars = (rssi + 95) / 10;
    if (bars < 1) bars = 1;
    if (bars > 4) bars = 4;
    return bars;
}

// Horizontal ground distance in metres between two WGS-84 lat/lon points.
// Equirectangular projection is accurate enough at walking scale (<1 km);
// we avoid the full haversine sqrt/trig for speed.
static float horizDistM(double lat1, double lon1, double lat2, double lon2) {
    constexpr double R = 6371000.0;
    constexpr double DEG2RAD = M_PI / 180.0;
    double meanLat = (lat1 + lat2) * 0.5 * DEG2RAD;
    double x = (lon2 - lon1) * DEG2RAD * cos(meanLat);
    double y = (lat2 - lat1) * DEG2RAD;
    return (float)(sqrt(x * x + y * y) * R);
}

static void drawArrowHoriz(int cx, int cy, int w, int h, uint8_t colorIdx) {
    int left   = cx - w / 2;
    int right  = cx + w / 2;
    int headW  = h / 2;
    int shaftL = left  + headW;
    int shaftR = right - headW;
    frame.drawFastHLine(shaftL, cy - 1, shaftR - shaftL, colorIdx);
    frame.drawFastHLine(shaftL, cy,     shaftR - shaftL, colorIdx);
    frame.drawFastHLine(shaftL, cy + 1, shaftR - shaftL, colorIdx);
    frame.fillTriangle(left,  cy, shaftL, cy - headW, shaftL, cy + headW, colorIdx);
    frame.fillTriangle(right, cy, shaftR, cy - headW, shaftR, cy + headW, colorIdx);
}

static void drawArrowVert(int cx, int cy, int w, int h, uint8_t colorIdx) {
    int top    = cy - h / 2;
    int bottom = cy + h / 2;
    int headH  = w / 2;
    int shaftT = top    + headH;
    int shaftB = bottom - headH;
    frame.drawFastVLine(cx - 1, shaftT, shaftB - shaftT, colorIdx);
    frame.drawFastVLine(cx,     shaftT, shaftB - shaftT, colorIdx);
    frame.drawFastVLine(cx + 1, shaftT, shaftB - shaftT, colorIdx);
    frame.fillTriangle(cx, top,    cx - headH, shaftT, cx + headH, shaftT, colorIdx);
    frame.fillTriangle(cx, bottom, cx - headH, shaftB, cx + headH, shaftB, colorIdx);
}

// ---- section draws (operate on the 4-bit sprite; color args = palette idx) -

void CydDisplay::drawHeader() {
    frame.fillRect(0, 0, W, 18, PI_SURFACE);
    frame.drawFastHLine(0, 18, W, PI_BORDER);

    int bars = wifiBars(_state.wifi_rssi);
    for (int i = 0; i < 4; ++i) {
        int barH = 2 + i * 2;
        int x    = 5 + i * 3;
        frame.fillRect(x, 14 - barH, 2, barH, (i < bars) ? PI_ACCENT : PI_IDLE_GRAY);
    }

    frame.setTextFont(2);   // built-in 16px bitmap; more compact than 9pt GFX
    frame.setTextDatum(TL_DATUM);
    frame.setTextColor(PI_TEXT_DIM, PI_SURFACE);
    // SSID truncated to 12 chars so long names don't run into the NTRIP dot
    // at x=166; RSSI shown as a bare negative number, strength indicated by
    // the bar graph to the left.
    char buf[48];
    snprintf(buf, sizeof(buf), "%.12s %d", _state.wifi_ssid, _state.wifi_rssi);
    frame.drawString(buf, 20, 1);

    uint8_t ntripCol = _state.ntrip_ok ? PI_OK_GREEN : PI_BAD_RED;
    frame.fillCircle(169, 9, 3, ntripCol);
    frame.drawString("NTRIP", 176, 1);

    frame.setTextDatum(TR_DATUM);
    frame.drawString(_state.time_local, W - 6, 1);
}

void CydDisplay::drawPresetPill() {
    // Haptic: pill overrides to accent-blue for FLASH_MS after selectPreset().
    uint8_t colorIdx = (millis() < _pillFlashUntilMs) ? PI_ACCENT
                                                      : ageColorIdx(_state.corr_age);
    constexpr int x = 6, y = 26, w = 68, h = 48, r = 6;
    frame.fillRoundRect(x, y, w, h, r, colorIdx);
    frame.fillRect(x + w - r, y, r, h, colorIdx);

    frame.setFreeFont(&FreeSansBold18pt7b);
    frame.setTextDatum(MC_DATUM);
    frame.setTextColor(PI_BLACK, colorIdx);
    char letter[2] = {(char)('A' + _state.selected), 0};
    frame.drawString(letter, x + w / 2, y + h / 2 + 2);
}

void CydDisplay::drawCoords() {
    constexpr int lx = 74,  ly = 26, lw = 118, lh = 48;
    constexpr int rx = 196, ry = 26, rw = 118, rh = 48;

    frame.fillRect(lx, ly, lw, lh, PI_SURFACE);
    frame.drawRect(lx, ly, lw, lh, PI_BORDER);
    frame.fillRect(rx, ry, rw, rh, PI_SURFACE);
    frame.drawRect(rx, ry, rw, rh, PI_BORDER);

    frame.setTextFont(2);   // built-in 16px bitmap; tighter per-char than GFX FreeMono9pt
    frame.setTextDatum(TR_DATUM);
    frame.setTextColor(PI_TEXT, PI_SURFACE);

    char latBuf[24], lonBuf[24], altBuf[24];
    if (_state.preset_saved[_state.selected]) {
        fmtLat(latBuf, sizeof(latBuf), _state.preset_lat[_state.selected]);
        fmtLon(lonBuf, sizeof(lonBuf), _state.preset_lon[_state.selected]);
        fmtAlt(altBuf, sizeof(altBuf), _state.preset_alt[_state.selected]);
    } else {
        strcpy(latBuf, "-"); strcpy(lonBuf, "-"); strcpy(altBuf, "-");
    }
    frame.drawString(latBuf, lx + lw - 6, ly + 3);
    frame.drawString(lonBuf, lx + lw - 6, ly + 3 + 14);
    frame.drawString(altBuf, lx + lw - 6, ly + 3 + 28);

    if (_blanked) {
        // Gate lost: never show a position that may be wrong.
        strcpy(latBuf, "--.--"); strcpy(lonBuf, "--.--"); strcpy(altBuf, "--.--");
    } else {
        fmtLat(latBuf, sizeof(latBuf), _state.lat_deg);
        fmtLon(lonBuf, sizeof(lonBuf), _state.lon_deg);
        fmtAlt(altBuf, sizeof(altBuf), _state.alt_m);
    }
    frame.drawString(latBuf, rx + rw - 6, ry + 3);
    frame.drawString(lonBuf, rx + rw - 6, ry + 3 + 14);
    frame.drawString(altBuf, rx + rw - 6, ry + 3 + 28);
}

void CydDisplay::drawDelta() {
    bool saved = _state.preset_saved[_state.selected];

    if (!saved) {
        char msg[32];
        snprintf(msg, sizeof(msg), "HOLD  %c  TO SAVE", (char)('A' + _state.selected));
        frame.setFreeFont(&FreeSansBold9pt7b);
        frame.setTextDatum(MC_DATUM);
        frame.setTextColor(PI_ACCENT, PI_BG);
        frame.drawString(msg, W / 2, 112);

        frame.setTextFont(2);
        frame.setTextColor(PI_TEXT_DIM, PI_BG);
        frame.drawString("the current position here", W / 2, 136);
        return;
    }

    drawArrowHoriz(24, 102, 28, 14, PI_TEXT_DIM);
    drawArrowVert (24, 142, 14, 28, PI_TEXT_DIM);

    frame.setTextFont(4);   // 26px bitmap -- approx 14pt, sits between 12/18pt GFX
    frame.setTextDatum(TR_DATUM);
    frame.setTextColor(PI_TEXT, PI_BG);

    char buf[20];
    if (_blanked) {
        frame.drawString("--.--", W - 10, 89);
        frame.drawString("--.--", W - 10, 129);
        return;
    }
    fmtDist(buf, sizeof(buf), _state.preset_dh[_state.selected]);
    frame.drawString(buf, W - 10, 89);
    fmtDist(buf, sizeof(buf), _state.preset_dv[_state.selected]);
    frame.drawString(buf, W - 10, 129);
}

// Red bar between the delta band and the stats row (reserved space, so the
// layout never jumps): "NOT ACCURATE · <failing item>".
void CydDisplay::drawNotAccurateBar() {
    const GateStatus& g = gateGet();
    char why[32];
    if (g.okNow) snprintf(why, sizeof(why), "SETTLING %.1f s", g.holdMs / 1000.0f);
    else         gateFailText(g, why, sizeof(why));

    constexpr int y = 158, h = 18;
    frame.fillRect(0, y, W, h, PI_BAD_RED);
    frame.setTextFont(2);
    frame.setTextDatum(ML_DATUM);
    frame.setTextColor(PI_BLACK, PI_BAD_RED);
    const char* left = "NOT ACCURATE";
    int wl = frame.textWidth(left);
    int wr = frame.textWidth(why);
    int x  = (W - (wl + 14 + wr)) / 2;
    frame.drawString(left, x, y + h / 2);
    frame.fillRect(x + wl + 6, y + h / 2 - 1, 3, 3, PI_BLACK);   // middle dot
    frame.drawString(why, x + wl + 14, y + h / 2);
}

void CydDisplay::drawStats() {
    constexpr int y = 179;

    uint8_t ageCol = ageColorIdx(_state.corr_age);

    frame.setTextFont(2);   // 16px bitmap; tighter than 9pt GFX, fits the row

    char satsVal[8], ageVal[16], hdopVal[8];
    snprintf(satsVal, sizeof(satsVal), "%u", _state.siv);
    snprintf(ageVal,  sizeof(ageVal),  "%4.1f s", _state.corr_age);
    snprintf(hdopVal, sizeof(hdopVal), "%.1f", _state.hdop);

    frame.setTextDatum(TL_DATUM);
    frame.setTextColor(PI_TEXT_DIM, PI_BG);
    frame.drawString("SATS", 64,  y);
    frame.drawString("AGE",  144, y);
    frame.drawString("HDOP", 226, y);

    frame.setTextDatum(TR_DATUM);
    frame.setTextColor(PI_TEXT, PI_BG);
    frame.drawString(satsVal, 120, y);
    frame.setTextColor(ageCol, PI_BG);
    frame.drawString(ageVal,  216, y);
    frame.setTextColor(PI_TEXT, PI_BG);
    frame.drawString(hdopVal, 294, y);
}

void CydDisplay::drawButtons() {
    frame.drawFastHLine(0, 195, W, PI_BORDER);

    constexpr int pad = 4, y0 = 200, h = 34;
    constexpr int btnW = (W - pad * 5) / 4;  // 75

    frame.setFreeFont(&FreeSansBold12pt7b);
    frame.setTextDatum(MC_DATUM);

    uint32_t now = millis();
    for (int i = 0; i < 4; ++i) {
        int x0 = pad + i * (btnW + pad);
        bool selected = (i == _state.selected);
        bool saved    = _state.preset_saved[i];
        bool flash    = (now < _buttonFlashUntilMs[i]);   // save-confirmation flash

        uint8_t fill, stroke, textCol;
        bool thick;
        if (flash)           { fill = PI_ACCENT;  stroke = PI_ACCENT; textCol = PI_BLACK;    thick = true;  }
        else if (selected)   { fill = PI_SURFACE; stroke = PI_ACCENT; textCol = PI_ACCENT;   thick = true;  }
        else if (saved)      { fill = PI_SURFACE; stroke = PI_BORDER; textCol = PI_TEXT;     thick = false; }
        else                 { fill = PI_BG;      stroke = PI_BORDER; textCol = PI_TEXT_DIM; thick = false; }

        frame.fillRoundRect(x0, y0, btnW, h, 5, fill);
        frame.drawRoundRect(x0, y0, btnW, h, 5, stroke);
        if (thick) frame.drawRoundRect(x0 + 1, y0 + 1, btnW - 2, h - 2, 4, stroke);

        char letter[2] = {(char)('A' + i), 0};
        frame.setTextColor(textCol, fill);
        frame.drawString(letter, x0 + btnW / 2, y0 + h / 2 + 1);
    }
}

// ---- fake-state rotator ----------------------------------------------------

#ifdef CYD_FAKE_STATE
void CydDisplay::rotateFakeState() {
    uint32_t now = millis();

    _state.selected = (now / 4000) % 4;
    _state.corr_age = fmodf(now / 1000.0f, 20.0f);

    float w = sinf(now / 1500.0f) * 0.000005f;
    _state.lat_deg = 47.498232 + w;
    _state.lon_deg = 19.023914 + w;
    _state.alt_m   = 137.40f + w * 100.0f;

    float breathe = sinf(now / 800.0f);
    if (_state.selected == 0) {
        _state.preset_dh[0] = 0.12f + breathe * 0.03f;
        _state.preset_dv[0] = 0.01f + breathe * 0.01f;
    } else if (_state.selected == 1) {
        _state.preset_dh[1] = 12.40f + breathe * 0.5f;
        _state.preset_dv[1] = -1.80f;
    } else if (_state.selected == 2) {
        _state.preset_dh[2] = 187.0f + breathe * 2.0f;
        _state.preset_dv[2] = 6.20f;
    }
}
#endif

// ---- preset NVS persistence + state mutators ------------------------------

void CydDisplay::loadPresetsFromNvs() {
    char key[8];
    for (int i = 0; i < 4; ++i) {
        snprintf(key, sizeof(key), "s%d", i);
        if (!_prefs.getBool(key, false)) continue;
        _state.preset_saved[i] = true;
        snprintf(key, sizeof(key), "lat%d", i);
        _state.preset_lat[i] = _prefs.getDouble(key, 0.0);
        snprintf(key, sizeof(key), "lon%d", i);
        _state.preset_lon[i] = _prefs.getDouble(key, 0.0);
        snprintf(key, sizeof(key), "alt%d", i);
        _state.preset_alt[i] = _prefs.getFloat(key, 0.0f);
        if (i == 0) _autoSavedA = true;   // don't overwrite a user-saved A with the first-fix auto-save
    }
}

void CydDisplay::writePresetToNvs(uint8_t i) {
    if (i >= 4) return;
    char key[8];
    snprintf(key, sizeof(key), "s%d", i);
    _prefs.putBool(key, _state.preset_saved[i]);
    if (!_state.preset_saved[i]) return;
    snprintf(key, sizeof(key), "lat%d", i);
    _prefs.putDouble(key, _state.preset_lat[i]);
    snprintf(key, sizeof(key), "lon%d", i);
    _prefs.putDouble(key, _state.preset_lon[i]);
    snprintf(key, sizeof(key), "alt%d", i);
    _prefs.putFloat(key, _state.preset_alt[i]);
}

void CydDisplay::selectPreset(uint8_t i) {
    if (i >= 4) return;
    _state.selected = i;
    _pillFlashUntilMs = millis() + FLASH_MS;
    Serial.printf("[HUD] select preset %c\n", (char)('A' + i));
}

void CydDisplay::savePreset(uint8_t i) {
    if (i >= 4) return;
    // Only while the gate holds (numbers on screen): never save a position
    // that may be wrong.
    if (!_hudMode || !gateGet().passed) {
        Serial.printf("[HUD] savePreset %c skipped (not accurate)\n", (char)('A' + i));
        return;
    }
    // Average of every accurate position of the last PRESET_AVG_WINDOW_MS so
    // the saved point isn't biased by a single noisy sample.
    AvgPosition avg = presetAvg();
    if (!avg.valid) {
        Serial.printf("[HUD] savePreset %c skipped (no samples)\n", (char)('A' + i));
        return;
    }

    _state.preset_saved[i] = true;
    _state.preset_lat[i]   = avg.lat_deg;
    _state.preset_lon[i]   = avg.lon_deg;
    _state.preset_alt[i]   = avg.alt_m;
    writePresetToNvs(i);
    _buttonFlashUntilMs[i] = millis() + FLASH_MS;
    Serial.printf("[HUD] saved preset %c at %.8f,%.8f,%.3fm (avg of %u positions, last %lu s)\n",
                  (char)('A' + i), avg.lat_deg, avg.lon_deg, avg.alt_m,
                  (unsigned)avg.n, (unsigned long)(PRESET_AVG_WINDOW_MS / 1000));
}

// ---- boot screen -----------------------------------------------------------
//
// Linux-style boot log in the GLCD 6x8 font (53x30 chars), black background,
// one line per stage, updated in place every redraw. Design reference:
// docs/boot-screen-drafts.html. Shown until the accuracy gate first passes.

namespace {
constexpr int TERM_X0  = 6;    // left margin, px
constexpr int TERM_Y0  = 5;    // header baseline row, px
constexpr int ROW_H    = 8;    // line pitch, px (GLCD glyphs are 8 px tall)
constexpr int ROW0_Y   = 21;   // first stage line
constexpr int VAL_COL  = 20;   // value column ("[ OK ] Name         value")
constexpr int LAST_COL = 51;   // (320 - 6) / 6 = 52 full columns: 0..51
constexpr int VAL_CHARS = LAST_COL - VAL_COL + 1;   // value width up to the right edge

enum class Tag : uint8_t { Ok, Warn, Fail, Skip, Wait };

int rowY(int row) { return ROW0_Y + row * ROW_H; }

// Draw text at a character column; '\x7f' renders as a middle dot (the GLCD
// font has none in its ASCII range).
int termText(int col, int y, const char* s, uint8_t color) {
    int x = TERM_X0 + col * 6;
    for (; *s; ++s, x += 6) {
        if (*s == '\x7f') { frame.fillRect(x + 2, y + 3, 2, 2, color); continue; }
        // GLCD 6x8 font (classic glyph renderer), palette indices as colours.
        frame.drawChar(x, y, (uint16_t)(uint8_t)*s, color, PI_BLACK, 1);
    }
    return (x - TERM_X0) / 6;   // column after the text
}

void drawTag(int y, Tag t) {
    switch (t) {
        case Tag::Ok:   termText(0, y, "[ OK ]", PI_T_GREEN);  break;
        case Tag::Warn: termText(0, y, "[WARN]", PI_T_YELLOW); break;
        case Tag::Fail: termText(0, y, "[FAIL]", PI_T_RED);    break;
        case Tag::Skip: termText(0, y, "[SKIP]", PI_TEXT_DIM); break;
        case Tag::Wait: termText(0, y, "[ .. ]", PI_T_CYAN);   break;
    }
}

void drawStage(int row, Tag t, const char* name, const char* value,
               uint8_t valueColor = PI_TERM) {
    int y = rowY(row);
    drawTag(y, t);
    termText(7, y, name, PI_TERM);
    char v[VAL_CHARS + 1];
    snprintf(v, sizeof(v), "%s", value);
    termText(VAL_COL, y, v, valueColor);
}

// Accuracy in mm -> compact text, at most 6 chars: "1.8 cm", "15 cm", "2.3 m".
void fmtAcc(char* out, size_t n, uint32_t mm) {
    if (mm < 100)          snprintf(out, n, "%.1f cm", mm / 10.0f);
    else if (mm < 1000)    snprintf(out, n, "%.0f cm", mm / 10.0f);
    else if (mm < 100000)  snprintf(out, n, "%.1f m", mm / 1000.0f);
    else                   snprintf(out, n, ">99 m");
}

const char SPINNER[4] = {'|', '/', '-', '\\'};

// ---- boot-screen inputs: live modules, or a fake timeline ------------------
#ifdef CYD_FAKE_STATE
float    fakeT()         { return millis() / 1000.0f; }
bool     bvGnssError()   { return false; }
bool     bvGnssStale()   { return false; }
bool     bvWifiUp()      { return fakeT() > 2.0f; }
void     bvSsid(char* o, size_t n) { snprintf(o, n, "Hotspot-5G"); }
int      bvRssi()        { return -58; }
bool     bvClockSet()    { return fakeT() > 3.0f; }
bool     bvMqttUp()      { return fakeT() > 5.0f; }
bool     bvNtripUp()     { return fakeT() > 6.0f; }
const char* bvNtripErr() { return ""; }
uint32_t bvNtripBytes()  { return fakeT() > 6.0f ? (uint32_t)((fakeT() - 6.0f) * 1100.0f) : 0; }
#else
bool     bvGnssError()   { return gnssHasError(); }
bool     bvGnssStale()   { return gnssLiveAgeMs() > ACC_GATE_GNSS_STALE_MS; }
bool     bvWifiUp()      { return WiFi.isConnected(); }
void     bvSsid(char* o, size_t n) { snprintf(o, n, "%s", WiFi.SSID().c_str()); }
int      bvRssi()        { return WiFi.RSSI(); }
bool     bvClockSet()    { return clockIsSet(); }
bool     bvMqttUp()      { return mqttIsConnected(); }
bool     bvNtripUp()     { return ntripIsConnected(); }
const char* bvNtripErr() { return ntripLastError(); }
uint32_t bvNtripBytes()  { return ntripBytesReceived(); }
#endif

// OTA line state for the boot screen.
enum class BootOta : uint8_t { Waiting, Checking, Current, Updating, Skipped, Disabled };

BootOta bvOta() {
#if defined(CYD_FAKE_STATE)
    return fakeT() > 4.0f ? BootOta::Current : BootOta::Waiting;
#elif defined(OTA_ENABLED)
    switch (otaBootStatus().state) {
        case OtaBootState::Waiting:     return BootOta::Waiting;
        case OtaBootState::Checking:    return BootOta::Checking;
        case OtaBootState::Current:     return BootOta::Current;
        case OtaBootState::Skipped:     return BootOta::Skipped;
        default:                        return BootOta::Updating;
    }
#else
    return BootOta::Disabled;
#endif
}
} // namespace

void CydDisplay::renderBoot() {
    uint32_t now = millis();
    const GateStatus& g = gateGet();
    char v[64];

    frame.fillSprite(PI_BLACK);
    frame.setTextFont(1);   // GLCD; also clears any GFX free font (drawChar needs it)
    frame.setTextSize(1);

    // Header + rule
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "RTK Rover %s \x7f %s \x7f CYD", FW_VERSION, WiFi.getHostname());
    termText(0, TERM_Y0, hdr, PI_TEXT);
    frame.drawFastHLine(TERM_X0, 16, W - 2 * TERM_X0, PI_IDLE_GRAY);

    bool wifiUp  = bvWifiUp();
    bool clockOk = bvClockSet();

    // 0 GNSS
    if (bvGnssError())
        drawStage(0, Tag::Fail, "GNSS", "no ZED-F9P on I2C (SDA22/SCL27)", PI_T_RED);
    else if (!g.haveData)
        drawStage(0, Tag::Wait, "GNSS", "waiting for data");
    else if (bvGnssStale())
        drawStage(0, Tag::Fail, "GNSS", "no data from ZED-F9P", PI_T_RED);
    else {
        snprintf(v, sizeof(v), "ZED-F9P on I2C, %u Hz", (unsigned)ROVER_NAV_RATE_HZ);
        drawStage(0, Tag::Ok, "GNSS", v);
    }

    // 1 WiFi
    if (wifiUp) {
        char ssid[33];
        bvSsid(ssid, sizeof(ssid));
        snprintf(v, sizeof(v), "%.20s  %d dBm", ssid, bvRssi());
        drawStage(1, Tag::Ok, "WiFi", v);
    } else {
        drawStage(1, Tag::Wait, "WiFi", "connecting");
    }

    // 2 Time (needed only for OTA/MQTT TLS; never holds the main screen)
    if (clockOk) {
        time_t t = time(nullptr);
        struct tm tm_local;
        localtime_r(&t, &tm_local);
        strftime(v, sizeof(v), "%Y-%m-%d %H:%M:%S %Z", &tm_local);
        drawStage(2, Tag::Ok, "Time", v);
    } else {
        drawStage(2, Tag::Wait, "Time", wifiUp ? "waiting for NTP" : "waiting for WiFi");
    }

    // 3 Update (never blocks)
    BootOta ota = bvOta();
#ifdef OTA_ENABLED
#ifndef CYD_FAKE_STATE
    if (ota == BootOta::Updating) {
        const OtaBootStatus& st = otaBootStatus();
        snprintf(v, sizeof(v), "%s -> %s", FW_VERSION, st.newVersion);
        drawStage(3, Tag::Wait, "Update", v);
        unsigned pct = st.total ? (unsigned)((uint64_t)st.written * 100 / st.total) : 0;
        constexpr int BAR = 24;   // + "  100 %" ends at LAST_COL
        int filled = (int)(pct * BAR / 100);
        char bar[BAR + 1];
        memset(bar, '#', filled);
        bar[filled] = '\0';
        int col = termText(VAL_COL, rowY(4), bar, PI_T_CYAN);
        memset(bar, '-', BAR - filled);
        bar[BAR - filled] = '\0';
        col = termText(col, rowY(4), bar, PI_BORDER);
        snprintf(v, sizeof(v), "  %u %%", pct);
        termText(col, rowY(4), v, PI_TERM);
        if (st.state == OtaBootState::Rebooting)
            snprintf(v, sizeof(v), "verified, rebooting");
        else if (st.total && st.written >= st.total)
            snprintf(v, sizeof(v), "verifying image");
        else if (st.total)
            snprintf(v, sizeof(v), "%u KB of %u KB",
                     (unsigned)(st.written / 1024), (unsigned)(st.total / 1024));
        else
            snprintf(v, sizeof(v), "connecting");
        termText(VAL_COL, rowY(5), v, PI_TERM);
        termText(VAL_COL, rowY(7), "DO NOT POWER OFF", PI_T_YELLOW);
        return;   // the remaining stages are hidden while updating
    }
#endif
#endif
    switch (ota) {
        case BootOta::Waiting:  drawStage(3, Tag::Wait, "Update", "waiting for WiFi + time"); break;
        case BootOta::Checking: drawStage(3, Tag::Wait, "Update", "checking for update"); break;
        case BootOta::Current:
            snprintf(v, sizeof(v), "%s is current", FW_VERSION);
            drawStage(3, Tag::Ok, "Update", v);
            break;
        case BootOta::Skipped:
#if defined(OTA_ENABLED) && !defined(CYD_FAKE_STATE)
            drawStage(3, Tag::Skip, "Update", otaBootStatus().text, PI_TEXT_DIM);
#endif
            break;
        case BootOta::Disabled: drawStage(3, Tag::Skip, "Update", "OTA not enabled", PI_TEXT_DIM); break;
        case BootOta::Updating: break;   // handled above
    }

    // 4 MQTT (never blocks: WARN once it had its chance)
    bool otaSettled = (ota == BootOta::Current || ota == BootOta::Skipped ||
                       ota == BootOta::Disabled);
    if (bvMqttUp()) {
        drawStage(4, Tag::Ok, "MQTT", MQTT_HOST);
    } else if (!wifiUp || !clockOk || !otaSettled) {
        _mqttWaitSinceMs = 0;
        drawStage(4, Tag::Wait, "MQTT", "waiting for WiFi, time, update");
    } else {
        if (_mqttWaitSinceMs == 0) _mqttWaitSinceMs = now;
        if (now - _mqttWaitSinceMs > MQTT_NETWORK_TIMEOUT_MS + 5000UL)
            drawStage(4, Tag::Warn, "MQTT", "not connected, continuing", PI_T_YELLOW);
        else
            drawStage(4, Tag::Wait, "MQTT", "connecting");
    }

    // 5 NTRIP (blocking: no corrections, no RTK)
    uint32_t bytes = bvNtripBytes();
    if (_rateMs == 0 || now - _rateMs >= 1000) {
        if (_rateMs != 0)
            _ntripKBs = (bytes - _rateBytes) / 1024.0f * 1000.0f / (now - _rateMs);
        _rateMs    = now;
        _rateBytes = bytes;
    }
    if (bvNtripUp()) {
        snprintf(v, sizeof(v), "%s:%d  %.1f KB/s", NTRIP_HOST, NTRIP_PORT, _ntripKBs);
        drawStage(5, Tag::Ok, "NTRIP", v);
    } else if (!wifiUp) {
        drawStage(5, Tag::Wait, "NTRIP", "waiting for WiFi");
    } else if (bvNtripErr()[0]) {
        snprintf(v, sizeof(v), "%s, retrying", bvNtripErr());
        drawStage(5, Tag::Fail, "NTRIP", v, PI_T_RED);
    } else {
        snprintf(v, sizeof(v), "connecting %s:%d", NTRIP_HOST, NTRIP_PORT);
        drawStage(5, Tag::Wait, "NTRIP", v);
    }

    // 6 Satellites
    if (!g.haveData) {
        drawStage(6, Tag::Wait, "Satellites", "waiting for GNSS");
    } else if (g.fixType >= 3 && g.fixType != 5) {
        snprintf(v, sizeof(v), "%u in view, 3D fix", g.siv);
        drawStage(6, Tag::Ok, "Satellites", v);
    } else {
        snprintf(v, sizeof(v), "%u in view, %s", g.siv, g.fixType == 2 ? "2D fix" : "no fix");
        drawStage(6, Tag::Wait, "Satellites", v);
    }

    bool corrOk = g.corrAgeS < ACC_GATE_CORR_AGE_S;

    // 7 RTK float (latched: first carrier solution after boot)
    if (_floatAtMs == 0 && g.haveData && g.carrSoln >= 1) _floatAtMs = now ? now : 1;
    if (_floatAtMs) {
        snprintf(v, sizeof(v), "after %lu s", (unsigned long)(_floatAtMs / 1000));
        drawStage(7, Tag::Ok, "RTK float", v);
    } else {
        drawStage(7, Tag::Wait, "RTK float", corrOk ? "waiting" : "waiting for corrections");
    }

    // 8 RTK fixed: live accuracy, over-limit values highlighted
    char spin[2] = {SPINNER[(now / 250) % 4], 0};
    int y8 = rowY(8);
    drawTag(y8, Tag::Wait);
    termText(7, y8, "RTK fixed", PI_TERM);
    if (!g.haveData) {
        termText(VAL_COL, y8, "waiting for GNSS", PI_TERM);
    } else if (!corrOk) {
        termText(VAL_COL, y8, "no corrections, cannot fix", PI_T_YELLOW);
    } else {
        int col = VAL_COL;
        if (g.carrSoln == 1)      col = termText(col, y8, "float ", PI_T_YELLOW);
        else if (g.carrSoln == 0) col = termText(col, y8, "none ",  PI_T_YELLOW);
        char a[16];
        col = termText(col, y8, "hAcc ", PI_TERM);
        fmtAcc(a, sizeof(a), g.hAccMm);
        col = termText(col, y8, a, g.hAccMm > ACC_GATE_H_MM ? PI_T_YELLOW : PI_TERM);
        col = termText(col, y8, "  vAcc ", PI_TERM);
        fmtAcc(a, sizeof(a), g.vAccMm);
        col = termText(col, y8, a, g.vAccMm > ACC_GATE_V_MM ? PI_T_YELLOW : PI_TERM);
        termText(col + 2 <= LAST_COL ? col + 2 : col + 1, y8, spin, PI_TERM);
    }

    // 10 waiting line: the first unmet gate condition + time since boot
    switch (g.fail) {
        case GateFail::NoData:      snprintf(v, sizeof(v), "waiting for GNSS data"); break;
        case GateFail::Corrections: snprintf(v, sizeof(v), "waiting for corrections < %.0f s",
                                             ACC_GATE_CORR_AGE_S); break;
        case GateFail::NoRtk:       snprintf(v, sizeof(v), "waiting for RTK float"); break;
        case GateFail::RtkFloat:    snprintf(v, sizeof(v), "waiting for RTK fixed"); break;
        case GateFail::HAcc:        snprintf(v, sizeof(v), "waiting for hAcc <= %.1f cm",
                                             ACC_GATE_H_MM / 10.0f); break;
        case GateFail::VAcc:        snprintf(v, sizeof(v), "waiting for vAcc <= %.1f cm",
                                             ACC_GATE_V_MM / 10.0f); break;
        case GateFail::None:        snprintf(v, sizeof(v), "holding %.1f of %.1f s",
                                             g.holdMs / 1000.0f, ACC_GATE_HOLD_MS / 1000.0f); break;
    }
    termText(7, rowY(10), v, PI_TERM);
    unsigned long secs = now / 1000;
    snprintf(v, sizeof(v), "%02lu:%02lu", secs / 60, secs % 60);
    termText(42, rowY(10), v, PI_TEXT);
}

void CydDisplay::otaProgress(size_t written, size_t total) {
    if (!_spriteReady || _hudMode) return;
    uint32_t now = millis();
    // State changes (0, 0) and the final chunk always draw; the download
    // itself redraws at most every 250 ms.
    bool force = (total == 0) || (written >= total);
    if (!force && now - _lastDrawMs < 250) return;
    _lastDrawMs = now;
    renderBoot();
    frame.pushSprite(0, 0);
}

// ---- init + update ---------------------------------------------------------

void CydDisplay::init() {
    pinMode(TFT_BL, OUTPUT);
    digitalWrite(TFT_BL, HIGH);
    tft.init();
    tft.invertDisplay(true);
    tft.setRotation(1);
    // pushSprite sends 16-bit RGB565 pixels (expanded from the 4-bit sprite
    // via the palette); ILI9341 wants high-byte first.
    tft.setSwapBytes(true);
    tft.fillScreen(palette::BG);

    frame.setColorDepth(4);
    uint16_t* buf = (uint16_t*)frame.createSprite(W, H);
    Serial.printf("[CYD] sprite4=%p free=%u largest=%u\n",
                  buf, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    _spriteReady = (buf != nullptr);
    if (_spriteReady) {
        frame.createPalette(palette16);
        frame.fillSprite(PI_BG);
    } else {
        Serial.println("[CYD] 4-bit sprite alloc FAILED");
    }

    _state = {};
    _state.selected = 0;
    strncpy(_state.wifi_ssid, "--", sizeof(_state.wifi_ssid));
    _state.wifi_rssi = -100;
    strncpy(_state.time_local, "--:--:--", sizeof(_state.time_local));

    _prefs.begin(NVS_NAMESPACE, /*readOnly=*/false);
    loadPresetsFromNvs();

#ifdef CYD_FAKE_STATE
    // Seed fake state so the rotator starts in a sensible place.
    _state.lat_deg = 47.498232;
    _state.lon_deg = 19.023914;
    _state.alt_m   = 137.40f;
    _state.siv     = 24;
    _state.corr_age = 1.2f;
    _state.hdop    = 0.6f;
    _state.preset_saved[0] = true;
    _state.preset_lat[0]   = 47.498234;
    _state.preset_lon[0]   = 19.023915;
    _state.preset_alt[0]   = 137.42f;
    _state.preset_dh[0]    = 0.12f;
    _state.preset_dv[0]    = 0.01f;
    _state.preset_saved[1] = true;
    _state.preset_lat[1]   = 47.498112;
    _state.preset_lon[1]   = 19.023820;
    _state.preset_alt[1]   = 136.80f;
    _state.preset_dh[1]    = 12.40f;
    _state.preset_dv[1]    = -1.80f;
    _state.preset_saved[2] = true;
    _state.preset_lat[2]   = 47.500010;
    _state.preset_lon[2]   = 19.025000;
    _state.preset_alt[2]   = 143.20f;
    _state.preset_dh[2]    = 187.0f;
    _state.preset_dv[2]    = 6.20f;
    _state.preset_saved[3] = false;
    strncpy(_state.wifi_ssid, "ZTE_9F2A", sizeof(_state.wifi_ssid));
    _state.wifi_rssi = -58;
    _state.ntrip_ok  = true;
    strncpy(_state.time_local, "10:34:52", sizeof(_state.time_local));
#endif
}

void CydDisplay::update(const GnssData& data) {
    if (!_spriteReady) return;

    const GateStatus& g = gateGet();

#ifndef CYD_FAKE_STATE
    // ---- sample intake: every loop, one sample per NEW position ----------
    // A position counts only if it is new (iTOW changed) and meets the gate
    // conditions right now; any new position that fails them clears the
    // buffer, so averages never mix in float / inaccurate positions.
    if (data.valid && (!_haveItow || data.itow != _lastItow)) {
        _lastItow = data.itow;
        _haveItow = true;
        if (g.okNow) {
            appendPositionSample(data.lat / 1e7 + data.latHp / 1e9,
                                 data.lon / 1e7 + data.lonHp / 1e9,
                                 data.alt / 1000.0f);
        } else {
            clearPositionSamples();
        }
    }
#else
    (void)data;
#endif

    // Boot screen until the gate first passes; then the HUD for good (the
    // boot screen returns only after a reboot).
    if (!_hudMode && g.everPassed) {
        _hudMode = true;
        Serial.println("[HUD] Accuracy gate passed: main screen");
#ifndef CYD_FAKE_STATE
        // Auto-populate preset A on the first accurate position so the delta
        // band has something to show on a fresh device. Skipped when NVS
        // already holds a saved slot A.
        AvgPosition a = liveAvg();
        if (!_autoSavedA && a.valid) {
            _state.preset_saved[0] = true;
            _state.preset_lat[0]   = a.lat_deg;
            _state.preset_lon[0]   = a.lon_deg;
            _state.preset_alt[0]   = a.alt_m;
            writePresetToNvs(0);
            _autoSavedA = true;
        }
#endif
    }

    uint32_t now = millis();
    if (now - _lastDrawMs < 250) return;
    _lastDrawMs = now;

    if (!_hudMode) {
        renderBoot();
        frame.pushSprite(0, 0);
        return;
    }

    // Numbers only while the gate holds (blank at once when it is lost).
    _blanked = !g.passed;

#ifdef CYD_FAKE_STATE
    rotateFakeState();
#else
    // ---- map live GNSS + WiFi + NTRIP + time into _state ------------------
    AvgPosition live = liveAvg();
    if (!_blanked && live.valid) {
        _state.lat_deg = live.lat_deg;
        _state.lon_deg = live.lon_deg;
        _state.alt_m   = live.alt_m;
        for (int i = 0; i < 4; ++i) {
            if (_state.preset_saved[i]) {
                _state.preset_dh[i] = horizDistM(live.lat_deg, live.lon_deg,
                                                 _state.preset_lat[i], _state.preset_lon[i]);
                // dv = current - preset: positive means rover is ABOVE the
                // reference, negative means rover is BELOW it ("shrinking").
                _state.preset_dv[i] = live.alt_m - _state.preset_alt[i];
            }
        }
    } else {
        _blanked = true;   // gate says yes but no sample yet: still nothing to show
    }
    _state.siv      = data.siv;
    _state.hdop     = data.pdop / 100.0f;
    _state.corr_age = g.corrAgeS < 99.9f ? g.corrAgeS : 99.9f;

    // WiFi row: live SSID + RSSI when connected, "--" otherwise.
    // WiFi.SSID() returns a temporary String; copy directly so the temporary
    // stays alive across the strncpy. (Saving .c_str() to a local ptr first
    // would be UB -- the String dies at the semicolon.)
    if (WiFi.isConnected()) {
        strncpy(_state.wifi_ssid, WiFi.SSID().c_str(), sizeof(_state.wifi_ssid) - 1);
        _state.wifi_ssid[sizeof(_state.wifi_ssid) - 1] = '\0';
        _state.wifi_rssi = WiFi.RSSI();
    } else {
        strncpy(_state.wifi_ssid, "--", sizeof(_state.wifi_ssid));
        _state.wifi_rssi = -100;
    }

    // NTRIP dot: green means corrections are actively flowing (same rule as
    // the status LED: live correction age)
    _state.ntrip_ok = ntripIsConnected() && g.corrAgeS < 60.0f;

    // Local clock (LOCAL_TZ) from NTP-synced system time
    time_t t = time(nullptr);
    if (t > 1577836800UL) {   // > 2020-01-01 means NTP has synced
        struct tm tm_local;
        localtime_r(&t, &tm_local);
        strftime(_state.time_local, sizeof(_state.time_local), "%H:%M:%S", &tm_local);
    } else {
        strncpy(_state.time_local, "--:--:--", sizeof(_state.time_local));
    }
#endif

    frame.fillSprite(PI_BG);
    drawHeader();
    drawPresetPill();
    drawCoords();
    drawDelta();
    if (_blanked) drawNotAccurateBar();
    drawStats();
    drawButtons();

    frame.pushSprite(0, 0);
}

#endif
