# CLAUDE.md - The Adversary Development Guidelines

> This document serves as the primary reference for AI-assisted development on The Adversary project. Keep this document updated as the project evolves.

---

## 🎯 Project Identity

**Name**: The Adversary  
**Type**: Red-team pentesting firmware (WiFi, BLE, RFID, Sub-GHz / 2.4 GHz, IR, HID)  
**Targets**: M5Stack Cardputer (ESP32-S3), M5StickC Plus2 (ESP32-PICO-D4)  
**Framework**: PlatformIO with Arduino framework  
**Language**: C++ (C++17 standard)

---

## 📁 Project Structure

```
/adversary/
├── src/                    # Source code
│   ├── main.cpp           # Entry point
│   ├── config/            # Configuration headers
│   ├── core/              # Core system (state, events, tasks)
│   ├── hal/               # Hardware Abstraction Layer
│   ├── modules/           # Feature modules (scanner, attack, etc.)
│   ├── ui/                # User interface (screens, components)
│   └── utils/             # Utility functions
├── test/                  # Unit tests
│   └── mocks/            # Mock objects for testing
├── lib/                   # External libraries
├── data/                  # SPIFFS data files
├── platformio.ini         # Build configuration
├── adr/                   # Architecture decision records
├── slices/                # Feature slice specs
└── CLAUDE.md             # This file
```

---

## 🏛️ Architecture Principles

### 1. Hardware Abstraction Layer (HAL)
All hardware interactions go through abstraction interfaces:

```cpp
// Example: Display HAL
class IDisplay {
public:
    virtual void init() = 0;
    virtual void clear() = 0;
    virtual void drawText(int x, int y, const char* text) = 0;
    virtual void drawRect(int x, int y, int w, int h, uint16_t color) = 0;
    virtual void update() = 0;
    virtual ~IDisplay() = default;
};

// Platform-specific implementations
class CardputerDisplay : public IDisplay { /* ... */ };
class M5StickDisplay : public IDisplay { /* ... */ };
```

### 2. Module Pattern
Each feature is a self-contained module:

```cpp
// Module interface
class IModule {
public:
    virtual const char* getName() const = 0;
    virtual void init() = 0;
    virtual void start() = 0;
    virtual void stop() = 0;
    virtual void update() = 0;  // Called each loop iteration
    virtual bool isActive() const = 0;
    virtual ~IModule() = default;
};
```

### 3. Event-Driven Communication
Modules communicate through an event bus for decoupled architecture:

```cpp
// Event types defined in src/core/event_types.h
// Categories: WiFi, Attacks, Handshake, AP, WPS, Sniffer, BLE, RFID, 
//             Wardriving, System, UI, IR

// Subscribing to events (in screen/handler)
#include "core/event_bus.h"

void MyScreen::init() {
    handlerId_ = EventBus::getInstance().subscribe(
        EventType::HANDSHAKE_CAPTURED,
        [this](const EventData& evt) {
            // Access typed payload
            const char* ssid = evt.payload.handshake.ssid;
            showNotification("Handshake: %s", ssid);
        }
    );
}

void MyScreen::deinit() {
    EventBus::getInstance().unsubscribe(handlerId_);
}

// Publishing events (in module)
EventData event(EventType::CREDENTIAL_CAPTURED);
strncpy(event.payload.credential.ssid, ssid, 32);
strncpy(event.payload.credential.username, user, 63);
EventBus::getInstance().publish(event);

// ISR-safe queuing (for WiFi/BLE callbacks)
EventBus::getInstance().queue(event);  // Processed in main loop
```

**Key Files:**
- `src/core/event_types.h` - Event enum (45+ types)
- `src/core/event_data.h` - Typed payload structs
- `src/core/event_bus.h/.cpp` - Singleton with subscribe/publish/queue

