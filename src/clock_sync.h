#pragma once
#include <time.h>

// True once SNTP has set the system clock (any time after 2020-01-01).
// TLS certificate checks need it (validity dates), and so do metrics:
// the exporter stores samples at the payload timestamp.
inline bool clockIsSet() {
    return time(nullptr) > 1577836800L;
}
