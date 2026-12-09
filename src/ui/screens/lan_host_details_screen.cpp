/**
 * @file lan_host_details_screen.cpp
 * @brief Full-view details for one LAN host (slice-0178).
 */

#include "lan_host_details_screen.h"

#include "ui/theme.h"
#include "ui/components/status_bar.h"
#include "ui/components/scrollable_list.h"
#include "ui/components/toast_manager.h"
#include "ui/screens/lan_recon_screen.h"
#include "core/event_bus.h"
#include "core/event_types.h"
#include "core/event_data.h"
#include "config/config.h"

#ifdef ESP32
#include <Arduino.h>
#endif

#include <cstdio>
#include <cstring>
#include <utility>

namespace adversary {

namespace {
LanHost g_pendingHost{};
bool    g_pendingWhitelisted = false;

struct PortLabel { LanProbedPort tag; uint16_t port; const char* name; };
constexpr PortLabel kPortLabels[] = {
    {LAN_PORT_SSH,          22,    "SSH"},
    {LAN_PORT_TELNET,       23,    "Telnet"},
    {LAN_PORT_HTTP,         80,    "HTTP"},
    {LAN_PORT_HTTPS,        443,   "HTTPS"},
    {LAN_PORT_SMB,          445,   "SMB"},
    {LAN_PORT_RDP,          3389,  "RDP"},
    {LAN_PORT_HTTP_ALT,     8080,  "HTTP-alt"},
    {LAN_PORT_LOCKDOWN,     62078, "iOS lockdownd"},
    {LAN_PORT_PRINTER_RAW,  9100,  "Printer raw"},
    {LAN_PORT_RTSP,         554,   "RTSP"},
    {LAN_PORT_VNC,          5900,  "VNC"},
    {LAN_PORT_MDNS,         5353,  "mDNS"},
    {LAN_PORT_SSDP,         1900,  "SSDP"},
};
} // namespace

void LanHostDetailsScreen::setPendingHost(const LanHost& host, bool whitelisted) {
    g_pendingHost = host;
    g_pendingWhitelisted = whitelisted;
}

LanHostDetailsScreen::LanHostDetailsScreen()
    : lines_{}, lineColors_{}, lineCount_(0),
      host_{}, whitelisted_(false),
      scrollModel_(), footerHints_(), updatedSub_(0),
      active_(false), shouldExit_(false), needsRedraw_(true) {
    scrollModel_.setScrollOnly(true);  // read-only info page: scroll, no selection
}

void LanHostDetailsScreen::show() {
    host_        = g_pendingHost;
    whitelisted_ = g_pendingWhitelisted;
    memset(&g_pendingHost, 0, sizeof(g_pendingHost));
    g_pendingWhitelisted = false;

    active_ = true;
    shouldExit_ = false;
    needsRedraw_ = true;
    footerHints_.setHints({
        {'t', "Scan TCP", true},
        {'u', "Scan UDP", true},
        {'`', "Back",     true},
    });
    footerHints_.setFocus(false);

    buildLines();
    scrollModel_.setItemCount(0);
    scrollModel_.setItemCount(lineCount_);

    // slice-0182 live details: when the engine completes a probe on the host
    // we are currently showing, re-read its record from the engine and rebuild
    // the lines in place. The snapshot pattern survives engine-gone cases;
    // this subscription just refreshes it when the engine says so.
    updatedSub_ = EventBus::getInstance().subscribe(
        EventType::LAN_HOST_UPDATED,
        [this](const EventData& evt) {
            // slice-0234 amendment (adversarial-pass finding #2): if our snapshot's
            // MAC is zero (IP-seeded row from bridged passive traffic), the mac
            // comparison would match every other zero-MAC row and never match the
            // row after ARP backfills the real MAC on the engine side. Key by IP
            // in that case, and refresh the snapshot through readHostByIp so our
            // host_.mac picks up the backfilled value on the next update.
            bool my_mac_zero = (host_.mac[0] | host_.mac[1] | host_.mac[2]
                              | host_.mac[3] | host_.mac[4] | host_.mac[5]) == 0;
            if (my_mac_zero) {
                if (evt.payload.lanHost.ip != host_.ip) return;
                LanReconScreen::readHostByIp(host_.ip, host_);
            } else {
                if (memcmp(evt.payload.lanHost.mac, host_.mac, 6) != 0) return;
                LanReconScreen::readHostByMac(host_.mac, host_);
            }
            buildLines();
            scrollModel_.setItemCount(lineCount_);
            needsRedraw_ = true;
        });
}

void LanHostDetailsScreen::update() {
#ifdef ESP32
    // slice-0210 / final-pass: keep the slice-0206 link-health poll running
    // while the operator is on this screen, so a mid-drill-down AP reboot
    // still stops the engine. Without this, `t` / `u` fire against a dead
    // session and the probe silently reports "(no open ports)".
    LanReconScreen::pollLinkHealth(millis());
#endif
}

void LanHostDetailsScreen::hide() {
    active_ = false;
    if (updatedSub_) {
        EventBus::getInstance().unsubscribe(updatedSub_);
        updatedSub_ = 0;
    }
}

void LanHostDetailsScreen::buildLines() {
    lineCount_ = 0;
    auto push = [this](uint16_t color, const char* fmt, auto&&... args) {
        if (lineCount_ >= kMaxLines) return;
        snprintf(lines_[lineCount_], kLineBytes, fmt,
                 std::forward<decltype(args)>(args)...);
        lineColors_[lineCount_] = color;
        ++lineCount_;
    };

    uint8_t* ip = reinterpret_cast<uint8_t*>(&host_.ip);
    push(theme::TEXT_PRIMARY(), "IP:  %u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    push(theme::TEXT_PRIMARY(), "MAC: %02X:%02X:%02X:%02X:%02X:%02X",
         host_.mac[0], host_.mac[1], host_.mac[2],
         host_.mac[3], host_.mac[4], host_.mac[5]);

    if (host_.name[0]) {
        push(theme::TEXT_PRIMARY(), "Name: %s", host_.name);
    }
    if (host_.vendor_tag[0]) {
        push(theme::TEXT_PRIMARY(), "Vendor: %s", host_.vendor_tag);
    }

    if ((host_.flags & LAN_HOST_FLAG_GATEWAY) || whitelisted_) {
        char flags[48]; flags[0] = '\0';
        size_t fl = 0;
        if (host_.flags & LAN_HOST_FLAG_GATEWAY) {
            fl += snprintf(flags + fl, sizeof(flags) - fl, "%sGATEWAY", fl ? "  " : "");
        }
        if (whitelisted_) {
            fl += snprintf(flags + fl, sizeof(flags) - fl, "%sWHITELISTED", fl ? "  " : "");
        }
        push(theme::ACCENT(), "%s", flags);
    }

    // Open ports section header reflects probe state (slice-0179).
    if (host_.probing) {
        push(theme::TEXT_SECONDARY(), "Open ports (probing...):");
    } else if (host_.last_probed_ms == 0) {
        push(theme::TEXT_SECONDARY(), "Open ports (not probed):");
    } else {
#ifdef ESP32
        uint32_t age_s = (millis() - host_.last_probed_ms) / 1000u;
#else
        uint32_t age_s = 0;
#endif
        push(theme::TEXT_SECONDARY(), "Open ports (scanned %us ago):",
             static_cast<unsigned>(age_s));
    }

    bool any = false;
    for (const auto& pl : kPortLabels) {
        if (host_.ports_mask & (1u << pl.tag)) {
            push(theme::TEXT_PRIMARY(), "  %u  %s", pl.port, pl.name);
            any = true;
        }
    }
    if (!any) {
        const char* empty = host_.probing             ? "  probing..."
                          : host_.last_probed_ms == 0 ? "  (not probed)"
                                                      : "  (no open ports)";
        push(theme::TEXT_SECONDARY(), "%s", empty);
    }

    if (host_.banner[0]) {
        push(theme::TEXT_SECONDARY(), "");          // blank spacer
        push(theme::TEXT_SECONDARY(), "Banner:");
        push(theme::TEXT_PRIMARY(), "%s", host_.banner);
    }
}

void LanHostDetailsScreen::render(Canvas& canvas) {
    if (!active_ || !needsRedraw_) return;

    canvas.fillScreen(theme::BG_PRIMARY());
    ui::StatusBar::render(canvas, "HOST DETAILS", nullptr);

    const int16_t listTop = config::STATUS_BAR_HEIGHT + 4;
    const int16_t availableHeight = canvas.height() - listTop - 16;  // footer band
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

bool LanHostDetailsScreen::handleInput(char key) {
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
        case 't': case 'T': {
            // slice-0207 / C4: toast the real outcome. Previously this unconditionally
            // showed "scanning TCP..." even when the engine was gone, the MAC had fallen
            // off the host table, or the single-slot already held a pending probe.
            const auto r = LanReconScreen::requestTcpProbeByMac(host_.mac);
            const char* msg = nullptr;
            switch (r) {
                case LanReconScreen::ProbeRequestResult::Started:      msg = "scanning TCP..."; break;
                case LanReconScreen::ProbeRequestResult::Busy:         msg = "probe busy";      break;
                case LanReconScreen::ProbeRequestResult::SessionEnded: msg = "session ended";   break;
                case LanReconScreen::ProbeRequestResult::HostGone:     msg = "host gone";       break;
            }
            ToastManager::getInstance().show(msg);
            return true;
        }
        case 'u': case 'U': {
            const auto r = LanReconScreen::requestUdpProbeByMac(host_.mac);
            const char* msg = nullptr;
            switch (r) {
                case LanReconScreen::ProbeRequestResult::Started:      msg = "scanning UDP..."; break;
                case LanReconScreen::ProbeRequestResult::Busy:         msg = "probe busy";      break;
                case LanReconScreen::ProbeRequestResult::SessionEnded: msg = "session ended";   break;
                case LanReconScreen::ProbeRequestResult::HostGone:     msg = "host gone";       break;
            }
            ToastManager::getInstance().show(msg);
            return true;
        }
        case '`':
            shouldExit_ = true;
            return true;
    }
    return false;
}

} // namespace adversary