**Currently Emitting Events:**
- `HANDSHAKE_CAPTURED` - From `handshake_capture.cpp`
- `CREDENTIAL_CAPTURED` - From `evil_twin.cpp`, `karma_ap.cpp`
- `WIFI_SCAN_COMPLETED` - From `wifi_scanner.cpp`
- `ATTACK_STATE_CHANGED` - From `deauth.cpp`

### 4. State Machine
Central state management controls application flow:

```cpp
enum class AppState {
    BOOT,
    SPLASH,
    IDLE,
    SCANNING,
    SNIFFING,
    ATTACKING,
    CAPTURING,
    AP_RUNNING,
    ERROR,
    SHUTDOWN
};
```

### 5. Heap frugality and anti-fragmentation (design-time invariant)

The Cardputer (StampS3) and M5StickC Plus2 have **no PSRAM** and a shared ~205 KB SRAM
budget that drops to a ~43 KB largest-contiguous ceiling the moment any WiFi screen has
been entered this boot (Common Pitfalls -> Memory, WiFi stack init floor, measured
2026-12-01). Every new feature is designed against that ceiling from the start; retrofitting
frugality after the fact is how slices 0216/0222/0223/0225/0226/0227 ended up in v0.13.1.
This governs **design**, not just implementation: an ADR or slice that does not account
for its heap footprint and its fragmentation posture is incomplete.

**Required at design time** for any feature touching the heap at non-trivial size (buffers
>= ~1 KB, dynamic containers, TLS, captive-portal pages, scanner result stores, protocol
state tables):

1. **State the footprint.** Give a measured or reasoned byte figure for steady state and
   peak: "~N KB resident while active; peak ~M KB during <phase>." No figure = not
   designed. Measure with a probe if the answer is uncertain.
2. **State the contiguous ask.** If anything the feature does needs a contiguous slab
   > ~8 KB (TLS session, canvas purge/restore, protocol buffer), say so explicitly and
   say when it allocates relative to WiFi init: pre-init (while the ~102 KB floor still
   holds) or post-init (under the ~43 KB ceiling). The design is incomplete if the answer
   is "post-init" and the ask is > ~40 KB.
3. **Prefer stack + fixed buffers over heap** for fixed-size, bounded-life data. A
   stack-local `char buf[N]` fragments nothing.
4. **Lazy, not eager.** Allocate on first use, release on last. Singletons that keep
   module state alive across screen exits are the default anti-pattern: a module should
   release its heap when its screen deactivates unless a measured reason pins it. The
   Meyers-singleton + `shrink_to_fit()` / explicit deinit pair is the house pattern
   (slices 0223/0225/0226/0227 are the worked examples).
5. **Bounded containers, measured widths.** `std::vector`/`String` with no cap is a latent
   fragmenter. Size containers to a measured worst case; prefer `reserve()` at
   construction over growth-doubling churn; `shrink_to_fit()` at the quiet moment.
   Char-array buffers sized to the protocol's max (SSID 33, DNS label 64, URL path ~128)
   beat `String` for anything in a hot path or an upload path.
6. **No speculative pools.** A "reusable buffer pool" added before a second caller exists
   is the speculative generality the global quality bar forbids. Reach for a pool on the
   third instance, not the first.
7. **Fail loud, do not retry-silently on OOM.** A failed allocation is a design mismatch
   with the budget, not a transient fault. Report and stop, do not spin trying again.

**Review gate.** A slice or ADR that proposes a new module, a new buffer, a new TLS or
captive-portal surface, a new on-SD cache, a new append-only log, or a new container that
grows with field data MUST carry the footprint + contiguous-ask line in its `## Design`
section. A reviewer (human or tooling) rejecting on "no heap footprint stated" is
upholding this invariant, not bikeshedding.

**Known ceilings** (re-derive before citing):

- Clean-boot largest contiguous: ~102 KB.
- Post-first-WiFi-init largest contiguous: ~43 KB (pinned for the session).
- Canvas purge window: ~30-60 KB of extra contiguous usable for TLS/upload.
- `huge_app.csv` app partition: 3 MB, no OTA (Common Pitfalls -> see m5stick flash
  ceiling gate in LEDGER).

