/**
 * @file lan_recon_screen.h
 * @brief LAN recon Phase 1b scanner screen (slice-0178, ADR-0176).
 *
 * Composes the shared list / action-menu / footer-hints primitives directly, the same way
 * scanner_screen and ble_scanner_screen do. Owns one LanReconEngine and subscribes to the
 * two LAN_HOST_* events to keep its row list in sync with the worker.
 */

#pragma once

#include "ui/screens/screen_interface.h"
#include "ui/components/footer_hints.h"
#include "ui/components/action_menu.h"
#include "ui/components/list_scroll_model.h"
#include "ui/components/scrollable_list.h"
#include "modules/network/lan_recon/lan_recon_engine.h"
#include "modules/network/lan_recon/lan_whitelist.h"

#include <cstdint>

namespace adversary {

/**
 * Parameters the WiFi scanner hands to the screen just before it is shown. The screen
 * reads them in show() and then clears them. Set via setPendingTarget() from
 * scanner_screen.cpp (slice-0178 entry point).
 */
struct LanReconTarget {
    char     ssid[33];
    char     password[65];    // PSK for WPA2 join; empty for open APs
    uint8_t  channel;         // AP channel, 0 to let the stack pick
    uint32_t self_ip_be;      // our station IP in network order (populated post-assoc)
    uint32_t gateway_ip_be;   // gateway IP in network order (populated post-assoc)
    uint32_t netmask_be;      // subnet mask in network order (populated post-assoc)
    bool     valid;
};

class LanReconScreen : public IScreen {
public:
    LanReconScreen();
    ~LanReconScreen() override;

    void show() override;
    void hide() override;
    bool isVisible() const override { return active_; }
    void update() override;
    void render(Canvas& canvas) override;
    void requestRedraw() override { needsRedraw_ = true; }
    bool handleInput(char key) override;
    bool shouldExitToMenu() const override { return shouldExit_; }
    void resetExitFlag() override { shouldExit_ = false; }
    const char* getName() const override { return "LAN Recon"; }
    ScreenId getId() const override { return ScreenId::LAN_RECON; }

    /**
     * Set the target context the next LAN recon run uses. Called by scanner_screen just
     * before setActiveScreen(ScreenId::LAN_RECON). Lives in a static so the factory-created
     * screen can read it in its show() without a mutable constructor.
     */
    static void setPendingTarget(const LanReconTarget& t);

    /**
     * Four-state outcome of a by-MAC probe request from the host-details screen.
     * slice-0207 / C4: the details screen can outlive the engine session and can
     * hold a MAC that is no longer in the host table; both are distinct from the
     * single-slot "already pending" rejection and surface as different toasts.
     */
    enum class ProbeRequestResult : uint8_t {
        Started,       // request enqueued; show "scanning X..."
        Busy,          // single-slot already holds a pending index
        SessionEnded,  // g_engine is null; details screen outlived the session
        HostGone,      // engine is live but the MAC is not in the host table
    };

    /**
     * Enqueue a TCP or UDP port-probe against the host with this MAC, if the current
     * LAN recon session still owns it. Called from the host-details screen's
     * `T: Scan TCP` / `U: Scan UDP` footer bindings so it does not need direct access
     * to the engine. Returns the rejection cause when the request did not start so
     * the caller can toast a truthful reason (slice-0207 / C4).
     */
    static ProbeRequestResult requestTcpProbeByMac(const uint8_t mac[6]);
    static ProbeRequestResult requestUdpProbeByMac(const uint8_t mac[6]);

    /**
     * Run the slice-0206 STA link-health poll on the current LAN recon session.
     * Debounced; on sustained non-connected the engine is stopped and `g_linkLost`
     * is set. Called from `LanReconScreen::update()` (list) AND from
     * `LanHostDetailsScreen::update()` (details) so the invariant holds across
     * drill-down (slice-0210 / final-pass).
     */
    static void pollLinkHealth(uint32_t now_ms);

    /**
     * Copy the current record for the host with this MAC into `out`. Returns
     * true on success, false if the session is gone or the MAC is not in the
     * host table. Takes the hosts lock internally so the read is coherent.
     * Used by the host-details screen's LAN_HOST_UPDATED subscription to
     * refresh its snapshot without touching the engine pointer.
     */
    static bool readHostByMac(const uint8_t mac[6], LanHost& out);
    /// slice-0234 amendment (adversarial-pass finding #2): IP-keyed read for rows
    /// that were IP-seeded from bridged passive traffic and have a zeroed MAC.
    static bool readHostByIp(uint32_t ip_be, LanHost& out);

private:
    void drawList(Canvas& canvas);
    void setupActionMenu(const LanHost& host);
    void handleAction(char action);
    void refreshFooter();
    void rebuildVisible();
    int  selectedHostIndex(int displayRow);

    // The engine, target, and sweep-flight flags live in file-scope session
    // statics (see lan_recon_screen.cpp) so a factory-rebuild of this screen
    // after a drill-down into the details view comes back to the same running
    // sweep. The whitelist cache and the visible-row mapping used to be
    // file-scope too (slice-0177 scaffold); slice-0181 moved them to instance
    // members so their BSS cost is paid only while the screen is on screen.
    // `whitelist_` is rehydrated from SD at every show() so a drill-down
    // round-trip comes back to a correctly-marked list without extra state.
    ui::FooterHints        footerHints_;
    ui::ActionMenu         actionMenu_;
    ListScrollModel        list_;
    LanHost                contextHost_;
    LanWhitelist           whitelist_;
    int                    visibleIndex_[LAN_HOST_TABLE_CAPACITY];
    int                    visibleCount_;
    uint32_t               discoveredSub_;
    uint32_t               updatedSub_;
    uint32_t               lastRedraw_;
    bool                   active_;
    bool                   shouldExit_;
    bool                   needsRedraw_;
    // slice-0208 / C5: true when the SSID's whitelist file is on SD but
    // could not be read or parsed. In that state the `W` toggle refuses
    // to save so the next write does not destroy a file we failed to
    // interpret here. Reset on every show() before the load.
    bool                   whitelist_corrupt_;

    // Four rows fit between STATUS_BAR_HEIGHT (20) + top-padding (5) and the
    // FOOTER_HEIGHT (16) band on the 135 px display: 135 - 25 - 16 = 94 px / 22 px =
    // 4.27 rows. Five rows (the former value) partially rendered the last row under the
    // footer; see slice-0179 cleanup. Other scanner lists (wifi/ble) inherit the same
    // 5-row size and the same hidden-row glitch; they are tracked as a follow-up rather
    // than silently retuned here.
    static constexpr int ITEMS_PER_PAGE = 4;
};

} // namespace adversary
