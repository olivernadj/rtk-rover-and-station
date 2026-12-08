#pragma once
#ifdef MODE_ROVER

#include "gnss.h"
#include <stddef.h>

// Abstract display interface.
// Concrete drivers (OLED, TFT, …) subclass IDisplay and implement init()/update().
// Add the driver's header + source file and swap the pointer in main.cpp.
class IDisplay {
public:
    virtual ~IDisplay() = default;
    virtual void init() = 0;
    virtual void update(const GnssData& data) = 0;

    // Interactive drivers (touch HUDs) implement these; default no-op so
    // passive drivers (OLED text, NullDisplay) don't have to.
    virtual void selectPreset(uint8_t /*i*/) {}
    virtual void savePreset  (uint8_t /*i*/) {}

    // Rover OTA at boot: called from the OTA code (loop task) when the check
    // starts / changes state (0, 0) and while the image downloads. Drivers
    // with a boot screen redraw it here; the loop is blocked meanwhile.
    virtual void otaProgress(size_t /*written*/, size_t /*total*/) {}
};

// Default no-op implementation used until a real driver is connected.
class NullDisplay : public IDisplay {
public:
    void init() override {}
    void update(const GnssData& /*data*/) override {}
};

#endif // MODE_ROVER