### 6. Module namespace: every `src/modules/<domain>/` lives under `namespace adversary::<domain>`

Every directory under `src/modules/<domain>/` wraps its content in

```cpp
namespace adversary::<domain> { ... }
```

No bare `namespace <domain> { }` at global scope, no `using namespace <domain>` at file
scope to hide a bare wrap. The domain name matches the directory name.

A bare `namespace attack` or `namespace ap` reads to a cold reader as a vendored library,
and collides the day a vendored library actually uses one of those generic names. The
house pattern already in place for `beacon_spam`, `deauth`, `probe_flood`, the storage
tree, scanner, pcap, gps, and capture trees is the rule; slice-0231 brought the two
outlier pockets into line.

Consequence for a new module:

- Header: wrap the contents in `namespace adversary::<domain> { ... }`.
- Source: wrap in `namespace adversary::<domain> { ... }`; inside, prefer unqualified
  names for anything that is also inside `namespace adversary` (EventBus, EventData,
  EventType, SettingsManager, TrafficProxy, CaptureRegistry, `config::`, `wifi_utils::`,
  etc.) — the enclosing-namespace lookup resolves them without the `adversary::` prefix.
- Use site in another `src/modules/<siblingdomain>/`: write `<domain>::X` from inside
  `namespace adversary::<siblingdomain>` (sibling lookup via the common `adversary`
  parent). From a file at `namespace adversary` scope (most screens), write
  `<domain>::X` for the same reason. Only files outside `namespace adversary` need the
  full `adversary::<domain>::X`.

Decision record: ADR-0232.

---

## 📝 Code Standards

### Naming Conventions

| Element | Convention | Example |
|---------|------------|---------|
| Classes | PascalCase | `WifiScanner`, `PacketSniffer` |
| Functions | camelCase | `scanNetworks()`, `parsePacket()` |
| Variables | camelCase | `networkCount`, `isActive` |
| Constants | SCREAMING_SNAKE | `MAX_NETWORKS`, `SCAN_TIMEOUT_MS` |
| Macros | SCREAMING_SNAKE | `DEBUG_LOG()`, `ASSERT()` |
| Files | snake_case | `wifi_scanner.cpp`, `mac_utils.h` |
| Private members | m_ prefix | `m_isRunning`, `m_packetCount` |
| Pointers | p prefix | `pBuffer`, `pDisplay` |

### UI copy: destructive-action verbs

User-facing labels for removing things use **one verb per action type**, so the UI reads the
same everywhere (chosen 2026-10-20; applied in slice-0086, dialogs standardized by ADR-0085):

| Verb | Action | Examples |
|------|--------|----------|
| **Delete** | Permanently destroy a *stored* item (file, record, saved entry) | captures, handshakes, IR codes, SubGHz signals, whitelist entries |
| **Clear** | Empty a *transient/in-memory* collection that is not persisted | scan results, sniffer buffer |
| **Discard** | Abandon *unsaved/in-progress* data that was never persisted | an un-kept capture |
| **Forget** | Drop a *saved WiFi network* credential | saved networks |

"Forget" is the single deliberate exception to "Delete": it is the universal OS idiom for WiFi
networks (iOS/Android/Windows/macOS), so it stays. Do **not** use "Remove", "Erase", "Wipe",
or "Drop" in user-facing copy for these actions.

### UI copy: scanner-target placeholder

A config-form Target row that has no target yet shows **`(select from scanner)`** as its dim
`ConfigRow` value (chosen 2026-10-23; slice-0109, applied to deauth and evil_twin; handshake
Manual joins in slice-0110). It is a navigation row: ENTER routes to the WiFi scanner (ADR-0092).
Reuse this exact phrase for any new scanner-routed Target row; do not invent a variant like
"(from scanner)" or "No target selected", and do not render the empty state in red.

