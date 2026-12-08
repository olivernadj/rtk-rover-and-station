#include "gnss.h"
#include "config.h"
#include "logger.h"
#include <Wire.h>
#include <SparkFun_u-blox_GNSS_v3.h>
#ifdef GNSS_MOCK
#include "gnss_mock.h"
#endif

// ── RTCM ring buffer for stationary mode ────────────────────────────────────
#ifdef MODE_STATIONARY
static constexpr size_t RTCM_RING_SIZE = 2048;
static uint8_t  _rtcmRing[RTCM_RING_SIZE];
static volatile size_t _rtcmHead = 0;
static volatile size_t _rtcmTail = 0;

// Override the weak processRTCM to capture RTCM bytes into ring buffer
void DevUBLOXGNSS::processRTCM(uint8_t incoming) {
    size_t nextHead = (_rtcmHead + 1) % RTCM_RING_SIZE;
    if (nextHead != _rtcmTail) {
        _rtcmRing[_rtcmHead] = incoming;
        _rtcmHead = nextHead;
    }
}
#ifdef GNSS_MOCK
// The bench mock feeds the same ring buffer the broadcaster reads.
static void mockRtcmPush(uint8_t b) {
    size_t nextHead = (_rtcmHead + 1) % RTCM_RING_SIZE;
    if (nextHead != _rtcmTail) {
        _rtcmRing[_rtcmHead] = b;
        _rtcmHead = nextHead;
    }
}
#endif
#endif

static SFE_UBLOX_GNSS _gnss;

static GnssData _data  = {};
static bool     _error = false;

#ifdef MODE_ROVER
static GnssData  _cachedBest       = {};
static bool      _cacheValid       = false;
static uint32_t  _cacheTimestampMs = 0;
static uint32_t  _corrPushMs       = 0;         // last pushRawData timestamp
static bool      _corrPushInit     = false;     // true after first push
static uint32_t  _liveMs           = 0;         // millis() of the last new NAV-PVT
static bool      _liveInit         = false;     // true after the first NAV-PVT
static uint8_t   _corrAgeIdx       = 0;         // NAV-PVT flags3.lastCorrectionAge (0 = n/a)
#endif

