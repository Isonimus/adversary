#include "nimble_release_oracle.h"

#ifndef NATIVE_BUILD
#include <NimBLEDevice.h>
#include "modules/ble/ble_spanner.h"
#include "utils/log.h"
#endif

namespace adversary {
namespace ui {

void runNimbleReleaseOracle(ScreenId nextId) {
#ifdef NATIVE_BUILD
    (void)nextId;
#else
    const bool initd = NimBLEDevice::getInitialized();
    const bool nextIsBle = screenUsesBleStack(nextId);
    if (nimbleReleaseVerdict(initd, nextIsBle) == NimbleReleaseVerdict::ForceRelease) {
        LOG_E("SCREEN",
              "NimBLE still init'd on transition to %d; forcing release (BLE screen left host pinned)",
              static_cast<int>(nextId));
        BLESpanner::getInstance().forceRelease();
    }
#endif
}

} // namespace ui
} // namespace adversary