### File Organization

```cpp
// header_file.h
#pragma once

// System includes
#include <stdint.h>
#include <vector>

// Library includes
#include <Arduino.h>

// Project includes
#include "config/config.h"
#include "utils/mac_utils.h"

namespace adversary {

// Forward declarations
class SomeOtherClass;

// Constants
constexpr uint32_t SOME_CONSTANT = 100;

// Class definition
class MyClass {
public:
    // Constructors/Destructor
    MyClass();
    ~MyClass();
    
    // Public methods
    void doSomething();
    
private:
    // Private members
    uint32_t m_value;
};

} // namespace adversary
```

### Function Design

#### Pure Functions Preferred
```cpp
// GOOD: Pure function - no side effects
MacAddress parseMacString(const char* macStr);

// GOOD: Pure function with explicit output
bool parsePacket(const uint8_t* data, size_t len, PacketInfo* outInfo);

// AVOID: Hidden side effects
void processPacket(const uint8_t* data);  // What does it do?
```

#### Error Handling
```cpp
// Use Result type for operations that can fail
template<typename T>
struct Result {
    bool success;
    T value;
    const char* error;
};

// Example usage
Result<NetworkInfo> scanNetwork(const char* ssid);

// Or use optional for nullable returns
std::optional<NetworkInfo> findNetwork(const char* ssid);
```

#### Parameter Guidelines
```cpp
// Use const references for read-only complex types
void displayNetwork(const NetworkInfo& info);

// Use pointers for optional parameters
void scan(ScanOptions* options = nullptr);

// Use output parameters for multiple returns
bool capture(PacketInfo* outPacket, size_t* outSize);
```

### Memory Management

```cpp
// PREFER: Stack allocation when possible
NetworkInfo network;

// PREFER: Smart pointers for heap allocation
std::unique_ptr<PacketBuffer> buffer = std::make_unique<PacketBuffer>();

// AVOID: Raw new/delete
PacketBuffer* buffer = new PacketBuffer();  // NO!

// For ESP32 memory constraints, use RAII patterns
class ScopedBuffer {
public:
    ScopedBuffer(size_t size) : m_data(static_cast<uint8_t*>(ps_malloc(size))) {}
    ~ScopedBuffer() { if (m_data) free(m_data); }
    uint8_t* data() { return m_data; }
private:
    uint8_t* m_data;
};
```

---

## 🧪 Testing Standards

### Unit Test Structure
```cpp
// test/test_mac_utils.cpp
#include <unity.h>
#include "utils/mac_utils.h"

void setUp() {
    // Runs before each test
}

void tearDown() {
    // Runs after each test
}

void test_parseMacString_validInput() {
    MacAddress result = parseMacString("AA:BB:CC:DD:EE:FF");
    
    TEST_ASSERT_EQUAL_UINT8(0xAA, result.bytes[0]);
    TEST_ASSERT_EQUAL_UINT8(0xBB, result.bytes[1]);
    TEST_ASSERT_EQUAL_UINT8(0xCC, result.bytes[2]);
    TEST_ASSERT_EQUAL_UINT8(0xDD, result.bytes[3]);
    TEST_ASSERT_EQUAL_UINT8(0xEE, result.bytes[4]);
    TEST_ASSERT_EQUAL_UINT8(0xFF, result.bytes[5]);
}

void test_parseMacString_invalidInput() {
    MacAddress result = parseMacString("invalid");
    
    TEST_ASSERT_TRUE(result.isZero());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_parseMacString_validInput);
    RUN_TEST(test_parseMacString_invalidInput);
    return UNITY_END();
}
```

### Mock Objects
```cpp
// test/mocks/mock_display.h
#pragma once
#include "hal/display/display_hal.h"

class MockDisplay : public IDisplay {
public:
    void init() override { initCalled = true; }
    void clear() override { clearCalled = true; }
    void drawText(int x, int y, const char* text) override {
        lastTextX = x;
        lastTextY = y;
        lastText = text;
    }
    // ... other methods
    
    // Test inspection
    bool initCalled = false;
    bool clearCalled = false;
    int lastTextX = 0;
    int lastTextY = 0;
    std::string lastText;
};
```

