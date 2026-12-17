#include "ui/menu_factory.h"

#include "ui/menu_actions.h"
#include "ui/components/status_bar.h"        // ui::g_gpsDetected / ui::g_rfidDetected
#include "hal/storage/sd_manager.h"          // SDManager::getInstance()
#include "hal/expansion/expansion_cap.h"     // hal::resolvedExpansionCap()
#include "assets/generated_icons.h"          // assets::ICON_*

namespace adversary {

std::vector<MenuItem> buildRootMenuItems() {
    using adversary::MenuItem;
    using adversary::MenuItemType;

    // Handshake has three peer flows (ADR-0094/0138): Auto Hunt (self-targeting), Manual
    // (scanner-targeted), and Clientless PMKID (inject auth+assoc to solicit M1, no deauth).
    // A nested submenu surfaces each as a first-class entry instead of hiding them behind an
    // in-screen mode toggle.
    std::vector<MenuItem> handshakeMenu = {
        MenuItem::action("Auto Hunt", ACTION_HANDSHAKE_AUTO, 'a'),
        MenuItem::action("Manual Capture", ACTION_HANDSHAKE_MANUAL, 'm'),
        MenuItem::action("Clientless PMKID", ACTION_HANDSHAKE_CLIENTLESS, 'c'),
        MenuItem::separator(),
        MenuItem::back()
    };

    // Wireless submenu, grouped Recon / Attacks / Data with a separator between bands so the
    // ~12 entries read as three intents instead of one flat wall (Back last: entry lands the
    // cursor on a real action, and with wrap-around nav Back is one Up-press away from the top).
    std::vector<MenuItem> wirelessMenu = {
        // Recon: passive discovery, nothing transmitted at the target.
        MenuItem::action("Scan Networks", ACTION_SCAN_NETWORKS, 's'),
        MenuItem::action("Packet Sniffer", ACTION_PACKET_SNIFFER, 'p'),
        // Live-gated (slice-0042): a GPS attached after boot un-greys Wardriving on the next
        // frame after a Modules Re-scan refreshes g_gpsDetected, with no menu rebuild. Keyed
        // 'w', not 'd': 'd' collided with Deauth below and was a dead shortcut (the first
        // 'd' match won, so Wardriving's key never fired).
        MenuItem::gated("Wardriving", ACTION_WARDRIVING, 'w', "Wardriving (No GPS)",
                        []{ return adversary::ui::g_gpsDetected; }),

        MenuItem::separator(),
        // Attacks: active transmission. Handshake leads as the headline WPA-capture flow.
        MenuItem::submenu("Handshake", handshakeMenu, 'h'),
        MenuItem::action("Deauth Attack", ACTION_DEAUTH_ATTACK, 'd'),
        MenuItem::action("Beacon Spam", ACTION_BEACON_SPAM, 'b'),
        MenuItem::action("Probe Flood", ACTION_PROBE_FLOOD, 'f'),
        MenuItem::action("Evil Twin AP", ACTION_EVIL_TWIN, 'e'),
        MenuItem::action("Karma AP", ACTION_KARMA_AP, 'k'),
        // LAN recon is per-AP: the entry routes to the scanner with an info toast
        // explaining the "pick AP → ENTER menu → LAN recon" path (slice-0178).
        MenuItem::action("LAN Recon", ACTION_LAN_RECON, 'n'),

        MenuItem::separator(),
        // Data: browse/manage what the recon and attacks produced. Captures is a pure browser
        // over SD capture files — nothing to show without a card, so gate it on the cached
        // isReady() bool live (slice-0042): mounting a card (boot or Retry SD Mount) un-greys
        // it on the next frame. Safe to poll per-frame because isReady() is a flag read, not
        // SD I/O (unlike the SERVER tile's fileExists gate).
        MenuItem::gated("Captures", ACTION_CAPTURES, 'c', "Captures (No SD)",
                        []{ return adversary::SDManager::getInstance().isReady(); }),
        MenuItem::action("Whitelist", ACTION_WHITELIST, 'l'),

        MenuItem::separator(),
        MenuItem::back()
    };

    // BLE submenu, grouped Recon / Attacks to match the Wireless submenu's banding (one
    // separator between bands). BLE has no persisted-capture browser, so there is no Data
    // band: just Recon (passive discovery) then Attacks (active transmission). Shortcut keys
    // audited for collisions while regrouping: s/a/h/i/p are all distinct (no dead keys like
    // the Wireless 'd' clash that this house-style pass fixed there).
    std::vector<MenuItem> bleMenu = {
        // Recon: passive discovery, nothing transmitted at the target.
        MenuItem::action("BLE Scanner", ACTION_BLE_SCAN, 's'),

        MenuItem::separator(),
        // Attacks: active transmission.
        MenuItem::action("Apple Attack", ACTION_BLE_APPLE_ATTACK, 'a'),
        // BadBLE has no built-in scripts — it only runs SD .txt scripts, so it is useless
        // without a card (slice-0021). Live-gated on the cached isReady() bool (slice-0042).
        MenuItem::gated("BadBLE (HID)", ACTION_BLE_BAD_BLE, 'h', "BadBLE (No SD)",
                        []{ return adversary::SDManager::getInstance().isReady(); }),
        MenuItem::action("Identity Spoof", ACTION_BLE_SPOOF, 'i'),
        MenuItem::action("BLE Spam", ACTION_BLE_SPAM, 'p'),

        MenuItem::separator(),
        MenuItem::back()
    };

    std::vector<MenuItem> irMenu = {
        MenuItem::action("TV-B-Gone", ACTION_IR_TVB_GONE, 't'),
        MenuItem::action("Record / Replay", ACTION_IR_RECORD, 'r'),
        MenuItem::separator(),
        MenuItem::back()
    };

    // RFID submenu
    std::vector<MenuItem> rfidMenu = {
        // Live-gated (slice-0042): an RFID module hot-inserted and picked up by the Modules
        // Re-scan un-greys this on the next frame, matching the carousel RFID tile, with no
        // reboot or menu rebuild. This is the submenu-greying desync slice-0042 fixes.
        MenuItem::gated("RFID Dashboard", ACTION_RFID_DASHBOARD, 'd', "RFID (Module missing)",
                        []{ return adversary::ui::g_rfidDetected; }),
        // RFID Write (slice-0043): restore a .nfc dump onto a card. Same live gate as the
        // dashboard (needs the module); opens the RFID screen straight into its write flow.
        MenuItem::gated("RFID Write", ACTION_RFID_WRITE, 'w', "RFID Write (Module missing)",
                        []{ return adversary::ui::g_rfidDetected; }),
        MenuItem::separator(),
        MenuItem::back()
    };

    // HID submenu (USB HID keystroke/mouse injection)
    std::vector<MenuItem> hidMenu = {
#if defined(TARGET_CARDPUTER)
        MenuItem::action("BadUSB (HID)", ACTION_USB_BADUSB, 'u'),
        MenuItem::action("Mouse Jiggler", ACTION_MOUSE_JIGGLER, 'm'),
#else
        MenuItem::disabled("BadUSB (No USB-OTG)"),
        MenuItem::disabled("Mouse Jiggler (No USB-OTG)"),
#endif
        MenuItem::separator(),
        MenuItem::back()
    };

    // Main menu
    std::vector<MenuItem> rootMenu;
    rootMenu.push_back(MenuItem::submenu("Wireless", wirelessMenu, 'w'));
    rootMenu.push_back(MenuItem::submenu("BLE", bleMenu, 'b'));
    rootMenu.push_back(MenuItem::submenu("Infrared", irMenu, 'i'));
    rootMenu.push_back(MenuItem::submenu("RFID", rfidMenu, 'r'));
    rootMenu.push_back(MenuItem::submenu("HID", hidMenu, 'h'));
    rootMenu.push_back(MenuItem::separator());
    rootMenu.push_back(MenuItem::action("Settings", ACTION_SETTINGS));
    rootMenu.push_back(MenuItem::action("About", ACTION_ABOUT));

    return rootMenu;
}

std::vector<CarouselItem> buildCarouselItems() {
    auto& sdManager = adversary::SDManager::getInstance();

    // Initialize Carousel adversary::Menu for Root icons.
    // Hardware-gated tiles (RFID, RADIO) carry a live enabledFn instead of a
    // boot-frozen bool so the Modules dashboard's hot-swap Re-scan un-greys them
    // without a reboot (slice-0018); always-on tiles keep the plain bool.
    std::vector<adversary::CarouselItem> carouselItems = {
        {"WIRELESS", adversary::assets::ICON_WIRELESS, -1, true, "", nullptr}, // -1 = navigate to submenu in mainMenu
        {"BLE", adversary::assets::ICON_BLE, -2, true, "", nullptr},
        {"INFRARED", adversary::assets::ICON_INFRARED, -3, true, "", nullptr},
        {"RFID", adversary::assets::ICON_RFID, -4, false, "RFID module not found",
         []{ return adversary::ui::g_rfidDetected; }},
        {"HID", adversary::assets::ICON_HID, -5, true, "", nullptr}
    };

    // Radio entry — always present, greyed out when the multi-radio cap is not
    // detected, matching the RFID entry's optional-hardware convention (slice-0002).
    carouselItems.push_back({"RADIO", adversary::assets::ICON_RADIO, ACTION_RADIO,
                             false, "No radio cap found",
                             []{ return adversary::hal::resolvedExpansionCap() !=
                                        adversary::hal::ExpansionCap::None; }});

    // SD Storage view — read-only overview of the `/adversary/` tree + card
    // capacity. Placed before MODULES because more operators will reach for SD
    // than for external modules (slice-0167). Tile always visible, greyed when
    // the card is not mounted. Labelled "STORAGE" (not "SD") since the icon
    // already carries the "SD" glyph — the word would be redundant.
    carouselItems.push_back({"STORAGE", adversary::assets::ICON_SD, ACTION_STORAGE,
                             false, "SD not mounted",
                             []{ return SDManager::getInstance().isReady(); }});

    // Sessions entry (slice-0247): engagement-session browser and new-session
    // wizard. meta.json files live under /adversary/sessions/, so the tile is
    // SD-gated the same way STORAGE is. Icon: clipboard (authorized scope) with
    // a filled dot upper-right (active recording), both halves of what a session
    // is in one glyph.
    carouselItems.push_back({"SESSIONS", adversary::assets::ICON_SESSIONS, ACTION_SESSIONS,
                             false, "SD not mounted",
                             []{ return SDManager::getInstance().isReady(); }});

    // Modules entry — live peripheral inventory + hot-swap Re-scan (slice-0018).
    carouselItems.push_back({"MODULES", adversary::assets::ICON_MODULES, ACTION_MODULES,
                             true, "", nullptr});

    // Server entry - the dashboard shell is embedded in the firmware (ADR-0168,
    // slice-0169), so it is always present; the server only needs a mounted card
    // for the capture data the /api/* endpoints read live. Gate on SD-ready alone,
    // so the sole greyed reason is "No SD card" (the former "Dashboard index
    // missing" state can no longer occur). isReady() is a cached bool, safe to read
    // per build; a menu rebuild on Retry SD Mount refreshes it.
    carouselItems.push_back({"SERVER", adversary::assets::ICON_SERVER, ACTION_SERVER,
                             sdManager.isReady(), "No SD card", nullptr});

    carouselItems.push_back({"SETTINGS", adversary::assets::ICON_SETTINGS, ACTION_SETTINGS, true, "", nullptr});
    carouselItems.push_back({"ABOUT", adversary::assets::ICON_ABOUT, ACTION_ABOUT, true, "", nullptr});

    return carouselItems;
}

} // namespace adversary
