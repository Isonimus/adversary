/**
 * @file ap_info_screen.cpp
 * @brief Read-only per-AP info view (slice-0275, ADR-0271 §4).
 */

#include "ap_info_screen.h"

#include "ui/theme.h"
#include "ui/components/status_bar.h"
#include "ui/components/scrollable_list.h"
#include "modules/storage/capture_registry.h"
#include "modules/storage/settings_manager.h"
#include "utils/oui_lookup.h"
#include "utils/pmf_classifier.h"
#include "utils/log.h"
#include "config/config.h"

#ifdef ESP32
#include <Arduino.h>
#endif

#include <cstdio>
#include <utility>

namespace adversary {

namespace {
NetworkInfo g_pendingNet{};

uint16_t tierColor(utils::PmfTier tier) {
    switch (tier) {
        case utils::PmfTier::HARD:    return theme::SUCCESS();
        case utils::PmfTier::TRAN:    return theme::WARNING();
        case utils::PmfTier::VULN:    return theme::ERROR();
        case utils::PmfTier::OPEN:    return theme::TEXT_SECONDARY();
        case utils::PmfTier::UNKNOWN: return theme::TEXT_SECONDARY();
    }
    return theme::TEXT_SECONDARY();
}

// One-line resistance summary per ADR-0271 §4 / issue #82's "Detail View
// Reason" column. Kept inside this TU because no other caller needs it; the
// row renderer uses the chip colour alone and does not spell out the reason.
const char* tierSummary(utils::PmfTier tier) {
    switch (tier) {
        case utils::PmfTier::HARD:
            return "PMF enforced: deauth dropped, SAE";
        case utils::PmfTier::TRAN:
            return "PMF optional: WPA2 fallback vulnerable";
        case utils::PmfTier::VULN:
            return "No PMF: deauth and handshake exposed";
        case utils::PmfTier::OPEN:
            return "No RSN / legacy: unauthenticated";
        case utils::PmfTier::UNKNOWN:
            return "RSN shape unrecognised";
    }
    return "";
}
} // namespace

void ApInfoScreen::setPendingNetwork(const NetworkInfo& net) {
    g_pendingNet = net;
}

ApInfoScreen::ApInfoScreen()
    : lines_{}, lineColors_{}, lineCount_(0),
      net_{}, scrollModel_(), footerHints_(),
      active_(false), shouldExit_(false), needsRedraw_(true) {
    scrollModel_.setScrollOnly(true);  // read-only info page: scroll, no selection
}

void ApInfoScreen::show() {
    net_ = g_pendingNet;
    // Reset the handoff slot via assignment, not memset: NetworkInfo holds a
    // std::string, and memset over its internal pointer is UB (cppcheck
    // memsetClass).
    g_pendingNet = NetworkInfo{};

    active_ = true;
    shouldExit_ = false;
    needsRedraw_ = true;
    footerHints_.setHints({{'`', "Back", true}});
    footerHints_.setFocus(false);

    buildLines();
    scrollModel_.setItemCount(0);
    scrollModel_.setItemCount(lineCount_);
}

void ApInfoScreen::hide() {
    active_ = false;
}

void ApInfoScreen::buildLines() {
    lineCount_ = 0;
    auto push = [this](uint16_t color, const char* fmt, auto&&... args) {
        if (lineCount_ >= kMaxLines) {
            // Fail-loud: silent truncation hides the day someone adds a
            // section without bumping kMaxLines. A LOG_W is cheap and gets
            // noticed on the console.
            LOG_W("APINFO", "line budget %u exhausted; truncating", (unsigned)kMaxLines);
            return;
        }
        std::snprintf(lines_[lineCount_], kLineBytes, fmt,
                      std::forward<decltype(args)>(args)...);
        lineColors_[lineCount_] = color;
        ++lineCount_;
    };

    // Identity ---------------------------------------------------------------
    if (net_.isHidden || net_.ssid.empty()) {
        push(theme::TEXT_SECONDARY(), "SSID: <Hidden>");
    } else {
        push(theme::TEXT_PRIMARY(), "SSID: %s", net_.ssid.c_str());
    }
    push(theme::TEXT_PRIMARY(), "BSSID: %02X:%02X:%02X:%02X:%02X:%02X",
         net_.bssid[0], net_.bssid[1], net_.bssid[2],
         net_.bssid[3], net_.bssid[4], net_.bssid[5]);

    char vendor[16];
    vendor[0] = '\0';
    if (lookupOui(net_.bssid, vendor, sizeof(vendor)) && vendor[0]) {
        push(theme::TEXT_PRIMARY(), "Vendor: %s", vendor);
    }
    push(theme::TEXT_PRIMARY(), "Channel: %u   RSSI: %d dBm",
         static_cast<unsigned>(net_.channel),
         static_cast<int>(net_.rssi));

    // Security ---------------------------------------------------------------
    push(theme::TEXT_SECONDARY(), "");
    push(theme::TEXT_SECONDARY(), "Security:");
    push(theme::TEXT_PRIMARY(), "  Type: %s", net_.getSecurityString());
    push(tierColor(net_.pmfTier), "  Tier: %s",
         utils::pmfTierLabel(net_.pmfTier));

    // AKM suite list ("PSK, SAE", "802.1X", or "(none)"). None is a legitimate
    // value for OPEN rows; the row renderer encodes that in the chip colour.
    char akms[32];
    size_t ao = 0;
    auto appendAkm = [&](const char* s) {
        if (ao >= sizeof(akms) - 2) return;
        if (ao > 0) {
            ao += std::snprintf(akms + ao, sizeof(akms) - ao, ", ");
            if (ao >= sizeof(akms) - 1) return;
        }
        ao += std::snprintf(akms + ao, sizeof(akms) - ao, "%s", s);
    };
    if (net_.akmMask & utils::AKM_PSK)   appendAkm("PSK");
    if (net_.akmMask & utils::AKM_SAE)   appendAkm("SAE");
    if (net_.akmMask & utils::AKM_8021X) appendAkm("802.1X");
    if (ao == 0) std::snprintf(akms, sizeof(akms), "(none)");
    push(theme::TEXT_PRIMARY(), "  AKM: %s", akms);

    push(theme::TEXT_PRIMARY(), "  PMF capable: %s",
         net_.pmfCapable ? "yes" : "no");
    push(theme::TEXT_PRIMARY(), "  PMF required: %s",
         net_.pmfRequired ? "yes" : "no");
    push(theme::TEXT_SECONDARY(), "  %s", tierSummary(net_.pmfTier));

    // Capture state ----------------------------------------------------------
    push(theme::TEXT_SECONDARY(), "");
    push(theme::TEXT_SECONDARY(), "State:");
    const auto& settings = SettingsManager::getInstance();
    const auto& registry = CaptureRegistry::getInstance();
    const bool whitelisted =
        !net_.ssid.empty() &&
        settings.isWhitelisted(net_.bssid, net_.ssid.c_str());
    const bool savedCred =
        !net_.ssid.empty() &&
        settings.hasCredentialForSSID(net_.ssid.c_str());
    const bool hasHandshake =
        !net_.ssid.empty() && registry.hasHandshake(net_.ssid.c_str());
    const bool hasCreds =
        !net_.ssid.empty() && registry.hasCredentials(net_.ssid.c_str());

    push(theme::TEXT_PRIMARY(),   "  Whitelisted:  %s", whitelisted ? "yes" : "no");
    push(whitelisted || savedCred ? theme::SUCCESS() : theme::TEXT_PRIMARY(),
         "  Saved pass:   %s", savedCred ? "yes" : "no");
    push(hasHandshake ? theme::WARNING() : theme::TEXT_PRIMARY(),
         "  Handshake:    %s", hasHandshake ? "yes" : "no");
    push(hasCreds ? theme::WARNING() : theme::TEXT_PRIMARY(),
         "  Sniffed cred: %s", hasCreds ? "yes" : "no");

    // Surveillance IE --------------------------------------------------------
    if (net_.surveillance_ie) {
        push(theme::TEXT_SECONDARY(), "");
        push(theme::ERROR(), "Flock vendor IE: seen");
    }
}

void ApInfoScreen::render(Canvas& canvas) {
    if (!active_ || !needsRedraw_) return;

    canvas.fillScreen(theme::BG_PRIMARY());
    ui::StatusBar::render(canvas, "AP INFO", nullptr);

    const int16_t listTop = config::STATUS_BAR_HEIGHT + 4;
    const int16_t availableHeight = canvas.height() - listTop - 16;
    // Dense info page: 12 px row (below theme::LIST_ITEM_HEIGHT = 20) fits the
    // ~22 lines this page produces without heavy scrolling; UI-STYLE.md allows
    // the deviation with a rationale, see RadioScreen precedent.
    const int16_t lineHeight = 12;
    const int16_t x = 6;

    canvas.setTextSize(1);
    scrollModel_.setItemCount(lineCount_);
    ScrollableList::render(canvas, scrollModel_, 0, listTop, canvas.width(),
        availableHeight, lineHeight,
        [this, x](Canvas& c, int idx, int16_t rowY, bool /*selected*/) {
            c.setTextColor(lineColors_[idx]);
            c.setCursor(x, rowY);
            c.print(lines_[idx]);
        });

    footerHints_.render(canvas);
    needsRedraw_ = false;
}

bool ApInfoScreen::handleInput(char key) {
    // House rule: back/cancel honours both the Cardputer backtick and the
    // USB-host ESC (0x1B). Normalise before dispatch.
    if (key == 0x1B) key = '`';
    char action = 0;
    if (footerHints_.handleInputWithDispatch(key, action)) {
        if (action) return handleInput(action);
        needsRedraw_ = true;
        return true;
    }
    switch (key) {
        case ';': case 'k':
            scrollModel_.moveUp();
            needsRedraw_ = true;
            return true;
        case '.': case 'j':
            scrollModel_.moveDown();
            needsRedraw_ = true;
            return true;
        case '`':
            shouldExit_ = true;
            return true;
    }
    return false;
}

// Placeholder in case a future tweak wants an inline chip in the header; kept
// here so the row renderer's chip logic has a sibling if that happens.
void ApInfoScreen::drawTierChipInline(Canvas&, int16_t, int16_t) const {}

} // namespace adversary
