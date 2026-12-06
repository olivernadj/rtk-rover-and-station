#pragma once
#ifdef MODE_STATIONARY
#include <stdint.h>

void     ntripBroadcasterInit();
void     ntripBroadcasterUpdate();
bool     ntripBroadcasterAnyConnected();
uint16_t ntripBroadcasterCorrAgeSec();
uint32_t ntripGetCorrCount();

// Close every caster connection (before OTA / planned reboot) so the casters
// free the mountpoints at once instead of after their ~30 s silence timeout.
// ntripBroadcasterUpdate() reconnects afterwards if the loop keeps running.
void     ntripBroadcasterStop();

#endif // MODE_STATIONARY