### Test Coverage Requirements
- **Utils**: 90%+ coverage (pure functions, easy to test)
- **Core**: 80%+ coverage (state machine, event bus)
- **Modules**: 70%+ coverage (business logic)
- **HAL**: Mock testing only (hardware dependent)
- **UI**: Integration tests where possible

---

## 🔧 Build & Development

### PlatformIO Commands
```bash
# Build for Cardputer
pio run -e cardputer

# Build for M5StickC Plus2
pio run -e m5stick

# Upload to connected device
pio run -e cardputer -t upload

# Run tests (native)
pio test -e native

# Clean build
pio run -t clean

# Monitor serial output
pio device monitor -b 115200
```

> **Build the environments serially, never concurrently.** Running `cardputer`, `m5stick`,
> and/or `native` builds in parallel races PlatformIO's shared package installer under
> `~/.platformio`: a framework/toolchain (re)install triggered by one process is seen
> half-done by the others, which surfaces as half-extracted libs, missing toolchain
> binaries, or an aborted resolve mid-build. Recovery is `pio run -t clean` per env;
> prevention is to run them one at a time. (The native env uses the host gcc toolchain,
> so it survives: it's the two xtensa device builds that collide.)

### Environment Configuration
```ini
; platformio.ini
[env]
framework = arduino
monitor_speed = 115200
build_flags = 
    -std=gnu++17
    -DCORE_DEBUG_LEVEL=3
lib_deps = 
    bblanchon/ArduinoJson@^6.21.0

[env:cardputer]
platform = espressif32
board = m5stack-stamps3
build_flags = 
    ${env.build_flags}
    -DTARGET_CARDPUTER

[env:m5stick]
platform = espressif32
board = m5stick-c
build_flags = 
    ${env.build_flags}
    -DTARGET_M5STICK

[env:native]
platform = native
build_flags = 
    -std=c++17
    -DUNIT_TEST
```

---

## 📦 Module Implementation Checklist

When implementing a new module:

- [ ] Create header with interface in `src/modules/<name>/<name>.h`
- [ ] Implement in `src/modules/<name>/<name>.cpp`
- [ ] Add any utility functions to `src/utils/`
- [ ] Create unit tests in `test/test_<name>.cpp`
- [ ] Add mock objects if needed in `test/mocks/`
- [ ] Update state machine if new states needed
- [ ] Create UI screen in `src/ui/screens/`
- [ ] Document public API with comments
- [ ] Add to module registry/factory

---

## 🎨 UI Development

### Style gate (read before touching any screen)

**Any new file under `src/ui/screens/`, any `IScreen` edit, and any wizard / dialog /
modal addition must first read [docs/UI-STYLE.md](docs/UI-STYLE.md).** The new-screen
checklist at the tail of that document is gate-blocking, not advisory: a reviewer
rejecting a screen for a missed row on it is upholding this invariant.

Reuse the shared components in `src/ui/components/` instead of inventing a private
dialect: `StatusBar` (UPPERCASE title band), `FooterHints` (per-state footer +
`handleInputWithDispatch`), `ConfirmDialog` (every Y/N prompt, including "destructive",
"are-you-sure", and operator acknowledgement modals), `ScrollableList` (any list of
selectable rows, including on/off toggles), `ActionButton` (the single "Continue" /
"Create" / "Save" primary action at the foot of a step), `TextInputPopup` (name
prompts), `ActionMenu` (two-item action sub-states), `Toast` (transient feedback).

Reach for `/ui-screen-creation` (or read `.claude/skills/ui-screen-creation/SKILL.md`)
for the procedural recipe; this rule exists because slice-0247 shipped four screens
that bypassed the shared components and had to be reworked post-flash.

### Screen Lifecycle
```cpp
class IScreen {
public:
    virtual void onEnter() = 0;    // Called when screen becomes active
    virtual void onExit() = 0;     // Called when leaving screen
    virtual void update() = 0;     // Called each frame
    virtual void render() = 0;     // Draw to display
    virtual void handleInput(InputEvent event) = 0;
    virtual ~IScreen() = default;
};
```

### Component System
```cpp
// Reusable UI components
class ProgressBar : public IComponent {
public:
    void setProgress(float percent);  // 0.0 - 1.0
    void setColors(uint16_t bg, uint16_t fill);
    void render(IDisplay* display, int x, int y, int width, int height);
};

class ListView : public IComponent {
public:
    void setItems(const std::vector<std::string>& items);
    void setSelectedIndex(int index);
    int getSelectedIndex() const;
    void render(IDisplay* display, int x, int y, int width, int height);
};
```

---

## 🚨 Common Pitfalls

### ESP32 Specific
1. **Stack Overflow**: Default task stack is 8KB, increase for complex operations
2. **No PSRAM (invariant)**: The deployment device (Cardputer ADV) and the StampS3-based
   original Cardputer have **no PSRAM chip**. `ps_malloc()` buys no external RAM — the
   ~205 KB internal SRAM is the entire budget; upload/TLS headroom comes from the canvas
   purge (`SystemManager::prepareForMemoryIntensiveTask()`), not PSRAM. **Do not** set
   `board_build.arduino.memory_type = qio_opi` in `platformio.ini` — it forces octal-PSRAM
   boot init that fails on a chip-less board. (Re-derived twice before it was recorded; see
   slices/0008.)
3. **WiFi Promiscuous**: Must call `esp_wifi_set_promiscuous(true)` before sniffing
4. **Watchdog**: Long operations need `vTaskDelay()` or `yield()`

### Cardputer Expansion-Header Pins ⟷ Keyboard Matrix (CRITICAL)

**Scope: original Cardputer (StampS3) only.** This applies to `board_M5Cardputer`,
whose keyboard is the GPIO matrix (`IOMatrixKeyboardReader`). The **Cardputer ADV**
(`board_M5CardputerADV`) moves the keyboard to a TCA8418 I2C expander
(`TCA8418KeyboardReader`), freeing these GPIOs — so the conflict below does **not**
apply there. The community's dual-radio caps target the ADV for exactly this reason.
Our build target is `m5stack-stamps3` (the original), so the conflict is live.

The Cardputer's top-side expansion header (where the LoRa cap and the CC1101/NRF24
cap attach) breaks out GPIOs that are **also the keyboard matrix**. The M5Cardputer
library scans the matrix continuously using (deployment note: the **actual device
is a Cardputer ADV**, whose I2C keyboard frees these pins, so on real hardware the
conflict is **dormant** — this section governs the original-Cardputer path only. The
build env is still `m5stack-stamps3`; adding a proper `cardputer_adv` target is a
tracked follow-up):