bool gnssInit() {
#ifdef GNSS_MOCK
    logMsg("[GNSS] MOCK mode (bench build): no ZED-F9P, fake TIME-mode data + RTCM 1006/1029/1230");
    _error = false;
    return true;
#endif
    Wire.begin(GNSS_SDA_PIN, GNSS_SCL_PIN);
    Wire.setClock(GNSS_I2C_FREQ);

    if (!_gnss.begin()) {
        _error = true;
        return false;
    }

    // UBX+RTCM3 alone is not valid; must enable all three (per SparkFun docs)
    _gnss.setI2COutput(COM_TYPE_UBX | COM_TYPE_NMEA | COM_TYPE_RTCM3);
#ifdef MODE_ROVER
    // Rover: 4 Hz live readout. The base stays at 1 Hz (its RTCM output
    // follows the navigation rate).
    bool rateOk = _gnss.setNavigationFrequency(ROVER_NAV_RATE_HZ);
    logMsg("[GNSS] Navigation rate %u Hz: %s", (unsigned)ROVER_NAV_RATE_HZ,
           rateOk ? "OK" : "FAILED");
#else
    _gnss.setNavigationFrequency(1);        // 1 Hz matches GPS_SAMPLE_INTERVAL_MS
#endif
    _gnss.setAutoPVT(true);                 // push PVT automatically; getPVT() is non-blocking
    _gnss.setAutoHPPOSLLH(true);            // enable NAV-HPPOSLLH for high-res lat/lon

    // Disable NMEA on I2C (we only needed it enabled for the port protocol).
    // Both modes: nothing reads NMEA, and at the rover's 4 Hz it would flood
    // every I2C read in the loop.
    bool ok = _gnss.newCfgValset(VAL_LAYER_RAM);
    ok &= _gnss.addCfgValset(UBLOX_CFG_MSGOUT_NMEA_ID_GLL_I2C, 0);
    ok &= _gnss.addCfgValset(UBLOX_CFG_MSGOUT_NMEA_ID_GSA_I2C, 0);
    ok &= _gnss.addCfgValset(UBLOX_CFG_MSGOUT_NMEA_ID_GSV_I2C, 0);
    ok &= _gnss.addCfgValset(UBLOX_CFG_MSGOUT_NMEA_ID_GST_I2C, 0);
    ok &= _gnss.addCfgValset(UBLOX_CFG_MSGOUT_NMEA_ID_RMC_I2C, 0);
    ok &= _gnss.addCfgValset(UBLOX_CFG_MSGOUT_NMEA_ID_VTG_I2C, 0);
    ok &= _gnss.addCfgValset(UBLOX_CFG_MSGOUT_NMEA_ID_GGA_I2C, 0);
    ok &= _gnss.addCfgValset(UBLOX_CFG_MSGOUT_NMEA_ID_ZDA_I2C, 0);
    ok &= _gnss.sendCfgValset();
    logMsg("[GNSS] NMEA disable: %s", ok ? "OK" : "FAILED");

#ifdef MODE_STATIONARY
    // Enable RTCM messages in a single batched valset
    ok = _gnss.newCfgValset(VAL_LAYER_RAM);
    ok &= _gnss.addCfgValset(UBLOX_CFG_MSGOUT_RTCM_3X_TYPE1005_I2C, 1);
    ok &= _gnss.addCfgValset(UBLOX_CFG_MSGOUT_RTCM_3X_TYPE1074_I2C, 1);
    ok &= _gnss.addCfgValset(UBLOX_CFG_MSGOUT_RTCM_3X_TYPE1084_I2C, 1);
    ok &= _gnss.addCfgValset(UBLOX_CFG_MSGOUT_RTCM_3X_TYPE1094_I2C, 1);
    ok &= _gnss.addCfgValset(UBLOX_CFG_MSGOUT_RTCM_3X_TYPE1124_I2C, 1);
    ok &= _gnss.addCfgValset(UBLOX_CFG_MSGOUT_RTCM_3X_TYPE1230_I2C, 10);
    ok &= _gnss.sendCfgValset();
    logMsg("[GNSS] RTCM enable: %s", ok ? "OK" : "FAILED");

    // Use a known fixed position or fall back to survey-in.
    if (USE_FIXED_POSITION) {
        int32_t altCm     = FIXED_ALT_MM / 10;
        int8_t  altHpMm01 = (int8_t)(FIXED_ALT_MM % 10);
        bool posOk = _gnss.setStaticPosition(FIXED_LAT, 0, FIXED_LON, 0,
                                             altCm, altHpMm01, true);
        logMsg("[GNSS] setStaticPosition: %s", posOk ? "OK" : "FAILED");
        logMsg("[GNSS] Fixed position: lat=%ld lon=%ld alt=%ld mm",
               (long)FIXED_LAT, (long)FIXED_LON, (long)FIXED_ALT_MM);
    } else {
        _gnss.enableSurveyMode(SURVEY_IN_MIN_DURATION_S, SURVEY_IN_ACCURACY_M);
        logMsg("[GNSS] Survey-in: %u s, %.1f m accuracy",
               SURVEY_IN_MIN_DURATION_S, SURVEY_IN_ACCURACY_M);
    }
#endif

    _error = false;
    return true;
}

