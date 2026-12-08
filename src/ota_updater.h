#pragma once
#include <stddef.h>

#ifdef OTA_ENABLED
// Progress callback (plain function pointer; nullptr on the base station).
// Called from the loop task: (0, 0) when a manifest check starts, then
// (written, total) while the new image streams to flash.
typedef void (*OtaProgressFn)(size_t written, size_t total);

void otaInit();

#ifdef MODE_STATIONARY
// Base station: polls the manifest every OTA_CHECK_INTERVAL_MS.
void otaUpdate();
#endif

#ifdef MODE_ROVER
// Rover: exactly ONE check per boot, called by main.cpp while the boot screen
// is up, once WiFi and the clock are ready. Blocks for the manifest fetch; on
// an update it also downloads, flashes and reboots (never returns). On any
// failure it restores WiFi/MQTT/NTRIP and returns; no retry until next boot.
enum class OtaBootState : unsigned char {
    Waiting,       // check not started yet (waiting for WiFi + time)
    Checking,      // manifest fetch in progress
    Current,       // manifest version == FW_VERSION
    Downloading,   // update found, streaming to flash (written == total: verifying)
    Rebooting,     // verified, about to restart
    Skipped,       // failed or not run; see text
};

struct OtaBootStatus {
    OtaBootState state;
    char         newVersion[16];   // manifest version when an update was found
    char         text[40];         // Skipped: reason
    size_t       written;
    size_t       total;
};

void                 otaBootCheck(OtaProgressFn progress);
void                 otaBootSkip(const char* reason);   // mark Skipped without a check
const OtaBootStatus& otaBootStatus();
#endif
#endif
