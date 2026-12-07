#pragma once
#ifdef GNSS_MOCK
// Bench-only stand-in for the ZED-F9P (enabled by -D GNSS_MOCK, used by
// env:stationary-bench). Never part of a production build.
#include "gnss.h"
#include <stdint.h>
#include <stddef.h>

// Fill data with a fake TIME-mode base position (near the real base, small
// jitter). Returns true once per second when data changed.
bool gnssMockUpdate(GnssData& data);

#ifdef MODE_STATIONARY
// At ~1 Hz, emit valid RTCM3 frames (CRC-24Q) through push(): 1006 (antenna
// reference point, same position) and 1029 (text, sequence number) every
// second, and a small 1230 every 5 s (~150 B/s in total).
// 1006 rather than 1005 on purpose: mock_rover.py reads bytes 2..5 of every
// 1005 as mock_base.py's burst counter, so a real 1005 would show as "gaps".
void gnssMockRtcm(void (*push)(uint8_t));
#endif

#endif // GNSS_MOCK
