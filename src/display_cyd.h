#pragma once
#if defined(MODE_ROVER) && defined(BOARD_CYD)

#include "display.h"
#include "rover_state.h"

// CYD rover HUD driver. Renders the full HUD from ui/mockup.py one-for-one
// using TFT_eSPI + GFX Free Fonts + drawLine primitives for the arrow icons.
class CydDisplay : public IDisplay {
public:
    void init() override;
    void update(const GnssData& data) override;
    void selectPreset(uint8_t i) override;
    void savePreset  (uint8_t i) override;
    void otaProgress (size_t written, size_t total) override;

private:
    RoverState _state{};
    bool       _autoSavedA            = false;   // set after first RTK auto-save or an NVS load of slot 0
    bool       _hudMode               = false;   // accuracy gate passed once: HUD instead of boot screen
    bool       _blanked               = false;   // HUD: gate not holding, numbers shown as --.--
    bool       _haveItow              = false;
    uint32_t   _lastItow              = 0;       // iTOW of the last position taken into the buffer
    uint32_t   _lastDrawMs            = 0;
    // Boot screen
    uint32_t   _floatAtMs             = 0;       // first RTK float (ms since boot), 0 = not yet
    uint32_t   _mqttWaitSinceMs       = 0;
    uint32_t   _rateMs                = 0;       // NTRIP rate window start
    uint32_t   _rateBytes             = 0;
    float      _ntripKBs              = 0.0f;
    uint32_t   _pillFlashUntilMs      = 0;       // accent override on selectPreset
    uint32_t   _buttonFlashUntilMs[4] = {0, 0, 0, 0};

    void drawHeader();
    void drawPresetPill();
    void drawCoords();
    void drawDelta();
    void drawNotAccurateBar();
    void renderBoot();
    void drawStats();
    void drawButtons();

    void loadPresetsFromNvs();
    void writePresetToNvs(uint8_t i);

#ifdef CYD_FAKE_STATE
    // Bench-test helper: rotates `_state` through every visual branch
    // (selected cycling, empty vs saved, corr_age sweeping). Ignores `data`.
    void rotateFakeState();
#endif
};

#endif
