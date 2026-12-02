/**
 * @file lan_whitelist_sd.cpp
 * @brief SD glue for the LAN recon whitelist (slice-0178).
 */

#include "lan_whitelist_sd.h"
#include "hal/storage/sd_manager.h"

#include <cstring>
#include <memory>

namespace adversary {

namespace {
/// Whitelist file ceiling. 32 entries × ~110 B JSON ≈ 3.5 KB; 4 KB gives headroom
/// and still fits one malloc on the shared heap. The old 8 KB inline buffer blew
/// the ~8 KB UI task stack, clobbered task_wdt entries in the neighbouring SRAM,
/// and crashed IDLE0 the moment the next task-watchdog tick walked the list.
constexpr size_t kMaxWhitelistBytes = 4096;
} // namespace

bool loadWhitelistForSsid(const char* ssid, LanWhitelist& out) {
    memset(&out, 0, sizeof(out));
    if (!ssid || !ssid[0]) return false;

    char path[128];
    if (!buildWhitelistPath(ssid, path, sizeof(path))) return false;

    auto& sd = SDManager::getInstance();
    if (!sd.fileExists(path)) return false;

    size_t sz = sd.getFileSize(path);
    if (sz == 0 || sz >= kMaxWhitelistBytes) return false;

    std::unique_ptr<char[]> buf(new char[kMaxWhitelistBytes]);
    if (!buf) return false;
    FileResult r = sd.readFile(path, reinterpret_cast<uint8_t*>(buf.get()),
                               kMaxWhitelistBytes - 1);
    if (!r.success) return false;
    size_t read = r.bytesRead < kMaxWhitelistBytes - 1 ? r.bytesRead
                                                       : kMaxWhitelistBytes - 1;
    buf[read] = '\0';

    return parseWhitelist(buf.get(), &out);
}

bool saveWhitelist(const LanWhitelist& wl) {
    char path[128];
    if (!buildWhitelistPath(wl.ssid, path, sizeof(path))) return false;

    auto& sd = SDManager::getInstance();
    // SDManager::createDirectory wraps SD.mkdir which is NOT recursive. Create each
    // parent first so a fresh SD (no /adversary/lan) accepts the write.
    sd.createDirectory("/adversary");
    sd.createDirectory("/adversary/lan");
    sd.createDirectory("/adversary/lan/whitelist");

    std::unique_ptr<char[]> buf(new char[kMaxWhitelistBytes]);
    if (!buf) return false;
    size_t n = serializeWhitelist(wl, buf.get(), kMaxWhitelistBytes);
    if (n == 0) return false;
    FileResult r = sd.writeFile(path, reinterpret_cast<const uint8_t*>(buf.get()), n);
    return r.success;
}

} // namespace adversary