- **Demux/column outputs**: `G8, G9, G11`
- **Row inputs** (`INPUT_PULLUP`): `G13, G15, G3, G4, G5, G6, G7`

The **SPI data bus is clear** (`G40 SCK / G39 MISO / G14 MOSI` are not matrix pins),
but **every cap chip-select / control line lands on a matrix ROW**:

| Cap | Pins on matrix rows |
|-----|---------------------|
| CC1101/NRF24 cap | CC1101 CS=`G15`, GDO0=`G13`, NRF24 CS=`G4`, CE=`G3`, IR-TX=`G6`, IR-RX=`G5` |
| LoRa 1262 cap | NSS=`G5`, RST=`G3`, BUSY=`G6`, IRQ=`G4`, GPS UART=`G13/G15` |

**Invariant**: a radio and the keyboard cannot drive these shared pins in the same
instant. Rules for any code touching an expansion-header peripheral:

1. **De-assert every cap chip-select before SD mount** — a floating CS drives MISO
   and corrupts SD init. Do it *before* `M5Cardputer.begin()` (see `setup()` in
   `main.cpp`) and in `SDManager::init()`. Use a driven `OUTPUT HIGH` only on a pin
   unique to the attached cap; use `INPUT_PULLUP` on pins that the *other* cap drives
   (e.g. G13/G15 = LoRa GPS UART) so you never fight a real driver.
