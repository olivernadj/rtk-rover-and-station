#pragma once
#ifdef MODE_ROVER
#include <stdint.h>

void     ntripInit();
void     ntripUpdate();
bool     ntripIsConnected();
void     ntripOnWifiDisconnect();
uint32_t ntripGetCorrCount();
uint32_t ntripBytesReceived();   // total RTCM bytes pushed to the ZED-F9P (boot screen rate)
// Short reason for the last failure ("" while streaming or before the first
// attempt), e.g. "ERROR - Bad Password". Loop task only.
const char* ntripLastError();

#endif // MODE_ROVER
