/**
 * @file lan_recon_screen.cpp
 * @brief LanReconScreen implementation (slice-0178).
 */

#include "lan_recon_screen.h"

#include "ui/theme.h"
#include "ui/components/status_bar.h"
#include "ui/components/toast_manager.h"
#include "ui/screen_manager.h"
#include "ui/screens/lan_host_details_screen.h"
#include "core/event_bus.h"
#include "core/event_types.h"
#include "core/event_data.h"
#include "modules/network/lan_recon/lan_whitelist_sd.h"
#include "modules/wifi/wifi_connection.h"
#include "utils/log.h"

#ifdef ESP32
#include <Arduino.h>
#include <WiFi.h>
#include <lwip/ip_addr.h>
#endif

#include <cstring>

namespace adversary {

namespace {
LanReconTarget g_pending{"", "", 0, 0, 0, 0, false};

// Engine, target, and sweep-flight flags are file-scope because a factory-rebuild
// of LanReconScreen across drill-down navigation must land on the same running
// sweep (slice-0177). Everything here is reset when the screen leaves via ESC
// (hide() with shouldExit_) or when a new target comes in from the WiFi scanner.
//
// The whitelist cache and the visible-row index used to live in this block too;
// slice-0181 moved them to instance members of LanReconScreen so their ~2.4 KB of
// BSS is paid only while the screen is on screen. Whitelist is reloaded from SD in
// show() on every entry so a drill-down round-trip still comes back marked up.
std::unique_ptr<LanReconEngine> g_engine;
LanReconTarget                  g_sessionTarget{"", "", 0, 0, 0, 0, false};
bool                            g_engineStarted = false;
bool                            g_connectKicked = false;
bool                            g_assocFailed   = false;
bool                            g_linkLost      = false;    // slice-0206 / C3
uint32_t                        g_linkLostSince = 0;        // slice-0206 / C3, 0 = link ok
int                             g_selectedIndex = 0;
uint32_t                        g_showStartMs   = 0;

void clearSession() {
    if (g_engine && g_engineStarted) g_engine->stop();
    // slice-0209 / final-pass: stop() may time out with the worker still
    // running on a stuck socket; its `this` still points into our storage.
    // Deleting now frees memory the worker's next access would touch (UAF).
    // Leak the engine object instead; the task unwinds via vTaskDelete in
    // taskTrampoline. slice-0201's ~100 B semaphore leak grows to a KB-scale
    // engine leak, bounded by operator action per session.
    if (g_engine && g_engine->leaked()) {
        LOG_E("LANRECON", "clearSession: engine leaked (task alive); "
                          "releasing without delete");
        (void)g_engine.release();
    } else {
        g_engine.reset();
    }
    g_sessionTarget.valid = false;
    g_engineStarted = false;
    g_connectKicked = false;
    g_assocFailed   = false;
    g_linkLost      = false;
    g_linkLostSince = 0;
    g_selectedIndex = 0;
}

constexpr uint32_t REDRAW_INTERVAL_MS = 500;
constexpr uint32_t PROBING_REDRAW_INTERVAL_MS = 150;  // tighter tick so "probing..." feels live
constexpr uint32_t ASSOC_TIMEOUT_MS   = 12000;
// slice-0206 / C3: WiFi.status() reports non-connected briefly during channel
// events; debounce so a one-tick blip does not kill the sweep. 1.5 s is an
// order of magnitude under ASSOC_TIMEOUT_MS and well over observed blip width.
constexpr uint32_t LINK_LOST_DEBOUNCE_MS = 1500;

} // namespace

void LanReconScreen::setPendingTarget(const LanReconTarget& t) { g_pending = t; }

// slice-0207 / C4: the details screen can outlive the engine session and can hold a
// MAC that has since fallen off the host table. Return the specific rejection so the
// caller can toast "session ended" / "host gone" / "probe busy" instead of lying with
// "scanning X..." when nothing is scanning.
LanReconScreen::ProbeRequestResult LanReconScreen::requestTcpProbeByMac(const uint8_t mac[6]) {
    if (!g_engine) return ProbeRequestResult::SessionEnded;
    // slice-0211: engine's requestTcpProbe returns false both for !running_
    // (session is over) and for a busy slot. Without the running() pre-check
    // the operator sees "probe busy" after a link-loss stop, which is a lie.
    if (!g_engine->running()) return ProbeRequestResult::SessionEnded;
    int idx;
    {
        LanReconEngine::HostsLock lock(g_engine.get());
        idx = g_engine->hosts().findByMac(mac);
    }
    if (idx < 0) return ProbeRequestResult::HostGone;
    return g_engine->requestTcpProbe(idx) ? ProbeRequestResult::Started
                                          : ProbeRequestResult::Busy;
}

LanReconScreen::ProbeRequestResult LanReconScreen::requestUdpProbeByMac(const uint8_t mac[6]) {
    if (!g_engine) return ProbeRequestResult::SessionEnded;
    if (!g_engine->running()) return ProbeRequestResult::SessionEnded;
    int idx;
    {
        LanReconEngine::HostsLock lock(g_engine.get());
        idx = g_engine->hosts().findByMac(mac);
    }
    if (idx < 0) return ProbeRequestResult::HostGone;
    return g_engine->requestUdpProbe(idx) ? ProbeRequestResult::Started
                                          : ProbeRequestResult::Busy;
}

void LanReconScreen::pollLinkHealth(uint32_t now_ms) {
#ifdef ESP32
    // slice-0210: the slice-0206 body lifted intact. Both the list screen and
    // the details screen call this so a mid-drill-down link loss still stops
    // the engine and flips g_linkLost. Callers handle their own redraw policy
    // (list redraws; details lets the next action toast surface it).
    if (!g_engineStarted || g_linkLost) return;
    bool connected = (WiFi.status() == WL_CONNECTED &&
                      WiFi.localIP() != IPAddress(0, 0, 0, 0));
    if (connected) {
        g_linkLostSince = 0;
        return;
    }
    if (g_linkLostSince == 0) g_linkLostSince = now_ms;
    if (now_ms - g_linkLostSince > LINK_LOST_DEBOUNCE_MS) {
        if (g_engine) g_engine->stop();
        g_linkLost = true;
    }
#else
    (void)now_ms;
#endif
}

bool LanReconScreen::readHostByMac(const uint8_t mac[6], LanHost& out) {
    if (!g_engine) return false;
    LanReconEngine::HostsLock lock(g_engine.get());
    int idx = g_engine->hosts().findByMac(mac);
    if (idx < 0) return false;
    out = g_engine->hosts().at(static_cast<size_t>(idx));
    return true;
}

bool LanReconScreen::readHostByIp(uint32_t ip_be, LanHost& out) {
    if (!g_engine) return false;
    LanReconEngine::HostsLock lock(g_engine.get());
    int idx = g_engine->hosts().findByIp(ip_be);
    if (idx < 0) return false;
    out = g_engine->hosts().at(static_cast<size_t>(idx));
    return true;
}

LanReconScreen::LanReconScreen()
    : footerHints_(),
      actionMenu_(),
      list_(),
      contextHost_{},
      whitelist_{},
      visibleIndex_{},
      visibleCount_(0),
      discoveredSub_(0),
      updatedSub_(0),
      lastRedraw_(0),
      active_(false),
      shouldExit_(false),
      needsRedraw_(true),
      whitelist_corrupt_(false) {}

void LanReconScreen::rebuildVisible() {
    visibleCount_ = 0;
    if (!g_engine) return;
    const auto& hosts = g_engine->hosts();
    for (size_t i = 0; i < hosts.size(); ++i) {
        if (hosts.hasFlag(static_cast<int>(i), LAN_HOST_FLAG_HIDDEN)) continue;
        // slice-0237: tombstoned rows (collapsed into another slot by `mergeRow`)
        // keep their index for in-flight probes but drop out of the visible list.
        if (hosts.hasFlag(static_cast<int>(i), LAN_HOST_FLAG_DELETED)) continue;
        visibleIndex_[visibleCount_++] = static_cast<int>(i);
    }
    // slice-0238: present the list ascending by IP. In-place, no allocation,
    // near-O(n) on the near-sorted input shape (one new host at a time).
    // Selection stability is handled upstream (slice-0217 tracks by MAC).
    sortVisibleByIp(visibleIndex_, visibleCount_, hosts);
}

int LanReconScreen::selectedHostIndex(int displayRow) {
    rebuildVisible();
    if (displayRow < 0 || displayRow >= visibleCount_) return -1;
    return visibleIndex_[displayRow];
}

LanReconScreen::~LanReconScreen() {
    // Engine lives in the session statics (g_engine); it survives screen recreation and
    // only stops when hide() runs with shouldExit_ set, so a factory-rebuild during
    // drill-down is safe to destruct.
    if (discoveredSub_) EventBus::getInstance().unsubscribe(discoveredSub_);
    if (updatedSub_)    EventBus::getInstance().unsubscribe(updatedSub_);
}

void LanReconScreen::show() {
    active_ = true;
    shouldExit_ = false;
    needsRedraw_ = true;

    footerHints_.setHints({
        {'\n', "Actions", true},
        {'`',  "Back",    true},
    });
    footerHints_.setFocus(false);

    // A fresh target from the WiFi scanner starts a new session (stops any old engine).
    // No pending target means we're returning from a child view (details screen); the
    // engine session keeps its state and the only screen-local state we rebuild is the
    // whitelist cache (instance member since slice-0181, dies with the screen factory).
    if (g_pending.valid) {
        clearSession();
        g_sessionTarget = g_pending;
        memset(&g_pending, 0, sizeof(g_pending));

#ifdef ESP32
        // Build the engine after the previous screen's teardown has settled.
        g_engine.reset(new LanReconEngine());
        g_showStartMs = millis();
#endif
    }

    // Hydrate whitelist for this SSID from SD on every show(), since whitelist_ now
    // lives in the screen instance and dies with a factory-rebuild on drill-down.
    // SD read is small (~2 KB) and happens at most once per screen entry.
    memset(&whitelist_, 0, sizeof(whitelist_));
    whitelist_corrupt_ = false;
    if (g_sessionTarget.valid) {
        // slice-0208 / C5: distinguish "no whitelist yet" (safe to start fresh)
        // from "file exists but could not be read or parsed" (refuse to touch).
        // Collapsing both to false destroyed recoverable whitelists on the next
        // toggle.
        const auto r = loadWhitelistForSsid(g_sessionTarget.ssid, whitelist_);
        if (r == LoadWhitelistResult::Absent) {
            strncpy(whitelist_.ssid, g_sessionTarget.ssid,
                    sizeof(whitelist_.ssid) - 1);
        } else if (r != LoadWhitelistResult::Loaded) {
            whitelist_corrupt_ = true;
        }
    }

    // Restore selection so returning from details lands on the same row. g_selectedIndex
    // was stored as a display-row index in hide(), which already accounts for hidden
    // rows; rebuildVisible gives us the current visible count to clamp against.
    list_.setItemCount(0);
    if (g_engine) {
        LanReconEngine::HostsLock lock(g_engine.get());
        rebuildVisible();
        list_.setItemCount(visibleCount_);
        for (int i = 0; i < g_selectedIndex && i < visibleCount_; ++i) {
            list_.moveDown();
        }
    }

    // Subscribe once per show; unsubscribe on hide so navigating away stops redraws.
    auto& bus = EventBus::getInstance();
    discoveredSub_ = bus.subscribe(EventType::LAN_HOST_DISCOVERED,
        [this](const EventData&) { needsRedraw_ = true; });
    updatedSub_ = bus.subscribe(EventType::LAN_HOST_UPDATED,
        [this](const EventData&) { needsRedraw_ = true; });
}

void LanReconScreen::hide() {
    active_ = false;
    // Preserve the engine across drill-down navigations. Only tear it down when the user
    // explicitly left via ESC (shouldExit_ set in handleInput); otherwise the session
    // keeps running and the next show() reuses it.
    g_selectedIndex = list_.selectedIndex();
    if (shouldExit_) {
        // Fast-cancel any in-flight per-host probe BEFORE clearSession() destroys the
        // engine. This bounds stop()'s wait to one port iteration (<= 900 ms, static-
        // asserted against kStopBudgetMs) so the subsequent g_engine.reset() cannot race
        // a still-running worker and free its backing memory. Adversarial pass A#1 + A#2.
        if (g_engine) g_engine->cancelProbe();
        clearSession();
#ifdef ESP32
        // Release the STA association when the operator leaves the screen (ADR-0176
        // caveat 3 / slice-0177 DoD). Do NOT disconnect on a drill-down into the host
        // details screen: hide() fires there too but shouldExit_ is false, so the
        // association is preserved across intra-recon navigation.
        WiFiConnection::getInstance().disconnect();
#endif
    }

    auto& bus = EventBus::getInstance();
    if (discoveredSub_) { bus.unsubscribe(discoveredSub_); discoveredSub_ = 0; }
    if (updatedSub_)    { bus.unsubscribe(updatedSub_);    updatedSub_    = 0; }
}

void LanReconScreen::update() {
    if (!active_) return;
#ifdef ESP32
    uint32_t now = millis();

    // Kick the STA join a few ticks after show() so the scanner's deinit (scanDelete +
    // FreeRTOS cleanup) has fully settled. Calling connect inline in show() still races
    // with its torn-down scan task and leaves stale task_wdt entries behind.
    if (!g_connectKicked && g_sessionTarget.valid && (now - g_showStartMs) > 200) {
        WiFiConnection::getInstance().connect(g_sessionTarget.ssid, g_sessionTarget.password, g_sessionTarget.channel);
        g_connectKicked = true;
    }

    // Wait for STA association (we kick connect from this tick loop) then start the
    // engine using the real IPs the DHCP lease produced. If we never associate within
    // the window, flag the failure and leave the user to ESC out.
    if (g_connectKicked && !g_engineStarted && !g_assocFailed && g_sessionTarget.valid && g_engine) {
        if (WiFiConnection::getInstance().isConnected() &&
            WiFi.status() == WL_CONNECTED &&
            WiFi.localIP() != IPAddress(0, 0, 0, 0)) {
            uint32_t self_be = static_cast<uint32_t>(WiFi.localIP());
            uint32_t gw_be   = static_cast<uint32_t>(WiFi.gatewayIP());
            uint32_t mask_be = static_cast<uint32_t>(WiFi.subnetMask());
            g_engineStarted = g_engine->start(g_sessionTarget.ssid, self_be, gw_be, mask_be);
            if (!g_engineStarted) {
                // One-shot failure: avoid a tight retry loop. Engine logs the failing
                // init step via LOG_W so the console still shows the root cause.
                g_assocFailed = true;
            }
            needsRedraw_ = true;
        } else if (now - g_showStartMs > ASSOC_TIMEOUT_MS) {
            g_assocFailed = true;
            needsRedraw_ = true;
        }
    }

    // slice-0206 + slice-0210: watch the STA link. Extracted to a static so the
    // details screen can call it too; without that cover, link-loss during
    // drill-down goes undetected until the operator backs out.
    pollLinkHealth(now);
    if (g_linkLost) needsRedraw_ = true;

    // Tighten the redraw cadence while a probe is in flight so "probing..." updates
    // feel live; fall back to the slower idle tick once the engine is DONE/SWEEPING.
    uint32_t interval = REDRAW_INTERVAL_MS;
    if (g_engine && g_engine->state() == LanReconState::PROBING) {
        interval = PROBING_REDRAW_INTERVAL_MS;
    }
    if (now - lastRedraw_ > interval) {
        needsRedraw_ = true;
        lastRedraw_ = now;
    }
#endif
}

void LanReconScreen::refreshFooter() {
    // The footer's right column shares the strip with ENTER:Actions and `:Back,
    // which leaves roughly ~18 chars at Cardputer font 1. Formats below each stay
    // under that budget: progress focus during sweep/probe (host count is already
    // visible as the list length), outcome focus once the sweep settles.
    char right[32];
    unsigned swept = 0u;
    unsigned total = 0u;
    unsigned hosts = 0u;
    unsigned sat   = 0u;
    LanReconState st = LanReconState::IDLE;
    if (g_engine) {
        // slice-0212: take HostsLock around the table read. count_ is mutated by the
        // worker's upsertArp on core 0 under the same lock; the UI reads it on core 1.
        LanReconEngine::HostsLock lock(g_engine.get());
        swept = g_engine->swept();
        total = g_engine->sweepTotal();
        hosts = static_cast<unsigned>(g_engine->hosts().size());
        sat   = g_engine->saturationDropped();
        st    = g_engine->state();
    }
    if (g_linkLost) {
        // slice-0206 / C3: override all engine-state formats. The sweep is
        // stopped and the numbers it would show are stale.
        snprintf(right, sizeof(right), "LINK LOST");
        footerHints_.setRightContent(right);
        return;
    }
    switch (st) {
        case LanReconState::SWEEPING:
            snprintf(right, sizeof(right), "SWEEP %u/%u", swept, total);   // <= 13 ch
            break;
        case LanReconState::PROBING:
            snprintf(right, sizeof(right), "PROBE %u/%u", swept, total);   // <= 13 ch
            break;
        case LanReconState::DONE:
            // slice-0205 / C2: surface host-table saturation once sweep is
            // settled, so "DONE N hosts" never masks a capped scan.
            if (sat > 0) {
                snprintf(right, sizeof(right), "DONE %uh +%udrop", hosts, sat);
            } else {
                snprintf(right, sizeof(right), "DONE  %u hosts", hosts);
            }
            break;
        case LanReconState::CANCELLED:
            if (sat > 0) {
                snprintf(right, sizeof(right), "CANC %uh +%ud", hosts, sat);
            } else {
                snprintf(right, sizeof(right), "CANC %u/%u  %uh", swept, total, hosts);
            }
            break;
        default:
            snprintf(right, sizeof(right), "IDLE");
            break;
    }
    footerHints_.setRightContent(right);
}

void LanReconScreen::render(Canvas& canvas) {
    if (!active_ || !needsRedraw_) return;

    canvas.fillScreen(theme::BG_PRIMARY());
    ui::StatusBar::render(canvas, "LAN RECON", (g_engine ? g_engine->ssid() : ""));

    drawList(canvas);
    refreshFooter();
    footerHints_.render(canvas);

    if (actionMenu_.isVisible()) actionMenu_.render(canvas);

    needsRedraw_ = false;
}

void LanReconScreen::drawList(Canvas& canvas) {
    // Take the host lock for the whole render. The callback reads several LanHost fields
    // per row (ip, mac, vendor_tag, ports_mask, banner, flags, probing, last_probed_ms)
    // and the worker task on the other core is actively mutating them during a probe.
    LanReconEngine::HostsLock hostsLock(g_engine.get());
    rebuildVisible();
    int startY = config::STATUS_BAR_HEIGHT + 5;
    const int16_t itemHeight = 22;

    if (visibleCount_ == 0) {
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.setCursor(20, startY + 40);
        LanReconState st = (g_engine ? g_engine->state() : LanReconState::IDLE);
        const char* msg = "sweeping /24 ...";
        if (g_linkLost)                        msg = "connection lost";
        else if (g_assocFailed)                msg = "association failed";
        else if (!g_engineStarted)             msg = "associating ...";
        else if (st == LanReconState::DONE)   msg = "sweep done, 0 hosts";
        canvas.print(msg);
        // slice-0213: scope caveat. The sweep is ARP on the local /24, so IPv6-only
        // hosts never show up. Without this line a sparse LAN reads as clean.
        canvas.setCursor(20, startY + 56);
        canvas.print("ARP /24 IPv4 only");
        return;
    }

    const LanHostTable& hosts = g_engine->hosts();
    list_.setItemCount(visibleCount_);
    ScrollableList::render(canvas, list_, 0, startY, config::SCREEN_WIDTH,
        ITEMS_PER_PAGE * itemHeight, itemHeight,
        [&hosts, this](Canvas& c, int row, int16_t y, bool /*selected*/) {
            int idx = visibleIndex_[row];
            const LanHost& h = hosts.at(static_cast<size_t>(idx));
            bool whitelisted = false;
            for (uint32_t i = 0; i < whitelist_.count; ++i) {
                if (memcmp(whitelist_.entries[i].mac, h.mac, 6) == 0) {
                    whitelisted = true; break;
                }
            }

            // Left gutter: single-char status mark. 'G' for gateway, '*' whitelisted,
            // blank otherwise. Uses the same gutter the WiFi/BLE scanners reserve for
            // their decoration (signal bar, etc.), so indentation stays consistent.
            c.setTextSize(1);
            if (hosts.hasFlag(idx, LAN_HOST_FLAG_GATEWAY)) {
                c.setTextColor(theme::ACCENT());
                c.setCursor(5, y + 2);
                c.print('G');
            } else if (whitelisted) {
                c.setTextColor(theme::SUCCESS());
                c.setCursor(5, y + 2);
                c.print('*');
            }

            // Primary line: IP + name when known (slice-0188), else IP + MAC. MAC
            // stays visible on the host-details screen.
            c.setTextColor(whitelisted ? theme::TEXT_SECONDARY() : theme::TEXT_PRIMARY());
            char line[48];
            lanHostPrimaryLabel(h, line, sizeof(line));
            c.setCursor(20, y + 2);
            c.print(line);

            // Secondary line: probe-state label + banner snippet (both small/dim).
            // The label covers the four slice-0179 states: probing / not probed /
            // no open ports / comma-joined port list.
            //
            // Layout budget: at font 1 (6 px / cell) the row has
            //   ports:  x=20 .. x=92   (12 cols)
            //   banner: x=96 .. x=240  (24 cols, right-aligned)
            // Longer open-port counts and longer banners get truncated with a
            // trailing '.' so they never collide. The details screen carries
            // the full strings verbatim.
            constexpr size_t kPortsCols = 12;
            constexpr size_t kBannerCols = 24;
            char ports[32];
            lanHostPortsLabel(h, ports, sizeof(ports));
            if (strlen(ports) > kPortsCols) {
                ports[kPortsCols - 1] = '.';
                ports[kPortsCols]     = '\0';
            }
            c.setTextColor(theme::TEXT_SECONDARY());
            c.setCursor(20, y + 12);
            c.print(ports);

            // Right-side identifier slot: HTTP banner only (slice-0188). The
            // friendly name (SSDP/mDNS/NBNS) moved to the primary line since
            // it is the more identifying signal; the banner stays here because
            // it is a different axis of info (service type vs. hostname).
            char ident[32];
            ident[0] = '\0';
            if (h.banner[0]) {
                strncpy(ident, h.banner, sizeof(ident) - 1);
                ident[sizeof(ident) - 1] = '\0';
                if (strlen(ident) > kBannerCols) {
                    ident[kBannerCols - 1] = '.';
                    ident[kBannerCols]     = '\0';
                }
            }
            if (ident[0]) {
                // Right-align: compute the x so a 24-char slot sits against the edge.
                c.setCursor(config::SCREEN_WIDTH - kBannerCols * theme::FONT_CELL_WIDTH, y + 12);
                c.print(ident);
            }
        },
        !footerHints_.hasFocus());
}

bool LanReconScreen::handleInput(char key) {
    if (actionMenu_.isVisible()) {
        if (actionMenu_.handleInput(key)) { needsRedraw_ = true; return true; }
    }

    char action = 0;
    if (footerHints_.handleInputWithDispatch(key, action)) {
        if (action) return handleInput(action);
        needsRedraw_ = true;
        return true;
    }

    rebuildVisible();
    switch (key) {
        case ';': case 'k':
            list_.setItemCount(visibleCount_);
            list_.moveUp();
            needsRedraw_ = true;
            return true;
        case '.': case 'j':
            list_.setItemCount(visibleCount_);
            list_.moveDown();
            needsRedraw_ = true;
            return true;
        case '\n': {
            if (!g_engine) return true;
            LanReconEngine::HostsLock lock(g_engine.get());
            int hostIdx = selectedHostIndex(list_.selectedIndex());
            if (hostIdx >= 0) {
                contextHost_ = g_engine->hosts().at(static_cast<size_t>(hostIdx));
                setupActionMenu(contextHost_);
                actionMenu_.show();
                needsRedraw_ = true;
            }
            return true;
        }
        case '`':
            shouldExit_ = true;
            return true;
    }
    return false;
}

void LanReconScreen::setupActionMenu(const LanHost& host) {
    actionMenu_.clearItems();
    char title[32];
    uint8_t* ip = reinterpret_cast<uint8_t*>(const_cast<uint32_t*>(&host.ip));
    snprintf(title, sizeof(title), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    actionMenu_.setTitle(title);

    // Two per-protocol scans sit above Inspect. The protocols are orthogonal: the
    // host's port bitmap holds TCP and UDP bits at once, and a per-protocol rescan
    // wipes only its own bits (slice-0180). The Scan/Rescan toggle was dropped on
    // the two-protocol move so both rows have stable labels.
    actionMenu_.addItem('S', "Scan TCP", true);
    actionMenu_.addItem('U', "Scan UDP", true);
    actionMenu_.addItem('I', "Inspect details", true);
    actionMenu_.addItem('D', "Open in dashboard", true);
    // Whitelist row flips Add/Remove based on the current entry's state, same pattern
    // the WiFi scanner uses for Connect/Disconnect.
    bool whitelisted = false;
    for (uint32_t i = 0; i < whitelist_.count; ++i) {
        if (memcmp(whitelist_.entries[i].mac, host.mac, 6) == 0) {
            whitelisted = true;
            break;
        }
    }
    if (whitelisted) {
        // "Delete" per CLAUDE.md destructive-verb table: whitelist entries are stored
        // on SD, so removal destroys a stored item (slice-0213).
        actionMenu_.addItem('W', "Delete from whitelist", true);
    } else {
        actionMenu_.addItem('W', "Add to whitelist", true);
    }
    // "Hide" per slice-0213: the row stays in the table and the MAC still de-dupes
    // on rediscovery; only the list visibility and selection path are affected.
    actionMenu_.addItem('X', "Hide from list", true);

    actionMenu_.setOnAction([this](char a) { handleAction(a); });
    actionMenu_.setOnDismiss([this]() { needsRedraw_ = true; });
}

void LanReconScreen::handleAction(char action) {
    switch (action) {
        case 'S': case 's':
        case 'U': case 'u': {
            // Per-protocol port scan on the selected host. Each protocol has its own
            // single-slot request: a TCP scan posted while a UDP probe is in flight waits
            // for the current probe to complete, and vice versa. A duplicate request on
            // the same slot is dropped and surfaces as "probe busy".
            if (!g_engine) break;
            int idx;
            {
                LanReconEngine::HostsLock lock(g_engine.get());
                idx = selectedHostIndex(list_.selectedIndex());
            }
            if (idx < 0) break;
            const bool tcp = (action == 'S' || action == 's');
            const bool ok  = tcp ? g_engine->requestTcpProbe(idx)
                                 : g_engine->requestUdpProbe(idx);
            if (ok) {
                ToastManager::getInstance().show(tcp ? "scanning TCP..." : "scanning UDP...");
            } else {
                ToastManager::getInstance().show("probe busy");
            }
            break;
        }
        case 'I': case 'i': {
            // Inspect details: stage the host for the details screen and queue a navigation
            // event. Main.cpp's launchLanRecon handler routes to LAN_HOST_DETAILS after this
            // call stack unwinds, so no setActiveScreen-mid-callback UAF.
            bool whitelisted = false;
            for (uint32_t i = 0; i < whitelist_.count; ++i) {
                if (memcmp(whitelist_.entries[i].mac, contextHost_.mac, 6) == 0) {
                    whitelisted = true;
                    break;
                }
            }
            LanHostDetailsScreen::setPendingHost(contextHost_, whitelisted);
            EventData evt(EventType::LAN_RECON_TARGET_SELECTED);
            evt.payload.attackTarget.targetScreen = static_cast<int16_t>(ScreenId::LAN_HOST_DETAILS);
            memcpy(evt.payload.attackTarget.bssid, contextHost_.mac, 6);
            strncpy(evt.payload.attackTarget.ssid, (g_engine ? g_engine->ssid() : ""), 32);
            evt.payload.attackTarget.ssid[32] = '\0';
            evt.payload.attackTarget.channel = 0;
            EventBus::getInstance().queue(evt);
            break;
        }
        case 'D': case 'd':
            // Dashboard push lives with the dashboard LAN table (follow-up slice); the
            // engine's LAN_HOST_* events already feed it once that lands.
            ToastManager::getInstance().show("dashboard push: pending");
            break;
        case 'W': case 'w': {
            // Toggle whitelist membership for this MAC, persist to SD. On present, drop
            // the entry (compacting the array by moving the last entry into the slot).
            // slice-0208 / C5: refuse the toggle if the on-SD file is corrupt or too
            // large; a save here would overwrite the real file with the empty buffer
            // we fell back to at load time.
            if (whitelist_corrupt_) {
                ToastManager::getInstance().show("whitelist corrupt");
                break;
            }
            int found = -1;
            for (uint32_t i = 0; i < whitelist_.count; ++i) {
                if (memcmp(whitelist_.entries[i].mac, contextHost_.mac, 6) == 0) {
                    found = static_cast<int>(i);
                    break;
                }
            }
            if (found >= 0) {
                uint32_t last = whitelist_.count - 1;
                if (static_cast<uint32_t>(found) != last) {
                    whitelist_.entries[found] = whitelist_.entries[last];
                }
                memset(&whitelist_.entries[last], 0, sizeof(whitelist_.entries[last]));
                whitelist_.count = last;
                if (saveWhitelist(whitelist_)) {
                    ToastManager::getInstance().show("removed from whitelist");
                } else {
                    ToastManager::getInstance().show("SD write failed");
                }
            } else if (whitelist_.count < LAN_WHITELIST_ENTRIES_MAX) {
                LanWhitelistEntry& e = whitelist_.entries[whitelist_.count++];
                memcpy(e.mac, contextHost_.mac, 6);
                e.ip_at_entry = contextHost_.ip;
                e.note[0] = '\0';
#ifdef ESP32
                e.added_at_epoch = static_cast<uint32_t>(time(nullptr));
#else
                e.added_at_epoch = 0;
#endif
                strncpy(whitelist_.ssid, (g_engine ? g_engine->ssid() : ""), sizeof(whitelist_.ssid) - 1);
                if (saveWhitelist(whitelist_)) {
                    ToastManager::getInstance().show("whitelisted");
                } else {
                    ToastManager::getInstance().show("SD write failed");
                }
            } else {
                ToastManager::getInstance().show("whitelist full");
            }
            break;
        }
        case 'X': case 'x': {
            // Drop this host from the current session view; MAC can reappear on rediscovery.
            // The engine owns a mutable table; we flip LAN_HOST_FLAG_HIDDEN rather than
            // shifting storage so indices stay stable for the probe loop. drawList and
            // selection skip rows carrying this flag via rebuildVisible().
            if (g_engine) {
                LanReconEngine::HostsLock lock(g_engine.get());
                int idx = selectedHostIndex(list_.selectedIndex());
                if (idx >= 0) {
                    g_engine->hostsMutable().setFlag(idx, LAN_HOST_FLAG_HIDDEN, true);
                    rebuildVisible();
                    list_.setItemCount(visibleCount_);
                    // Clamp the selection to the new (shorter) visible list so the
                    // cursor does not end up past the last visible row.
                    while (list_.selectedIndex() >= visibleCount_ && visibleCount_ > 0) {
                        list_.moveUp();
                    }
                }
            }
            ToastManager::getInstance().show("hidden from session");
            break;
        }
    }
    needsRedraw_ = true;
}

} // namespace adversary
