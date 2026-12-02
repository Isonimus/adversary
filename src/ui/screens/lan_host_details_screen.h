/**
 * @file lan_host_details_screen.h
 * @brief Full-view details for one LAN host (slice-0178).
 *
 * Reached from the LAN recon screen's action menu "Inspect details". Static info page:
 * IP, MAC, open-ports breakdown, banner (wrapped), and flags. No action menu here —
 * ESC returns to the LAN recon list.
 */

#pragma once

#include "ui/screens/screen_interface.h"
#include "ui/components/footer_hints.h"
#include "ui/components/list_scroll_model.h"
#include "modules/network/lan_recon/lan_host.h"

#include <cstdint>

namespace adversary {

class LanHostDetailsScreen : public IScreen {
public:
    LanHostDetailsScreen();
    ~LanHostDetailsScreen() override = default;

    void show() override;
    void hide() override;
    bool isVisible() const override { return active_; }
    void update() override {}
    void render(Canvas& canvas) override;
    void requestRedraw() override { needsRedraw_ = true; }
    bool handleInput(char key) override;
    bool shouldExitToMenu() const override { return shouldExit_; }
    void resetExitFlag() override { shouldExit_ = false; }
    const char* getName() const override { return "LAN Host Details"; }
    ScreenId getId() const override { return ScreenId::LAN_HOST_DETAILS; }

    /// Set the host to render on the next show(). Mirrors LanReconScreen::setPendingTarget.
    static void setPendingHost(const LanHost& host, bool whitelisted);

private:
    // The details page can produce more lines than fit on screen once a host has several
    // open ports (IP + MAC + vendor + flags + "Open ports:" + N ports + Banner-heading +
    // banner). Build the content as an array of coloured lines at show() time and render
    // through the same scroll-only ListScrollModel the About / What's New screens use.
    static constexpr int kMaxLines = 20;
    static constexpr int kLineBytes = 56;

    char            lines_[kMaxLines][kLineBytes];
    uint16_t        lineColors_[kMaxLines];
    int             lineCount_;

    LanHost         host_;
    bool            whitelisted_;
    ListScrollModel scrollModel_;
    ui::FooterHints footerHints_;
    uint32_t        updatedSub_;      // slice-0182: LAN_HOST_UPDATED subscription id
    bool            active_;
    bool            shouldExit_;
    bool            needsRedraw_;

    void buildLines();
};

} // namespace adversary