2. **Radio transactions must be mutually exclusive with the keyboard scan** — repurpose
   a row pin as CS/control only under a mutex, in short bursts, then restore it to
   `INPUT_PULLUP`. Reading a row you've driven mid-scan yields phantom keypresses.
3. **`G7` (row) and `G11` (demux) are the only matrix pins no cap uses** — keys on the
   `G7` row stay scannable during radio activity. Route the always-available
   **cancel/ESC** to a `G7`-row key so the operator can abort even mid-transmit.
4. **Timing-critical raw RF** (bit-banged OOK replay, jamming) monopolizes its pins for
   the waveform duration; chunk it and poll `G7` between chunks, or run RF on the second
   core with the UI/keyboard on the other.

### Memory
1. **String Fragmentation**: Prefer `char[]` over `String` for frequent operations
2. **Buffer Sizes**: Pre-allocate packet buffers, don't create in callbacks
3. **Global State**: Minimize, use dependency injection instead
4. **WiFi stack init floor (measured 2026-12-01).** Clean boot has largest free
   contiguous block ≈ **102 KB**; the first `esp_wifi_init()` (any WiFi screen:
   scanner, LAN recon, AP, handshake, karma, evil twin) permanently drops that
   floor to ≈ **43 KB** and it does not climb back on screen-exit teardown. The
   ~60 KB delta is beacon/rx/pool allocations ESP-IDF holds for the stack's
   lifetime and only `esp_wifi_deinit()` releases them, which is wrong here
   because the carousel re-enters WiFi work (idle scan, Evil Twin, etc.) within
   seconds. Free heap recovers to ~127 KB after `WiFi.disconnect(true)`; it's
   the contiguous slab that stays pinned. **Operational consequence**: anything
   that needs a > 40 KB contiguous allocation (canvas purge/restore, TLS
   session, big packet buffer) must plan either (a) to run before any WiFi
   screen has been entered this boot, or (b) to live under the post-init
   ceiling. LAN recon's own additional footprint is small (~3 KB retained,
   ~11 KB extra fragmentation vs. scanner-only); it is NOT the source of the
   pressure. Confirmed via `HEAP,post_setup` / `HEAP,scanner_exit` /
   `HEAP,lan_recon_exit_*` probes; probes removed after the finding.

### Concurrency
1. **ISR Safety**: Callbacks from WiFi are in ISR context - defer work to task
2. **Mutex Protection**: Use `SemaphoreHandle_t` for shared resources
3. **Queue Communication**: Use FreeRTOS queues for task communication

---

## 📋 Quick Reference

### Key Files
| Purpose | File |
|---------|------|
| Entry point | `src/main.cpp` |
| Global config | `src/config/config.h` |
| State machine | `src/core/state_machine.cpp` |
| SD operations | `src/hal/storage/sd_manager.cpp` |
| WiFi scanning | `src/modules/scanner/wifi_scanner.cpp` |
| PCAP writing | `src/modules/pcap/pcap_writer.cpp` |

### Important Constants
```cpp
// src/config/config.h
constexpr uint32_t SCAN_TIMEOUT_MS = 5000;
constexpr uint32_t DEAUTH_INTERVAL_MS = 100;
constexpr uint32_t MAX_NETWORKS = 50;
constexpr uint32_t MAX_CLIENTS = 100;
constexpr uint32_t PACKET_BUFFER_SIZE = 2048;
constexpr const char* SD_BASE_PATH = "/adversary";
```

