/**
 * @file radio_screen.cpp
 * @brief RadioScreen — CC1101 sub-GHz console: OOK + FSK capture/replay, band
 *        sweep, jammer, and the NRF24 analyzer (slice-0003 / 0006 / 0017 / 0019).
 */

#include "radio_screen.h"

#include <cmath>
#include <cstdio>
#include <cstring>

#include "../../hal/expansion/expansion_cap.h"
#include "../../hal/expansion/cc1101.h"
#include "../../hal/expansion/nrf24.h"
#include "../../hal/storage/sd_manager.h"
#include "../../hal/input/input_manager.h"
#include "../../modules/rf/ook_rmt.h"
#include "../components/toast_manager.h"
#include "../components/pulse_strip.h"

#ifdef ESP32
#include <Arduino.h>
#include <SD.h>
#include "utils/log.h"
#endif

namespace adversary {

namespace {

struct FreqPreset {
    double mhz;
    const char* label;
};

// The OOK bands the console offers, keyed to the named constants in cc1101.h.
const FreqPreset PRESETS[] = {
    {hal::CC1101_FREQ_315_MHZ, "315.00 MHz"},
    {hal::CC1101_FREQ_43392_MHZ, "433.92 MHz"},
    {hal::CC1101_FREQ_86835_MHZ, "868.35 MHz"},
    {hal::CC1101_FREQ_915_MHZ, "915.00 MHz"},
};
constexpr int PRESET_COUNT = 4;
constexpr int DEFAULT_PRESET = 1;  // 433.92 MHz — the common fixed-code band

// The band-sweep samples exactly the capture presets, so its model width and the
// preset table must agree or the sweep would index past the peak array.
static_assert(PRESET_COUNT == static_cast<int>(rf::BAND_SWEEP_COUNT),
              "band-sweep band count must match the frequency-preset table");

// CC1101 Sub-GHz console main menu. Named so the dispatch reads by intent, not by
// bare index — inserting an item here shifts the later ones, so the indices must
// never be spelled as literals.
enum MainItem : int {
    MAIN_CAPTURE = 0,   // OOK raw capture
    MAIN_FSK_CAPTURE,   // FSK demodulated capture (slice-0019)
    MAIN_BAND_SWEEP,
    MAIN_SAVED,
    MAIN_FREQUENCY,
    MAIN_JAM,
    MAIN_ITEM_COUNT
};
const char* const MAIN_ITEMS[MAIN_ITEM_COUNT] = {
    "OOK Capture", "FSK Capture", "Band sweep", "Saved signals", "Frequency", "Jam"
};

// FSK modem presets (slice-0019). Deviation/data-rate/RX-bandwidth cannot be
// inferred from an unknown signal, so the operator iterates this table of common
// sub-GHz configurations. GFSK reception is the 2-FSK demod path; MSK entries stay
// above the CC1101 ~26 kBaud floor (cc1101FskConfigValid guards the rest).
struct FskPreset {
    const char* label;
    double mhz;
    rf::Modulation modulation;
    double deviationHz;
    double dataRateBaud;
    double rxBwHz;
};
const FskPreset FSK_PRESETS[] = {
    {"433 2FSK 4.8k",  hal::CC1101_FREQ_43392_MHZ, rf::Modulation::Fsk2,  47607.0,   4800.0, 203125.0},
    {"433 2FSK 2.4k",  hal::CC1101_FREQ_43392_MHZ, rf::Modulation::Fsk2,   5157.0,   2400.0, 101562.0},
    {"868 GFSK 38k",   hal::CC1101_FREQ_86835_MHZ, rf::Modulation::Gfsk,  20000.0,  38400.0, 203125.0},
    {"915 2FSK 250k",  hal::CC1101_FREQ_915_MHZ,   rf::Modulation::Fsk2, 127000.0, 250000.0, 541666.0},
    {"915 MSK 125k",   hal::CC1101_FREQ_915_MHZ,   rf::Modulation::Msk,       0.0, 125000.0, 270833.0},
    {"915 MSK 500k",   hal::CC1101_FREQ_915_MHZ,   rf::Modulation::Msk,       0.0, 500000.0, 541666.0},
};
constexpr int FSK_PRESET_COUNT =
    static_cast<int>(sizeof(FSK_PRESETS) / sizeof(FSK_PRESETS[0]));

// Storage modulation -> CC1101 MOD_FORMAT register value. The screen bridges the
// module-layer enum and the HAL register bits so neither depends on the other.
uint8_t cc1101ModFormatFor(rf::Modulation mod) {
    switch (mod) {
        case rf::Modulation::Fsk2: return hal::CC1101_MOD_2FSK;
        case rf::Modulation::Gfsk: return hal::CC1101_MOD_GFSK;
        case rf::Modulation::Msk:  return hal::CC1101_MOD_MSK;
        case rf::Modulation::Ook:  return hal::CC1101_MOD_ASK_OOK;
    }
    return hal::CC1101_MOD_ASK_OOK;
}

// Bound for a formatted feedback line; toasts truncate at 63.
constexpr size_t MESSAGE_BUF = 64;

// Band-sweep display scaling: dBm mapped onto bar height. SWEEP_FLOOR is an empty
// bar (ambient noise), SWEEP_CEIL a full one (a remote right on top of the radio).
constexpr int16_t SWEEP_FLOOR_DBM = -110;
constexpr int16_t SWEEP_CEIL_DBM = -20;
// RSSI settle time after entering RX before the reading is valid (CC1101 needs a
// few RSSI samples at this RX bandwidth; measured headroom added on top).
constexpr uint32_t RSSI_SETTLE_US = 1500;

// Move a wrapping list cursor with the Cardputer's ;/. keys and follow it with
// the scroll window. Returns true iff @p key was an up/down key.
bool listNav(char key, int& selection, int count, int& scroll, int visible) {
    if (count <= 0) return false;
    if (key == ';') {
        selection = (selection - 1 + count) % count;
    } else if (key == '.') {
        selection = (selection + 1) % count;
    } else {
        return false;
    }
    if (selection < scroll) scroll = selection;
    else if (selection >= scroll + visible) scroll = selection - visible + 1;
    return true;
}

// listNav's equivalent for a list backed by the shared ListScrollModel: the model owns the
// selection + scroll window + wrap, so this just routes the up/down keys. Returns true if the
// key was a nav key (matching listNav so call sites stay identical).
bool modelNav(char key, ListScrollModel& model, int count) {
    if (key != ';' && key != '.') return false;
    model.setItemCount(count);
    if (key == ';') model.moveUp();
    else model.moveDown();
    return true;
}

}  // namespace

RadioScreen::RadioScreen()
    : visible_(false)
    , shouldExit_(false)
    , needsRedraw_(true)
    , available_(false)
    , state_(MenuState::RADIO_SELECT)
    , lastHintState_(MenuState::RADIO_SELECT)
    , radioSelection_(0)
    , presetIndex_(DEFAULT_PRESET)
    , captureIsFsk_(false)
    , actionSelection_(0)
    , captureStage_(0)
    , jamModeSel_(0)
    , jamArmed_(false)
    , jamEmitting_(false)
    , actionSignalValid_(false)
    , scanChannel_(0)
    , scanActive_(false)
    , sweepBand_(0)
    , sweepActive_(false)
{
}

RadioScreen::~RadioScreen() {
    deinit();
}

void RadioScreen::init() {}

void RadioScreen::deinit() {
    hide();
}

void RadioScreen::show() {
    visible_ = true;
    shouldExit_ = false;
    needsRedraw_ = true;
    state_ = MenuState::RADIO_SELECT;
    radioSelection_ = 0;
    mainList_.setItemCount(0);
    captureStage_ = 0;
    confirmDialog_.hide();

    available_ = (hal::resolvedExpansionCap() != hal::ExpansionCap::None) &&
                 (SDManager::getInstance().spiBus() != nullptr);

    lastHintState_ = state_;
    updateFooterHints();
}

// Footer hints follow the state so the operator always sees the live actions
// (the house convention: FooterHints::handleInputWithDispatch + per-state setHints).
void RadioScreen::updateFooterHints() {
    if (!available_) {
        footerHints_.setHints({{'`', "Back"}});
        return;
    }
    switch (state_) {
        case MenuState::RADIO_SELECT:
        case MenuState::MAIN:
            footerHints_.setHints({{' ', "Focus"}, {';', "Nav"}, {'\n', "Select"}, {'`', "Back"}});
            break;
        case MenuState::NRF_SCAN:
        case MenuState::BAND_SWEEP:
            footerHints_.setHints({{'`', "Back"}});  // live sweep owns the view
            break;
        case MenuState::SIGNAL_LIST:
            footerHints_.setHints({{' ', "Focus"}, {';', "Nav"},
                                   {'\n', "Select", !signals_.empty()}, {'`', "Back"}});
            break;
        case MenuState::SIGNAL_ACTION:
            footerHints_.setHints({{' ', "Focus"}, {';', "Nav"}, {'\n', "Select"}, {'`', "Back"}});
            break;
        case MenuState::CAPTURE_REVIEW:
            footerHints_.setHints({{'S', "Save"}, {'`', "Discard"}});
            break;
        case MenuState::FREQ_SELECT:
            footerHints_.setHints({{' ', "Focus"}, {';', "Nav"}, {'\n', "Select"}, {'`', "Back"}});
            break;
        case MenuState::FSK_SELECT:
            footerHints_.setHints({{' ', "Focus"}, {';', "Nav"}, {'\n', "Capture"}, {'`', "Back"}});
            break;
        case MenuState::JAM_SELECT:
            footerHints_.setHints({{' ', "Focus"}, {';', "Nav"}, {'\n', "Select"}, {'`', "Back"}});
            break;
        case MenuState::JAM_ACTIVE:
            footerHints_.setHints({});  // hold-to-jam owns the input; SPACE = emit
            break;
        case MenuState::CAPTURING:
        case MenuState::NAMING:
            footerHints_.setHints({});  // blocking / popup owns the input
            break;
    }
}

void RadioScreen::hide() {
    // Leaving the screen mid-sweep or mid-jam must power the radio down and release
    // the bus, or a stuck carrier / unowned SD bus outlives the screen.
    if (scanActive_) stopNrfScan();
    if (sweepActive_) stopBandSweep();
    if (jamArmed_) jamDisarm();
    // Release the two OokSignal buffers' heap capacity (up to 2 x 4 KB at OOK_MAX_PULSES).
    // Next show() rebuilds from scratch; slice-0226.
    pendingSignal_.durationsUs = std::vector<uint16_t>{};
    actionSignal_.durationsUs = std::vector<uint16_t>{};
    visible_ = false;
}

double RadioScreen::currentFreqMHz() const {
    return PRESETS[presetIndex_].mhz;
}

void RadioScreen::fullPath(const char* name, char* out, size_t outSize) const {
    snprintf(out, outSize, "%s/%s", config::SD_SUBGHZ_PATH, name);
}

// --- Capture / replay orchestration (borrowed bus; remount after) ------------

bool RadioScreen::captureSignal(rf::OokSignal& out) {
    // OOK and FSK share the RMT edge-timing path (the FSK demod drives GDO0 with a
    // recovered NRZ line just as the OOK slicer does); only the radio config and the
    // stored descriptor differ. captureIsFsk_ is set when the operator enters.
    const FskPreset& fsk = FSK_PRESETS[fskList_.selectedIndex()];
    const double mhz = captureIsFsk_ ? fsk.mhz : currentFreqMHz();
    bool ok = false;
    if (captureIsFsk_) {
        if (hal::cc1101ConfigureFsk(mhz, cc1101ModFormatFor(fsk.modulation),
                                    fsk.deviationHz, fsk.dataRateBaud, fsk.rxBwHz) &&
            hal::cc1101EnterRx()) {
            ok = rf::ookRmtCapture(CAPTURE_WINDOW_MS, out);
        }
    } else if (hal::cc1101ConfigureOok(mhz) && hal::cc1101EnterRx()) {
        ok = rf::ookRmtCapture(CAPTURE_WINDOW_MS, out);
    }
    hal::cc1101Idle();
    SDManager::getInstance().remount();
    if (ok) {
        out.frequencyHz = static_cast<uint32_t>(llround(mhz * 1000000.0));
        if (captureIsFsk_) {
            // Store the modem descriptor so replay reconstructs this exact config
            // (saved as SUB2). OOK leaves the default Ook modulation -> SUB1.
            out.modulation = fsk.modulation;
            out.deviationHz = static_cast<uint32_t>(fsk.deviationHz);
            out.dataRateBaud = static_cast<uint32_t>(fsk.dataRateBaud);
            out.rxBwHz = static_cast<uint32_t>(fsk.rxBwHz);
        }
    }
    return ok;
}

bool RadioScreen::replaySignal(const rf::OokSignal& sig) {
    const double mhz = static_cast<double>(sig.frequencyHz) / 1000000.0;
    // Rebuild the radio from the signal's own modulation descriptor: an OOK signal
    // through the OOK config, an FSK signal (SUB2) through the FSK config it carries.
    const bool configured =
        sig.modulation == rf::Modulation::Ook
            ? hal::cc1101ConfigureOok(mhz)
            : hal::cc1101ConfigureFsk(mhz, cc1101ModFormatFor(sig.modulation),
                                      static_cast<double>(sig.deviationHz),
                                      static_cast<double>(sig.dataRateBaud),
                                      static_cast<double>(sig.rxBwHz));
    bool ok = false;
    if (configured && hal::cc1101EnterTx()) {
        ok = rf::ookRmtReplay(sig);
    }
    hal::cc1101Idle();
    SDManager::getInstance().remount();
    return ok;
}

void RadioScreen::startCapture() {
    state_ = MenuState::CAPTURING;
    captureStage_ = 1;  // let "Listening" paint before the blocking RX window
    needsRedraw_ = true;
}

void RadioScreen::performCapture() {
    rf::OokSignal sig;
    if (captureSignal(sig) && !sig.durationsUs.empty()) {
#ifdef ESP32
        // Operator feedback: how many edges and a sample of their widths. With no
        // transmitter these are the ambient noise-floor edges; a real remote gives
        // a longer, regular ~100-1000 us train.
        const size_t sample = sig.durationsUs.size() < 6 ? sig.durationsUs.size() : 6;
        char edgeList[64];
        int off = 0;
        for (size_t i = 0; i < sample; ++i) {
            off += snprintf(edgeList + off, sizeof(edgeList) - off, " %uus",
                            sig.durationsUs[i]);
            if (off >= static_cast<int>(sizeof(edgeList))) break;
        }
        LOG_D("RADIO", "Captured %u edges on %s; first:%s",
              static_cast<unsigned>(sig.durationsUs.size()),
              PRESETS[presetIndex_].label, edgeList);
#endif
        pendingSignal_ = sig;
        // Show the pulse-strip preview first so the operator can judge the
        // capture (real train vs ambient noise floor) before naming it.
        state_ = MenuState::CAPTURE_REVIEW;
    } else {
#ifdef ESP32
        LOG_W("RADIO", "No signal captured (RX window timed out)");
#endif
        showErrorToast("No signal captured");
        state_ = MenuState::MAIN;
    }
    captureStage_ = 0;
    needsRedraw_ = true;
}

void RadioScreen::promptForName() {
    namePopup_.setOnSubmit([this](const char* text) { saveCapturedSignal(text); });
    namePopup_.setOnCancel([this]() {
        showToast("Capture discarded");
        state_ = MenuState::MAIN;
    });
    namePopup_.show("Signal name", "capture", false, NAME_MAX_LEN);
    state_ = MenuState::NAMING;
    needsRedraw_ = true;
}

void RadioScreen::describeSignal(const rf::OokSignal& sig, char* out,
                                 size_t outSize) const {
    // Always raw (no protocol decode), so the encoding line is the modulation, the
    // edge count, and the carrier it was captured on.
    const char* mod = "OOK";
    switch (sig.modulation) {
        case rf::Modulation::Fsk2: mod = "2FSK"; break;
        case rf::Modulation::Gfsk: mod = "GFSK"; break;
        case rf::Modulation::Msk:  mod = "MSK"; break;
        case rf::Modulation::Ook:  mod = "OOK"; break;
    }
    snprintf(out, outSize, "%s %u edges  %.2f MHz", mod,
             static_cast<unsigned>(sig.durationsUs.size()),
             static_cast<double>(sig.frequencyHz) / 1000000.0);
}

void RadioScreen::saveCapturedSignal(const char* name) {
    // Sanitise: strip path separators, bound to NAME_MAX_LEN, reject empty.
    char safe[NAME_MAX_LEN + 1];
    size_t j = 0;
    for (size_t i = 0; name[i] != '\0' && j < NAME_MAX_LEN; ++i) {
        char c = name[i];
        safe[j++] = (c == '/' || c == '\\') ? '_' : c;
    }
    safe[j] = '\0';
    if (j == 0) {
        showWarningToast("Name required");
        state_ = MenuState::MAIN;
        needsRedraw_ = true;
        return;
    }

    SDManager& sd = SDManager::getInstance();
    sd.createDirectory(config::SD_SUBGHZ_PATH);

    const size_t count = pendingSignal_.durationsUs.size();
    std::vector<uint8_t> buffer(rf::ookSignalSerializedSize(count));
    const size_t written = rf::serializeOokSignal(pendingSignal_, buffer.data(),
                                                  buffer.size());
    if (written == 0) {
        showErrorToast("Serialize failed");
        state_ = MenuState::MAIN;
        needsRedraw_ = true;
        return;
    }

    char path[128];
    snprintf(path, sizeof(path), "%s/%s.sub", config::SD_SUBGHZ_PATH, safe);
    const FileResult result = sd.writeFile(path, buffer.data(), written);
    if (result.success) {
        char message[MESSAGE_BUF];
        snprintf(message, sizeof(message), "Saved %s.sub", safe);
        showSuccessToast(message);
    } else {
        showErrorToast("Save failed");
    }
    state_ = MenuState::MAIN;
    needsRedraw_ = true;
}

void RadioScreen::loadSignalList() {
    signals_.clear();
#ifdef ESP32
    File dir = SD.open(config::SD_SUBGHZ_PATH);
    if (dir && dir.isDirectory()) {
        File entry;
        while ((entry = dir.openNextFile())) {
            if (!entry.isDirectory()) {
                const char* raw = entry.name();
                const char* slash = strrchr(raw, '/');
                const char* base = slash ? slash + 1 : raw;  // basename, not path
                if (strstr(base, ".sub") != nullptr) {
                    SignalEntry item;
                    strncpy(item.name, base, sizeof(item.name) - 1);
                    item.name[sizeof(item.name) - 1] = '\0';
                    item.size = entry.size();
                    signals_.push_back(item);
                }
            }
            entry.close();
        }
        dir.close();
    }
#endif
}

void RadioScreen::loadActionSignal() {
    // Read + decode the selected signal so the detail screen can preview it. A
    // failure is non-fatal (the actions still work; replay re-reads with its own
    // guards), so we only flag it and let the draw fall back to a placeholder.
    actionSignalValid_ = false;
    if (fileList_.selectedIndex() < 0 || fileList_.selectedIndex() >= static_cast<int>(signals_.size())) {
        return;
    }
    char path[128];
    fullPath(signals_[fileList_.selectedIndex()].name, path, sizeof(path));

    SDManager& sd = SDManager::getInstance();
    const size_t size = sd.getFileSize(path);
    if (size == 0 || size > rf::subGhzSignalMaxSerializedSize()) return;

    std::vector<uint8_t> buffer(size);
    const FileResult result = sd.readFile(path, buffer.data(), buffer.size());
    if (result.success &&
        rf::deserializeOokSignal(buffer.data(), result.bytesRead, actionSignal_)) {
        actionSignalValid_ = true;
    }
}

void RadioScreen::replaySelected() {
#ifdef ESP32
    if (fileList_.selectedIndex() < 0 || fileList_.selectedIndex() >= static_cast<int>(signals_.size())) {
        state_ = MenuState::SIGNAL_LIST;
        return;
    }
    char path[128];
    fullPath(signals_[fileList_.selectedIndex()].name, path, sizeof(path));

    SDManager& sd = SDManager::getInstance();
    const size_t size = sd.getFileSize(path);
    if (size == 0 || size > rf::subGhzSignalMaxSerializedSize()) {
        showErrorToast("Bad file size");
        state_ = MenuState::SIGNAL_ACTION;
        needsRedraw_ = true;
        return;
    }
    std::vector<uint8_t> buffer(size);
    const FileResult result = sd.readFile(path, buffer.data(), buffer.size());
    rf::OokSignal sig;
    if (!result.success ||
        !rf::deserializeOokSignal(buffer.data(), result.bytesRead, sig)) {
        showErrorToast("Corrupt signal");
        state_ = MenuState::SIGNAL_ACTION;
        needsRedraw_ = true;
        return;
    }
    const bool ok = replaySignal(sig);
    if (ok) showSuccessToast("Replayed");
    else showErrorToast("Replay failed");
    state_ = MenuState::SIGNAL_ACTION;
    needsRedraw_ = true;
#endif
}

void RadioScreen::deleteSelected() {
#ifdef ESP32
    if (fileList_.selectedIndex() < 0 || fileList_.selectedIndex() >= static_cast<int>(signals_.size())) {
        state_ = MenuState::SIGNAL_LIST;
        return;
    }
    char path[128];
    fullPath(signals_[fileList_.selectedIndex()].name, path, sizeof(path));
    if (SD.remove(path)) showSuccessToast("Deleted");
    else showErrorToast("Delete failed");

    loadSignalList();
    // The model clamps the selection onto the shrunk list and keeps it on screen.
    fileList_.setItemCount(static_cast<int>(signals_.size()));
    state_ = MenuState::SIGNAL_LIST;
    needsRedraw_ = true;
#endif
}

void RadioScreen::showReplayConfirm() {
    const int sel = fileList_.selectedIndex();
    if (sel < 0 || sel >= static_cast<int>(signals_.size())) return;
    confirmDialog_.setQuestion("Transmit this signal?");
    confirmDialog_.setSeverity(ui::ConfirmDialog::Severity::Warning);
    confirmDialog_.clearDetails();
    confirmDialog_.addDetail(signals_[sel].name);
    confirmDialog_.setOnConfirm([this]() { replaySelected(); });
    confirmDialog_.setOnCancel([this]() { needsRedraw_ = true; });
    confirmDialog_.show();
}

void RadioScreen::showDeleteConfirm() {
    const int sel = fileList_.selectedIndex();
    if (sel < 0 || sel >= static_cast<int>(signals_.size())) return;
    confirmDialog_.setQuestion("Delete this signal?");
    confirmDialog_.setSeverity(ui::ConfirmDialog::Severity::Destructive);
    confirmDialog_.clearDetails();
    confirmDialog_.addDetail(signals_[sel].name);
    confirmDialog_.setOnConfirm([this]() { deleteSelected(); });
    confirmDialog_.setOnCancel([this]() { needsRedraw_ = true; });
    confirmDialog_.show();
}

void RadioScreen::showJamConfirm() {
    char modeLine[40];
    snprintf(modeLine, sizeof(modeLine), "%s @ %s",
             (jamModeSel_ == 0) ? "Carrier (CW)" : "Noise", PRESETS[presetIndex_].label);
    confirmDialog_.setQuestion("Transmit a JAM signal?");
    confirmDialog_.setSeverity(ui::ConfirmDialog::Severity::Warning);
    confirmDialog_.clearDetails();
    confirmDialog_.addDetail("Illegal on live bands.");
    confirmDialog_.addDetail("Authorized tests only.");
    confirmDialog_.addDetail(modeLine);
    confirmDialog_.setOnConfirm([this]() {
        if (jamArm()) {
            state_ = MenuState::JAM_ACTIVE;
        } else {
            showErrorToast("Radio arm failed");
            state_ = MenuState::MAIN;
        }
        needsRedraw_ = true;
    });
    confirmDialog_.setOnCancel([this]() {
        state_ = MenuState::JAM_SELECT;  // back to mode select, as the old cancel did
        needsRedraw_ = true;
    });
    confirmDialog_.show();
}

// --- NRF24 2.4 GHz analyzer (borrowed bus; remount on exit) ------------------

// The analyzer's channel array and the NRF24 band must agree, or the sweep would
// index past the tally (or leave channels unswept).
static_assert(rf::SPECTRUM_CHANNELS == hal::NRF24_CHANNEL_COUNT,
              "spectrum channel count must match the NRF24 band");

void RadioScreen::startNrfScan() {
    spectrumScan_.reset();
    scanChannel_ = 0;
    scanActive_ = hal::nrf24BeginRxScan();
    if (scanActive_) {
        state_ = MenuState::NRF_SCAN;
    } else {
        showErrorToast("NRF24 unavailable");
        state_ = MenuState::RADIO_SELECT;
    }
    needsRedraw_ = true;
}

void RadioScreen::stopNrfScan() {
    hal::nrf24Idle();
    SDManager::getInstance().remount();
    scanActive_ = false;
}

void RadioScreen::stepNrfScan() {
    for (uint8_t n = 0; n < NRF_CHANNELS_PER_UPDATE; ++n) {
        hal::nrf24SetChannel(scanChannel_);
        if (hal::nrf24SampleRpd(NRF_DWELL_US)) {
            spectrumScan_.hits[scanChannel_]++;
        }
        if (scanChannel_ >= hal::NRF24_MAX_CHANNEL) {
            scanChannel_ = 0;
            if (spectrumScan_.sweeps >= NRF_MAX_SWEEPS) spectrumScan_.reset();
            spectrumScan_.sweeps++;  // one full 0..125 sweep completed
        } else {
            scanChannel_++;
        }
    }
    needsRedraw_ = true;
}

// --- CC1101 RSSI band-sweep (slice-0019): borrowed bus; remount on exit ------

void RadioScreen::startBandSweep() {
    bandSweep_.reset();
    sweepBand_ = 0;
    sweepActive_ = true;
    state_ = MenuState::BAND_SWEEP;
    needsRedraw_ = true;
}

void RadioScreen::stopBandSweep() {
#ifdef ESP32
    hal::cc1101Idle();
    SDManager::getInstance().remount();
#endif
    sweepActive_ = false;
}

void RadioScreen::stepBandSweep() {
#ifdef ESP32
    // Retune to the next band and read RSSI. cc1101ConfigureOok() starts with SRES,
    // so it re-tunes cleanly from the previous band with no explicit idle between;
    // the radio stays owned across bands (remount happens only on exit).
    const double mhz = PRESETS[sweepBand_].mhz;
    if (hal::cc1101ConfigureOok(mhz) && hal::cc1101EnterRx()) {
        delayMicroseconds(RSSI_SETTLE_US);
        const int16_t dbm = hal::cc1101ReadRssiDbm();
        if (dbm != INT16_MIN) bandSweep_.observe(sweepBand_, dbm);
    }
    sweepBand_ = static_cast<uint8_t>((sweepBand_ + 1) % PRESET_COUNT);
    needsRedraw_ = true;
#endif
}

// --- CC1101 jammer (slice-0017): borrowed bus; remount on exit ---------------

bool RadioScreen::jamArm() {
    jamEmitting_ = false;
#ifdef ESP32
    // Arm into TX on the selected preset; with GDO0 low the PA emits nothing until
    // a burst drives it, so the hold gates emission, not the radio state.
    if (hal::cc1101ConfigureOok(currentFreqMHz()) && hal::cc1101EnterTx()) {
        jamArmed_ = true;
        return true;
    }
    hal::cc1101Idle();
    SDManager::getInstance().remount();
#endif
    return false;
}

void RadioScreen::jamDisarm() {
    jamEmitting_ = false;
    jamArmed_ = false;
#ifdef ESP32
    hal::cc1101Idle();
    SDManager::getInstance().remount();
#endif
}

void RadioScreen::stepJam() {
#ifdef ESP32
    const bool held = InputManager::getInstance().isKeyDownNow(JAM_HOLD_KEY);
    if (held) {
        const rf::JamMode mode = (jamModeSel_ == 0) ? rf::JamMode::CarrierWave
                                                    : rf::JamMode::ModulatedNoise;
        rf::ookJamBurst(mode, JAM_CHUNK_MS);  // one burst, then GDO0 is released
    }
    if (held != jamEmitting_) {
        jamEmitting_ = held;
        needsRedraw_ = true;  // flip the live indicator only on a change
    }
#endif
}

// --- Frame update ------------------------------------------------------------

void RadioScreen::update() {
    if (!available_ || namePopup_.isVisible()) return;
    if (state_ == MenuState::CAPTURING) {
        if (captureStage_ < 2) {
            captureStage_++;  // give render a frame to show "Listening"
            needsRedraw_ = true;
        } else if (captureStage_ == 2) {
            captureStage_ = 3;
            performCapture();
        }
    } else if (state_ == MenuState::NRF_SCAN && scanActive_) {
        stepNrfScan();
    } else if (state_ == MenuState::BAND_SWEEP && sweepActive_) {
        stepBandSweep();
    } else if (state_ == MenuState::JAM_ACTIVE && jamArmed_) {
        stepJam();
    }
}

// --- Input -------------------------------------------------------------------

bool RadioScreen::handleInput(char key) {
    needsRedraw_ = true;

    if (namePopup_.isVisible()) {
        namePopup_.handleInput(key);  // its callbacks move state_
        return true;
    }

    // The confirm overlay, when up, owns all input (ADR-0085).
    if (confirmDialog_.isVisible()) {
        confirmDialog_.handleInput(key);
        return true;
    }

    if (key == 0x1B) key = '`';  // ESC is an alias for Back/Cancel

    if (!available_) {
        if (key == '`' || key == '\n' || key == '\r') shouldExit_ = true;
        return true;
    }

    // Footer interaction (space focus, ;/. cycle, Enter dispatch). When the footer
    // is unfocused this returns false and the state keys below run as list nav.
    char footerAction = 0;
    if (footerHints_.handleInputWithDispatch(key, footerAction)) {
        if (footerAction == 0) return true;  // focus toggle / footer navigation
        key = footerAction;                  // run the chosen action through the switch
    }

    int unusedScroll = 0;
    switch (state_) {
        case MenuState::RADIO_SELECT: {
            // The Cap CC1101 & NFC has no NRF24 -- only the legacy multi-radio
            // cap's "NRF24 2.4 GHz" entry is reachable.
            const bool hasNrf24 =
                hal::resolvedExpansionCap() == hal::ExpansionCap::MultiRadio;
            const int itemCount = hasNrf24 ? 2 : 1;
            if (listNav(key, radioSelection_, itemCount, unusedScroll, itemCount)) return true;
            if (key == '\n' || key == '\r') {
                if (radioSelection_ == 0) {
                    mainList_.setItemCount(0);  // start at the top of the console menu
                    state_ = MenuState::MAIN;  // CC1101 Sub-GHz console
                } else if (hasNrf24) {
                    startNrfScan();  // NRF24 2.4 GHz analyzer
                }
            } else if (key == '`') {
                shouldExit_ = true;
            }
            return true;
        }

        case MenuState::MAIN:
            if (modelNav(key, mainList_, MAIN_ITEM_COUNT)) {
                return true;
            }
            if (key == '\n' || key == '\r') {
                switch (mainList_.selectedIndex()) {
                    case MAIN_CAPTURE:
                        captureIsFsk_ = false;
                        startCapture();
                        break;
                    case MAIN_FSK_CAPTURE:
                        fskList_.setItemCount(0);  // start at the top of the preset list
                        state_ = MenuState::FSK_SELECT;
                        break;
                    case MAIN_BAND_SWEEP:
                        startBandSweep();
                        break;
                    case MAIN_SAVED:
                        loadSignalList();
                        fileList_.setItemCount(static_cast<int>(signals_.size()));
                        fileList_.setSelectedIndex(0);  // start at the top of the saved list
                        state_ = MenuState::SIGNAL_LIST;
                        break;
                    case MAIN_FREQUENCY:
                        state_ = MenuState::FREQ_SELECT;
                        break;
                    case MAIN_JAM:
                        jamModeSel_ = 0;
                        state_ = MenuState::JAM_SELECT;
                        break;
                }
            } else if (key == '`') {
                state_ = MenuState::RADIO_SELECT;  // back to the radio root
            }
            return true;

        case MenuState::NRF_SCAN:
            if (key == '`') {
                stopNrfScan();
                state_ = MenuState::RADIO_SELECT;
            }
            return true;

        case MenuState::BAND_SWEEP:
            if (key == '`') {
                stopBandSweep();
                state_ = MenuState::MAIN;  // back to the CC1101 console
            }
            return true;

        case MenuState::SIGNAL_LIST:
            if (modelNav(key, fileList_, static_cast<int>(signals_.size()))) {
                return true;
            }
            if ((key == '\n' || key == '\r') && !signals_.empty()) {
                actionSelection_ = 0;
                loadActionSignal();
                state_ = MenuState::SIGNAL_ACTION;
            } else if (key == '`') {
                state_ = MenuState::MAIN;
            }
            return true;

        case MenuState::SIGNAL_ACTION:
            if (listNav(key, actionSelection_, 2, unusedScroll, 2)) return true;
            if (key == '\n' || key == '\r') {
                if (actionSelection_ == 0) showReplayConfirm();
                else showDeleteConfirm();
            } else if (key == '`') {
                state_ = MenuState::SIGNAL_LIST;
            }
            return true;

        case MenuState::FREQ_SELECT:
            if (listNav(key, presetIndex_, PRESET_COUNT, unusedScroll, PRESET_COUNT)) {
                return true;
            }
            if (key == '\n' || key == '\r' || key == '`') state_ = MenuState::MAIN;
            return true;

        case MenuState::FSK_SELECT:
            if (modelNav(key, fskList_, FSK_PRESET_COUNT)) {
                return true;
            }
            if (key == '\n' || key == '\r') {
                captureIsFsk_ = true;
                startCapture();  // capture uses the selected FSK preset
            } else if (key == '`') {
                state_ = MenuState::MAIN;
            }
            return true;

        case MenuState::JAM_SELECT:
            if (listNav(key, jamModeSel_, 2, unusedScroll, 2)) return true;
            if (key == '\n' || key == '\r') showJamConfirm();
            else if (key == '`') state_ = MenuState::MAIN;
            return true;

        case MenuState::JAM_ACTIVE:
            // Hold-to-jam is polled in stepJam(); here we only catch the exit. Any
            // other key (the SPACE hold included) is ignored.
            if (key == '`') {
                jamDisarm();
                state_ = MenuState::MAIN;
            }
            return true;

        case MenuState::CAPTURE_REVIEW:
            if (key == '\n' || key == '\r' || key == 's' || key == 'S') {
                promptForName();
            } else if (key == '`') {
                showToast("Capture discarded");
                state_ = MenuState::MAIN;
            }
            return true;

        case MenuState::CAPTURING:
        case MenuState::NAMING:
            return true;  // blocking / popup-owned
    }
    return true;
}

// --- Render ------------------------------------------------------------------

void RadioScreen::render(Canvas& canvas) {
    if (!visible_) return;

#ifdef ESP32
    if (!needsRedraw_) return;
    needsRedraw_ = false;

    if (state_ != lastHintState_) {
        updateFooterHints();
        lastHintState_ = state_;
    }

    canvas.fillScreen(theme::BG_PRIMARY());
    ui::StatusBar::render(canvas, "RADIO", nullptr, theme::BG_SECONDARY(),
                          theme::TEXT_PRIMARY());

    if (!available_) {
        drawUnavailable(canvas);
        footerHints_.render(canvas);
        return;
    }

    switch (state_) {
        case MenuState::RADIO_SELECT: drawRadioSelect(canvas); break;
        case MenuState::NRF_SCAN:     drawNrfScan(canvas); break;
        case MenuState::BAND_SWEEP:   drawBandSweep(canvas); break;
        case MenuState::MAIN:
        case MenuState::NAMING:      drawMain(canvas); break;
        case MenuState::CAPTURING:   drawCapturing(canvas); break;
        case MenuState::CAPTURE_REVIEW: drawCaptureReview(canvas); break;
        case MenuState::SIGNAL_LIST: drawSignalList(canvas); break;
        case MenuState::SIGNAL_ACTION: drawSignalAction(canvas); break;
        case MenuState::FREQ_SELECT:  drawFreqSelect(canvas); break;
        case MenuState::FSK_SELECT:   drawFskSelect(canvas); break;
        case MenuState::JAM_SELECT:
        case MenuState::JAM_ACTIVE:   drawJam(canvas); break;
    }

    footerHints_.render(canvas);
    if (namePopup_.isVisible()) namePopup_.render(canvas);
    confirmDialog_.render(canvas);  // confirm overlay floats above everything (ADR-0085)
#else
    (void)canvas;
#endif
}

void RadioScreen::drawUnavailable(Canvas& canvas) {
    int16_t x = theme::PADDING_MD;
    int16_t y = HEADER_HEIGHT + 6;
    canvas.setTextSize(1);
    canvas.setTextColor(theme::WARNING());
    canvas.setCursor(x, y);
    canvas.print("Radio cap unavailable");
    y += LINE_HEIGHT + 2;

    const hal::ExpansionCap cap = hal::resolvedExpansionCap();
    canvas.setTextColor(theme::TEXT_SECONDARY());
    canvas.setCursor(x, y);
    if (cap == hal::ExpansionCap::None) {
        canvas.print("No radio cap resolved");
    } else {
        canvas.print("SD bus not owned (launcher)");
    }
    y += LINE_HEIGHT;
    canvas.setTextColor(theme::TEXT_DISABLED());
    canvas.setCursor(x, y);
    if (cap == hal::ExpansionCap::Cc1101Nfc) {
        canvas.printf("CC1101 VER 0x%02X  (NFC present, no driver)",
                      hal::lastCapProbe().cc1101NfcVersion);
    } else {
        canvas.printf("CC1101 VER 0x%02X  NRF24 %s", hal::lastCapProbe().cc1101Version,
                      hal::lastCapProbe().nrf24Present ? "OK" : "--");
    }
}

void RadioScreen::drawRadioSelect(Canvas& canvas) {
    int16_t x = theme::PADDING_MD;
    int16_t y = HEADER_HEIGHT + 6;
    canvas.setTextSize(1);
    canvas.setTextColor(theme::ACCENT());
    canvas.setCursor(x, y);
    const bool hasNrf24 = hal::resolvedExpansionCap() == hal::ExpansionCap::MultiRadio;
    canvas.print(hasNrf24 ? "Multi-Radio cap" : "CC1101 + NFC cap");
    y += LINE_HEIGHT + 2;

    const char* items[2] = {"CC1101 Sub-GHz", "NRF24 2.4 GHz"};
    const int itemCount = hasNrf24 ? 2 : 1;
    for (int i = 0; i < itemCount; ++i) {
        if (i == radioSelection_) {
            canvas.fillRect(0, y - 2, canvas.width(), LINE_HEIGHT, theme::BG_SELECTED());
            canvas.setTextColor(theme::TEXT_PRIMARY());
        } else {
            canvas.setTextColor(theme::TEXT_SECONDARY());
        }
        canvas.setCursor(x, y);
        canvas.print(items[i]);
        y += LINE_HEIGHT;
    }
}

void RadioScreen::drawNrfScan(Canvas& canvas) {
    int16_t x = theme::PADDING_MD;
    int16_t y = HEADER_HEIGHT + 4;
    canvas.setTextSize(1);
    canvas.setTextColor(theme::ACCENT());
    canvas.setCursor(x, y);
    canvas.printf("NRF24 2.4GHz  sweeps %u",
                  static_cast<unsigned>(spectrumScan_.sweeps));
    y += LINE_HEIGHT;

    // Occupancy bar band: one column per plot pixel, each bar the channel band's
    // max occupancy over the sweep window (spectrumColumns()).
    const int16_t plotX = x;
    const int16_t plotW = static_cast<int16_t>(canvas.width() - 2 * theme::PADDING_MD);
    const int16_t plotTop = y + 2;
    constexpr int16_t PLOT_H = 56;
    const int16_t baseline = plotTop + PLOT_H;
    canvas.drawRect(plotX, plotTop, plotW, PLOT_H, theme::TEXT_SECONDARY());

    uint8_t cols[240];
    int width = plotW - 2;
    if (width > static_cast<int>(sizeof(cols))) width = static_cast<int>(sizeof(cols));
    if (width > 0 &&
        rf::spectrumColumns(spectrumScan_, cols, static_cast<size_t>(width))) {
        const int16_t innerH = PLOT_H - 2;
        for (int c = 0; c < width; ++c) {
            const int barH = cols[c] * innerH / rf::SPECTRUM_FULL;
            if (barH > 0) {
                canvas.fillRect(plotX + 1 + c, baseline - 1 - barH, 1, barH,
                                theme::SUCCESS());
            }
        }
    } else {
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.setCursor(plotX + 4, plotTop + PLOT_H / 2 - 4);
        canvas.print("Sampling...");
    }

    // Band scale and the honest RPD limitation (occupancy, not signal strength).
    int16_t sy = baseline + 3;
    canvas.setTextColor(theme::TEXT_DISABLED());
    canvas.setCursor(plotX, sy);
    canvas.print("2400");
    canvas.setCursor(static_cast<int16_t>(plotX + plotW - 48), sy);
    canvas.print("2525 MHz");
    sy += LINE_HEIGHT - 2;
    canvas.setCursor(plotX, sy);
    canvas.print("occupancy > -64 dBm");
}

void RadioScreen::drawBandSweep(Canvas& canvas) {
    int16_t x = theme::PADDING_MD;
    int16_t y = HEADER_HEIGHT + 4;
    canvas.setTextSize(1);
    canvas.setTextColor(theme::ACCENT());
    canvas.setCursor(x, y);
    canvas.print("CC1101 RSSI sweep");
    y += LINE_HEIGHT;
    canvas.setTextColor(theme::TEXT_DISABLED());
    canvas.setCursor(x, y);
    canvas.print("Hold the remote's button");
    y += LINE_HEIGHT - 2;

    const int strongest = rf::bandSweepStrongest(bandSweep_);

    const int16_t plotX = x;
    const int16_t plotW = static_cast<int16_t>(canvas.width() - 2 * theme::PADDING_MD);
    const int16_t plotTop = y + 2;
    constexpr int16_t PLOT_H = 50;
    const int16_t baseline = plotTop + PLOT_H;
    const int16_t colW = plotW / PRESET_COUNT;
    constexpr int16_t BAR_INSET = 7;  // gap each side of a bar within its column

    canvas.fillRect(plotX, baseline, plotW, 1, theme::TEXT_DISABLED());  // baseline

    for (int b = 0; b < PRESET_COUNT; ++b) {
        const int16_t colX = static_cast<int16_t>(plotX + b * colW);
        const bool isStrongest = (b == strongest);
        const int16_t dbm = bandSweep_.peakDbm[b];

        // Bar height from the peak dBm, clamped to the display window. An unsampled
        // band (BAND_RSSI_NONE) draws no bar.
        int16_t barH = 0;
        if (dbm != rf::BAND_RSSI_NONE) {
            int16_t c = dbm;
            if (c < SWEEP_FLOOR_DBM) c = SWEEP_FLOOR_DBM;
            if (c > SWEEP_CEIL_DBM) c = SWEEP_CEIL_DBM;
            barH = static_cast<int16_t>((c - SWEEP_FLOOR_DBM) * PLOT_H /
                                        (SWEEP_CEIL_DBM - SWEEP_FLOOR_DBM));
        }

        const uint16_t accent = isStrongest ? theme::SUCCESS() : theme::TEXT_SECONDARY();
        if (barH > 0) {
            canvas.fillRect(static_cast<int16_t>(colX + BAR_INSET),
                            static_cast<int16_t>(baseline - barH),
                            static_cast<int16_t>(colW - 2 * BAR_INSET), barH, accent);
        }

        // Band (MHz, integer) and the peak dBm (or "--") beneath each bar.
        int16_t ly = baseline + 3;
        canvas.setTextColor(accent);
        canvas.setCursor(static_cast<int16_t>(colX + 2), ly);
        canvas.printf("%d", static_cast<int>(PRESETS[b].mhz));
        ly += LINE_HEIGHT - 2;
        canvas.setTextColor(theme::TEXT_DISABLED());
        canvas.setCursor(static_cast<int16_t>(colX + 2), ly);
        if (dbm == rf::BAND_RSSI_NONE) canvas.print("--");
        else canvas.printf("%ddBm", static_cast<int>(dbm));
    }
}

void RadioScreen::drawMain(Canvas& canvas) {
    int16_t x = theme::PADDING_MD;
    int16_t y = HEADER_HEIGHT + 6;
    canvas.setTextSize(1);
    canvas.setTextColor(theme::ACCENT());
    canvas.setCursor(x, y);
    canvas.printf("CC1101  %s", PRESETS[presetIndex_].label);
    y += LINE_HEIGHT + 2;

    // The shared component derives the visible-row count from the list rect, keeps the selection
    // on screen, and draws the unified thumb; this callback paints one menu row. The render rect
    // is sized to VISIBLE_ROWS so the on-screen row count is unchanged.
    mainList_.setItemCount(MAIN_ITEM_COUNT);
    ScrollableList::render(canvas, mainList_, 0, y, canvas.width(), VISIBLE_ROWS * LINE_HEIGHT,
        LINE_HEIGHT, [x](Canvas& c, int i, int16_t rowY, bool /*selected*/) {
            // Band drawn by the component; text is content-coloured (slice-0063). The +2 centres
            // the glyph in the LINE_HEIGHT band (the band used to sit at rowY-2, so text at rowY
            // looked centred; the component draws it at the row rect, so the offset moves to text).
            c.setTextColor(theme::TEXT_PRIMARY());
            c.setCursor(x, rowY + theme::LIST_ROW_TEXT_DY);
            c.print(MAIN_ITEMS[i]);
        });
}

void RadioScreen::drawCapturing(Canvas& canvas) {
    int16_t x = theme::PADDING_MD;
    int16_t y = HEADER_HEIGHT + 10;
    canvas.setTextSize(1);
    canvas.setTextColor(theme::SUCCESS());
    canvas.setCursor(x, y);
    canvas.printf("Listening  %s", captureIsFsk_ ? FSK_PRESETS[fskList_.selectedIndex()].label
                                                 : PRESETS[presetIndex_].label);
    y += LINE_HEIGHT + 2;
    canvas.setTextColor(theme::TEXT_SECONDARY());
    canvas.setCursor(x, y);
    canvas.print("Trigger the remote now...");
    y += LINE_HEIGHT;
    canvas.setCursor(x, y);
    canvas.printf("Window %lus",
                  static_cast<unsigned long>(CAPTURE_WINDOW_MS / 1000));
}

void RadioScreen::drawEncodingAndStrip(Canvas& canvas, const rf::OokSignal& sig,
                                       int16_t x, int16_t y, int16_t w) {
    constexpr int16_t PREVIEW_STRIP_H = 20;

    char summary[MESSAGE_BUF];
    describeSignal(sig, summary, sizeof(summary));
    canvas.setTextSize(1);
    // OOK stays raw (no protocol decode), so its summary reads as the dimmed
    // fallback encoding — same convention as a RAW IR code.
    canvas.setTextColor(theme::TEXT_SECONDARY());
    canvas.setCursor(x, y);
    canvas.printf("%.30s", summary);

    if (!sig.durationsUs.empty()) {
        ui::renderPulseStrip(canvas, sig.durationsUs.data(), sig.durationsUs.size(),
                             sig.firstLevelHigh, x, y + 12, w, PREVIEW_STRIP_H);
    }
}

void RadioScreen::drawCaptureReview(Canvas& canvas) {
    int16_t x = theme::PADDING_MD;
    int16_t y = HEADER_HEIGHT + 6;
    canvas.setTextSize(1);
    canvas.setTextColor(theme::SUCCESS());
    canvas.setCursor(x, y);
    canvas.print("Captured - review");
    y += LINE_HEIGHT + 2;
    drawEncodingAndStrip(canvas, pendingSignal_, x, y,
                         static_cast<int16_t>(canvas.width() - 2 * theme::PADDING_MD));
}

void RadioScreen::drawSignalList(Canvas& canvas) {
    int16_t x = theme::PADDING_MD;
    int16_t y = HEADER_HEIGHT + 4;
    canvas.setTextSize(1);
    if (signals_.empty()) {
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.setCursor(x, y);
        canvas.print("No saved signals");
        return;
    }
    fileList_.setItemCount(static_cast<int>(signals_.size()));
    ScrollableList::render(canvas, fileList_, 0, y, canvas.width(), VISIBLE_ROWS * LINE_HEIGHT,
        LINE_HEIGHT, [this, x](Canvas& c, int i, int16_t rowY, bool /*selected*/) {
            // Band drawn by the component; text is content-coloured (slice-0063). +2 centres the
            // glyph in the band (was rowY-2 band + rowY text; now row-rect band + nudged text).
            c.setTextColor(theme::TEXT_PRIMARY());
            c.setCursor(x, rowY + theme::LIST_ROW_TEXT_DY);
            c.printf("%.26s", signals_[i].name);
        });
}

void RadioScreen::drawSignalAction(Canvas& canvas) {
    int16_t x = theme::PADDING_MD;
    int16_t y = HEADER_HEIGHT + 6;
    canvas.setTextSize(1);
    canvas.setTextColor(theme::ACCENT());
    canvas.setCursor(x, y);
    canvas.printf("%.26s", signals_[fileList_.selectedIndex()].name);
    y += LINE_HEIGHT + 2;

    const char* items[2] = {"Replay", "Delete"};
    for (int i = 0; i < 2; ++i) {
        if (i == actionSelection_) {
            canvas.fillRect(0, y - 2, canvas.width(), LINE_HEIGHT, theme::BG_SELECTED());
            canvas.setTextColor(theme::TEXT_PRIMARY());
        } else {
            canvas.setTextColor(i == 1 ? theme::WARNING() : theme::TEXT_SECONDARY());
        }
        canvas.setCursor(x, y);
        canvas.print(items[i]);
        y += LINE_HEIGHT;
    }

    // Encoding + preview of the selected signal, below the actions.
    if (actionSignalValid_) {
        drawEncodingAndStrip(canvas, actionSignal_, x, y + 2,
                             static_cast<int16_t>(canvas.width() - 2 * theme::PADDING_MD));
    } else {
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.setCursor(x, y + 2);
        canvas.print("Encoding unavailable");
    }
}

void RadioScreen::drawJam(Canvas& canvas) {
    int16_t x = theme::PADDING_MD;
    int16_t y = HEADER_HEIGHT + 6;
    canvas.setTextSize(1);
    canvas.setTextColor(theme::ACCENT());
    canvas.setCursor(x, y);
    canvas.printf("Jammer  %s", PRESETS[presetIndex_].label);
    y += LINE_HEIGHT + 2;

    if (state_ == MenuState::JAM_SELECT) {
        const char* modes[2] = {"Carrier (CW)", "Noise (modulated)"};
        for (int i = 0; i < 2; ++i) {
            if (i == jamModeSel_) {
                canvas.fillRect(0, y - 2, canvas.width(), LINE_HEIGHT, theme::BG_SELECTED());
                canvas.setTextColor(theme::TEXT_PRIMARY());
            } else {
                canvas.setTextColor(theme::TEXT_SECONDARY());
            }
            canvas.setCursor(x, y);
            canvas.print(modes[i]);
            y += LINE_HEIGHT;
        }
        return;
    }

    const char* modeName = (jamModeSel_ == 0) ? "Carrier (CW)" : "Noise";

    // JAM_ACTIVE
    if (jamEmitting_) {
        canvas.setTextColor(theme::ACCENT());
        canvas.setCursor(x, y);
        canvas.print(">> JAMMING <<");
    } else {
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.setCursor(x, y);
        canvas.print("Armed");
    }
    y += LINE_HEIGHT + 2;
    canvas.setTextColor(theme::TEXT_PRIMARY());
    canvas.setCursor(x, y);
    canvas.printf("%s @ %s", modeName, PRESETS[presetIndex_].label);
    y += LINE_HEIGHT;
    canvas.setTextColor(theme::TEXT_DISABLED());
    canvas.setCursor(x, y);
    canvas.print("Hold SPACE = jam");
    y += LINE_HEIGHT;
    canvas.setCursor(x, y);
    canvas.print("ESC = stop");
}

void RadioScreen::drawFreqSelect(Canvas& canvas) {
    int16_t x = theme::PADDING_MD;
    int16_t y = HEADER_HEIGHT + 6;
    canvas.setTextSize(1);
    canvas.setTextColor(theme::TEXT_SECONDARY());
    canvas.setCursor(x, y);
    canvas.print("Frequency preset");
    y += LINE_HEIGHT + 2;
    for (int i = 0; i < PRESET_COUNT; ++i) {
        if (i == presetIndex_) {
            canvas.fillRect(0, y - 2, canvas.width(), LINE_HEIGHT, theme::BG_SELECTED());
            canvas.setTextColor(theme::TEXT_PRIMARY());
        } else {
            canvas.setTextColor(theme::TEXT_SECONDARY());
        }
        canvas.setCursor(x, y);
        canvas.print(PRESETS[i].label);
        y += LINE_HEIGHT;
    }
}

void RadioScreen::drawFskSelect(Canvas& canvas) {
    int16_t x = theme::PADDING_MD;
    int16_t y = HEADER_HEIGHT + 6;
    canvas.setTextSize(1);
    canvas.setTextColor(theme::ACCENT());
    canvas.setCursor(x, y);
    canvas.print("FSK modem preset");
    y += LINE_HEIGHT + 2;

    // The shared component derives the visible-row count from the list rect, keeps the selection
    // on screen, and draws the unified thumb; this callback paints one preset row.
    fskList_.setItemCount(FSK_PRESET_COUNT);
    ScrollableList::render(canvas, fskList_, 0, y, canvas.width(), VISIBLE_ROWS * LINE_HEIGHT,
        LINE_HEIGHT, [x](Canvas& c, int i, int16_t rowY, bool /*selected*/) {
            // Band drawn by the component; text is content-coloured (slice-0063). +2 centres the
            // glyph in the band (was rowY-2 band + rowY text; now row-rect band + nudged text).
            c.setTextColor(theme::TEXT_PRIMARY());
            c.setCursor(x, rowY + theme::LIST_ROW_TEXT_DY);
            c.print(FSK_PRESETS[i].label);
        });
}

} // namespace adversary
