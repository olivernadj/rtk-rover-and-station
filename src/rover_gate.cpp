#ifdef MODE_ROVER

#include "rover_gate.h"
#include "config.h"
#include "gnss.h"
#include "logger.h"
#include <Arduino.h>
#include <stdio.h>
#include <math.h>

static GateStatus _g = {};
static uint32_t   _okSinceMs = 0;
static bool       _loggedPassed = false;
static bool       _loggedLost   = false;   // one log line per loss of the gate

#ifdef CYD_FAKE_STATE
// Bench timeline without a ZED-F9P: no fix -> 3D -> float -> fixed with
// shrinking accuracy -> gate passes at ~19 s. After that, a simulated vAcc
// excursion for 5 s every 45 s shows the red "NOT ACCURATE" bar.
static void fakeInputs(GateStatus& g, uint32_t& liveAgeMs) {
    float t = millis() / 1000.0f;
    liveAgeMs  = 250;
    g.haveData = t > 1.0f;
    g.itow     = millis() / 250 * 250;
    g.siv      = t < 7.0f ? (uint8_t)(t * 3) : 26;
    g.fixType  = t < 7.0f ? 0 : 3;
    g.corrAgeS = t < 6.0f ? 1e6f : 1.0f;
    if (t < 10.0f)      { g.carrSoln = 0; g.hAccMm = 900; g.vAccMm = 1500; }
    else if (t < 13.0f) { g.carrSoln = 1; g.hAccMm = 150; g.vAccMm = 300;  }
    else {
        float s  = t - 13.0f;
        g.carrSoln = 2;
        g.hAccMm = (uint32_t)fmaxf(12.0f, 40.0f - s * 8.0f);
        g.vAccMm = (uint32_t)fmaxf(22.0f, 70.0f - s * 10.0f);
    }
    if (t > 30.0f && fmodf(t - 30.0f, 45.0f) < 5.0f) g.vAccMm = 41;
}
#endif

void gateUpdate() {
    uint32_t now = millis();
    uint32_t liveAgeMs;
#ifdef CYD_FAKE_STATE
    fakeInputs(_g, liveAgeMs);
#else
    const GnssData& d = gnssGetLiveData();
    liveAgeMs   = gnssLiveAgeMs();
    _g.haveData = d.valid;
    _g.itow     = d.itow;
    _g.siv      = d.siv;
    _g.fixType  = d.fix_type;
    _g.carrSoln = d.carr_soln;
    _g.hAccMm   = d.h_acc;
    _g.vAccMm   = d.v_acc;
    _g.corrAgeS = gnssCorrAgeS();
#endif

    GateFail f = GateFail::None;
    if (!_g.haveData || liveAgeMs > ACC_GATE_GNSS_STALE_MS) f = GateFail::NoData;
    else if (!(_g.corrAgeS < ACC_GATE_CORR_AGE_S))          f = GateFail::Corrections;
    else if (_g.carrSoln == 0)                              f = GateFail::NoRtk;
    else if (_g.carrSoln == 1)                              f = GateFail::RtkFloat;
    else if (_g.hAccMm > ACC_GATE_H_MM)                     f = GateFail::HAcc;
    else if (_g.vAccMm > ACC_GATE_V_MM)                     f = GateFail::VAcc;

    _g.fail = f;
    bool ok = (f == GateFail::None);
    if (ok && !_g.okNow) _okSinceMs = now;
    _g.okNow  = ok;
    _g.holdMs = ok ? (now - _okSinceMs) : 0;
    _g.passed = ok && _g.holdMs >= ACC_GATE_HOLD_MS;
    if (_g.passed) _g.everPassed = true;

    // Log transitions of the gate itself, not every flicker of the reason.
    if (_g.passed && !_loggedPassed) {
        logMsg("[GATE] Passed: hAcc %lu mm, vAcc %lu mm, corrections %.1f s",
               (unsigned long)_g.hAccMm, (unsigned long)_g.vAccMm, _g.corrAgeS);
        _loggedLost = false;
    }
    _loggedPassed = _g.passed;
    if (_g.everPassed && !ok && !_loggedLost) {
        _loggedLost = true;
        char why[32];
        gateFailText(_g, why, sizeof(why));
        logMsg("[GATE] Not accurate: %s", why);
    }
}

const GateStatus& gateGet() { return _g; }

void gateFailText(const GateStatus& g, char* out, size_t n) {
    switch (g.fail) {
        case GateFail::None:     snprintf(out, n, "%s", ""); break;
        case GateFail::NoData:   snprintf(out, n, "NO GNSS DATA"); break;
        case GateFail::NoRtk:    snprintf(out, n, "NO RTK"); break;
        case GateFail::RtkFloat: snprintf(out, n, "RTK FLOAT"); break;
        case GateFail::HAcc:     snprintf(out, n, "hAcc %.1f cm", g.hAccMm / 10.0f); break;
        case GateFail::VAcc:     snprintf(out, n, "vAcc %.1f cm", g.vAccMm / 10.0f); break;
        case GateFail::Corrections:
            if (g.corrAgeS >= 999.0f) snprintf(out, n, "NO CORRECTIONS");
            else                      snprintf(out, n, "CORRECTIONS %.0f s", g.corrAgeS);
            break;
    }
}

#endif // MODE_ROVER
