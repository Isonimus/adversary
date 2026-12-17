/**
 * @file clock_source.cpp
 * @brief Implementation of the best-known-this-boot clock source helper.
 */

#include "utils/clock_source.h"

namespace adversary {
namespace clock {

namespace {

// Sticky boot-local flags: once a GPS fix or NTP sync is observed, that signal
// stays set for the rest of the boot. A later transient loss must not demote
// the recorded clock_source_at_start of a session created while the signal
// still held, nor flip the next session back down to RTC_ONLY after the
// operator has already seen the better source once.
bool g_gpsFixSeen = false;
bool g_ntpSyncSeen = false;
Probe g_probe = nullptr;

}  // namespace

const char* toString(ClockSource source) {
    switch (source) {
        case ClockSource::GPS:       return "gps";
        case ClockSource::NTP_PRIOR: return "ntp_prior";
        case ClockSource::RTC_ONLY:  return "rtc_only";
    }
    // Enum is exhaustive; the switch above covers every value. Return the
    // safest label if a future enumerator bypasses the switch: callers write
    // this verbatim into meta.json, so a NULL would be a silent corruption.
    return "rtc_only";
}

ClockSource sourceThisBoot() {
    if (g_probe) return g_probe();
    if (g_gpsFixSeen)  return ClockSource::GPS;
    if (g_ntpSyncSeen) return ClockSource::NTP_PRIOR;
    return ClockSource::RTC_ONLY;
}

void markGpsFix()  { g_gpsFixSeen  = true; }
void markNtpSync() { g_ntpSyncSeen = true; }

void setProbeForTest(Probe probe) { g_probe = probe; }

void resetForTest() {
    g_gpsFixSeen = false;
    g_ntpSyncSeen = false;
    g_probe = nullptr;
}

}  // namespace clock
}  // namespace adversary
