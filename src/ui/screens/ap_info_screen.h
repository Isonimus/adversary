/**
 * @file ap_info_screen.h
 * @brief Read-only per-AP info view reached from the scanner's action menu
 *        (slice-0275, ADR-0271 §4).
 *
 * Sections rendered: Identity (SSID / BSSID / vendor OUI / channel / RSSI),
 * Security (security string, PMF tier chip, AKM suites, MFPC/MFPR spelled out,
 * one-line resistance summary), Capture state (W/C/H/S badges spelled out),
 * and the Flock surveillance IE flag when present. PMF is one section; the
 * screen is a general per-AP view, not a PMF-only drill-down (named `Info`
 * rather than `Details` so the action-menu hotkey `I` does not collide with
 * `D`/Deauth).
 */

#pragma once

#include "ui/screens/screen_interface.h"
#include "ui/components/footer_hints.h"
#include "ui/components/list_scroll_model.h"
#include "modules/wifi/wifi_scanner.h"

#include <cstdint>

namespace adversary {

class ApInfoScreen : public IScreen {
public:
    ApInfoScreen();
    ~ApInfoScreen() override = default;

    void show() override;
    void hide() override;
    bool isVisible() const override { return active_; }
    void update() override {}
    void render(Canvas& canvas) override;
    void requestRedraw() override { needsRedraw_ = true; }
    bool handleInput(char key) override;
    bool shouldExitToMenu() const override { return shouldExit_; }
    void resetExitFlag() override { shouldExit_ = false; }
    const char* getName() const override { return "AP Info"; }
    ScreenId getId() const override { return ScreenId::AP_INFO; }

    /// Set the network to render on the next `show()`. Mirrors
    /// LanHostDetailsScreen::setPendingHost: the scanner stashes the row
    /// snapshot here before queueing the navigation event, so the info
    /// screen never reaches back into the live scanner vector (which the
    /// next continuous scan will rebuild in place).
    static void setPendingNetwork(const NetworkInfo& net);

private:
    // One info page produces at most: 5 Identity lines + 1 blank + 7 Security
    // lines + 1 blank + 5 Capture lines + 1 blank + 2 Surveillance lines =
    // ~22 lines. 24 slots gives a small cushion for future fields without
    // another resize.
    static constexpr int kMaxLines = 24;
    static constexpr int kLineBytes = 56;

    char            lines_[kMaxLines][kLineBytes];
    uint16_t        lineColors_[kMaxLines];
    int             lineCount_;

    NetworkInfo     net_;
    ListScrollModel scrollModel_;
    ui::FooterHints footerHints_;
    bool            active_;
    bool            shouldExit_;
    bool            needsRedraw_;

    void buildLines();
    void drawTierChipInline(Canvas& canvas, int16_t x, int16_t y) const;
};

} // namespace adversary
