#pragma once
#include <stdint.h>
#include <stddef.h>

// Forward-declare the SparkFun GNSS class to avoid pulling the full header
// into every translation unit that only needs GnssData.
class SFE_UBLOX_GNSS;

struct GnssData {
    int32_t  lat;       // degrees × 10^-7
    int8_t   latHp;     // additional degrees × 10^-9 (high-precision component)
    int32_t  lon;       // degrees × 10^-7
    int8_t   lonHp;     // additional degrees × 10^-9 (high-precision component)
    int32_t  alt;       // mm above ellipsoid
    uint16_t corr_age;  // correction age in seconds (rover: from ZED-F9P, stationary: since last RTCM push)
    uint8_t  siv;       // satellites in view
    uint8_t  fix_type;  // 0=no fix, 2=2D, 3=3D, 4=GNSS+DR, 5=time only
    uint8_t  carr_soln; // 0=none, 1=float RTK, 2=fixed RTK
    uint16_t pdop;      // position DOP × 100 (e.g. 60 = 0.6), from NAV-PVT
    uint32_t itow;      // rover: NAV-PVT iTOW (ms of GPS week); changes with every new solution
    uint32_t h_acc;     // rover: horizontal accuracy estimate, mm (NAV-PVT hAcc)
    uint32_t v_acc;     // rover: vertical accuracy estimate, mm (NAV-PVT vAcc)
    bool     valid;     // true when data has been populated at least once
};

bool              gnssInit();
void              gnssUpdate();
const GnssData&   gnssGetData();
void              gnssSetCorrAge(uint16_t seconds);
bool              gnssHasError();

// Returns the underlying driver object (used by ntrip_client / ntrip_broadcaster).
SFE_UBLOX_GNSS&   gnssGetHandle();

// Notify GNSS module that RTCM corrections were successfully pushed (rover).
#ifdef MODE_ROVER
void              gnssNotifyCorrPush();

// Live solution (rover). gnssGetData() returns the cached last RTK-corrected
// position for MQTT metrics; the accuracy gate and the HUD use these instead.
const GnssData&   gnssGetLiveData();
uint32_t          gnssLiveAgeMs();   // ms since the last new NAV-PVT (UINT32_MAX if none yet)
float             gnssCorrAgeS();    // live correction age in s: max(time since the last
                                     // RTCM push to the module, module's lastCorrectionAge);
                                     // large (>= 1e6) when no corrections were pushed yet
#endif

// Reads RTCM bytes produced by ZED-F9P in base-station mode.
// Returns number of bytes actually read (may be 0 if none available).
#ifdef MODE_STATIONARY
size_t gnssReadRtcm(uint8_t* buf, size_t maxLen);
#endif