void gnssUpdate() {
#ifdef GNSS_MOCK
    gnssMockUpdate(_data);
    return;
#endif
    if (_error) return;

    if (_gnss.getPVT()) {
        _data.lat       = _gnss.getHighResLatitude();
        _data.latHp     = _gnss.getHighResLatitudeHp();
        _data.lon       = _gnss.getHighResLongitude();
        _data.lonHp     = _gnss.getHighResLongitudeHp();
        _data.alt       = _gnss.getAltitude();
        _data.siv       = _gnss.getSIV();
        _data.fix_type  = _gnss.getFixType();
        _data.carr_soln = _gnss.getCarrierSolutionType();
        _data.pdop      = _gnss.getPDOP();

#ifdef MODE_ROVER
        // Convert lastCorrectionAge enum (4-bit) to upper-bound seconds
        static const uint16_t ageToSec[] = {
            0, 1, 2, 5, 10, 15, 20, 30, 45, 60, 90, 120, 0xFFFF
        };
        uint8_t ageIdx = _gnss.packetUBXNAVPVT->data.flags3.bits.lastCorrectionAge;
        _data.corr_age = (ageIdx < 13) ? ageToSec[ageIdx] : 0xFFFF;
        _corrAgeIdx    = ageIdx;

        // Live-solution fields for the accuracy gate. Read straight from the
        // NAV-PVT packet that getPVT() just reported (no extra I2C traffic).
        _data.itow  = _gnss.packetUBXNAVPVT->data.iTOW;
        _data.h_acc = _gnss.packetUBXNAVPVT->data.hAcc;
        _data.v_acc = _gnss.packetUBXNAVPVT->data.vAcc;
        _liveMs     = millis();
        _liveInit   = true;

        // Cache position only when RTK-corrected AND corrections were pushed
        // recently enough (within GPS_ACCEPTABLE_CORR_AGE_MS).
        if (_data.carr_soln > 0 && _corrPushInit
            && (millis() - _corrPushMs) <= GPS_ACCEPTABLE_CORR_AGE_MS) {
            _cachedBest       = _data;
            _cacheValid       = true;
            _cacheTimestampMs = millis();
        }
#endif

        _data.valid     = true;
    }
}

const GnssData& gnssGetData() {
#ifdef MODE_ROVER
    if (_cacheValid) {
        uint32_t elapsed = (millis() - _cacheTimestampMs) / 1000;
        _cachedBest.corr_age = (elapsed < 0xFFFF) ? (uint16_t)elapsed : 0xFFFE;
        return _cachedBest;
    }
#endif
    return _data;
}
#ifdef MODE_ROVER
void gnssNotifyCorrPush() {
    _corrPushMs = millis();
    _corrPushInit  = true;
}

const GnssData& gnssGetLiveData() { return _data; }

uint32_t gnssLiveAgeMs() {
    return _liveInit ? (millis() - _liveMs) : UINT32_MAX;
}

float gnssCorrAgeS() {
    if (!_corrPushInit) return 1e6f;
    float age = (millis() - _corrPushMs) / 1000.0f;
    // The module's own age of the corrections it used, as the LOWER bound of
    // its range (index 1 = 0-1 s, 2 = 1-2 s, 3 = 2-5 s, 4 = 5-10 s ...);
    // index 0 means "not available" and is ignored (older firmware).
    static const float idxToMinSec[] = {
        0, 0, 1, 2, 5, 10, 15, 20, 30, 45, 60, 90, 120
    };
    uint8_t idx = _corrAgeIdx;
    if (idx >= 13) return 1e6f;
    if (idx > 0 && idxToMinSec[idx] > age) age = idxToMinSec[idx];
    return age;
}
#endif
void            gnssSetCorrAge(uint16_t seconds) { _data.corr_age = seconds; }
bool            gnssHasError()    { return _error; }
SFE_UBLOX_GNSS& gnssGetHandle() { return _gnss; }

#ifdef MODE_STATIONARY
size_t gnssReadRtcm(uint8_t* buf, size_t maxLen) {
    if (_error || maxLen == 0) return 0;
#ifdef GNSS_MOCK
    gnssMockRtcm(mockRtcmPush);
#else
    _gnss.checkUblox(); // Pull data from I2C; triggers processRTCM callback
#endif
    size_t count = 0;
    while (count < maxLen && _rtcmTail != _rtcmHead) {
        buf[count++] = _rtcmRing[_rtcmTail];
        _rtcmTail = (_rtcmTail + 1) % RTCM_RING_SIZE;
    }
    return count;
}
#endif
