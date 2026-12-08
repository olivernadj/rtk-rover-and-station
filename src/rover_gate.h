#pragma once
#ifdef MODE_ROVER
#include <stdint.h>
#include <stddef.h>

// Rover accuracy gate. Positions are shown only while ALL conditions below
// have held continuously for ACC_GATE_HOLD_MS, evaluated on the LIVE solution
// (gnssGetLiveData()), never on the cached last-RTK position:
//   live NAV-PVT no older than ACC_GATE_GNSS_STALE_MS
//   correction age < ACC_GATE_CORR_AGE_S
//   RTK fixed (carr_soln == 2)
//   hAcc <= ACC_GATE_H_MM, vAcc <= ACC_GATE_V_MM
// Failing items are checked in that order; the first one is reported.

enum class GateFail : uint8_t {
    None,
    NoData,        // no (fresh) NAV-PVT from the ZED-F9P
    Corrections,   // correction age too high (or no corrections yet)
    NoRtk,         // carr_soln == 0
    RtkFloat,      // carr_soln == 1
    HAcc,
    VAcc,
};

struct GateStatus {
    bool     okNow;        // all conditions hold at this instant
    bool     passed;       // okNow continuously for ACC_GATE_HOLD_MS
    bool     everPassed;   // passed at least once since boot (main screen is up)
    GateFail fail;         // first failing condition (None when okNow)
    uint32_t holdMs;       // how long okNow has held (0 when !okNow)

    // Inputs, as evaluated (live solution; fake timeline with CYD_FAKE_STATE)
    uint32_t itow;
    uint8_t  siv;
    uint8_t  fixType;
    uint8_t  carrSoln;
    uint32_t hAccMm;
    uint32_t vAccMm;
    float    corrAgeS;
    bool     haveData;     // at least one NAV-PVT received
};

void              gateUpdate();   // every loop(), after gnssUpdate() and ntripUpdate()
const GateStatus& gateGet();

// Short text for the failing item, e.g. "RTK FLOAT", "vAcc 4.1 cm",
// "CORRECTIONS 12 s". Empty when fail == None.
void gateFailText(const GateStatus& g, char* out, size_t n);

#endif // MODE_ROVER