### ESC Key Behavior
- **In IDLE/Menu**: Navigate/select menu items
- **In ACTIVE state**: Cancel current operation, return to IDLE
- **Double ESC**: Force return to main menu from any screen

---

## 🔄 Development Workflow

1. **Pick a task** from the issue tracker or the `slices/` backlog
2. **Create branch**: `feature/<name>` or `fix/<name>`
3. **Write tests first** (TDD encouraged)
4. **Implement feature** following code standards
5. **Run tests**: `pio test -e native`
6. **Test on hardware**: Upload and verify
7. **Update documentation** if needed
8. **Create PR** with description of changes

> **Logging a `LEDGER.md` item?** Run the ADR-0022 promote-or-keep check: the default is
> *keep* (ledger is the single internal worklist), but if the item is legible to an outsider
> without deep context, self-contained, and genuinely wants an outside contributor, **promote**
> it — move it ledger→issue (`good first issue` when it also teaches the codebase) and delete
> the ledger line in the same change. Bus factor is 1; this is our contributor funnel. Never
> promote hardware-verify items, arch/design deferrals, security/supply-chain audits, or
> deep-state bugs. Full criteria and rationale: `adr/0022-promote-select-ledger-items-to-github-issues.md`.

> **Cutting a release?** Do the whole bump in **one** `chore(release): vX.Y.Z` commit on
> `main` (release chores land directly, not via a branch), then tag and push. **No `-alpha`
> suffix**: the project dropped the pre-release qualifier once the stable feature set stabilised
> (see README's "pre-1.0 but field-tested" framing). Use plain `vX.Y.Z` for both the commit
> subject and the annotated tag.
> 1. Bump `VERSION` in `src/config/config.h` — the single source of truth. Do not duplicate the
>    number anywhere else (the footer version line was dropped for exactly this reason).
> 2. **Re-stamp `DEPENDENCIES.lock.md` in this same commit.** Re-resolve all three envs
>    (`pio pkg list -e cardputer`, `-e m5stick`, `-e native`), confirm the resolved trees still
>    match the snapshot (no drift), and update its "Last verified" date + native test count. CI's
>    `dep-lock-staleness` gate fails the build when that date predates the release tag, so skipping
>    it reds the release push (learned the hard way at v0.5.0-alpha). See the lock's own Bump/Gate
>    sections.
> 3. Add the `CHANGELOG.md` section (newest first) with curated, user-facing bullets citing the
>    slices/ADRs; update `README.md` feature/usage text only if the release changed it.
>    **Rewrite `src/config/whats_new.h` for this release in the same commit** (ADR-0121): the
>    on-device what's-new screen auto-shows these lines once after the update, so stale notes
>    ship a wrong "what's new". Keep it operator-pitched and ~a screenful; keep the first line
>    the release CODENAME only (e.g. "FIELD USABILITY"): the title composes `v<VERSION>` live in
>    front of it (slice-0124), so do not put the version number anywhere in the body.
> 4. Verify before tagging: build all three envs **serially** and run `pio test -e native`; all
>    green.
> 5. Annotated tag — `git tag -a vX.Y.Z -m "Release vX.Y.Z"` on that commit — then
>    `git push origin main vX.Y.Z`. The `v*` tag drives `release.yml` (dio factory image,
>    GitHub Release), which redeploys the web flasher via `pages.yml`: no manual flasher step.
>    Pushing is an outward action — get the go-ahead first.

---

## 📝 Commit Message Format

```
<type>(<scope>): <subject>

<body>

<footer>
```

Types: `feat`, `fix`, `docs`, `style`, `refactor`, `test`, `chore`

Examples:
```
feat(scanner): add channel hopping support

Implements automatic channel switching during network scan.
Configurable hop interval via settings.

Closes #12
```

```
fix(sd): handle missing SD card gracefully

- Add SD presence check on init
- Show error screen if SD missing
- Allow retry without reboot
```

---

*Last Updated: January 3, 2026*
