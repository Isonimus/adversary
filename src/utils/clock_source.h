/**
 * @file clock_source.h
 * @brief Best-known clock-source observed since boot (ADR-0246, slice-0247).
 *
 * Returns the highest-trust clock source observed since boot: GPS beats a prior
 * NTP sync beats the free-running RTC. GPS wins over NTP because a GPS fix is
 * atomic observation from a satellite, while NTP depends on a remote server the
 * operator might not trust under field conditions (ADR-0246 decision 6 rationale).
 *
 * Two sticky boot-local flags back the answer: `markGpsFix()` on an acquired fix,
 * `markNtpSync()` on a successful SNTP latch. Once flipped they stay set for the
 * rest of the boot, so a transient outage after the fact does not downgrade the
 * recorded `clock_source_at_start` on a new session.
 *
 * Tests inject a probe via `setProbeForTest()` so the deterministic matrix in the
 * slice's verification list does not require touching GPSManager/TimeManager.
 */

#pragma once

#include <cstdint>

namespace adversary {
namespace clock {

enum class ClockSource : uint8_t {
    GPS,
    NTP_PRIOR,
    RTC_ONLY,
};

/// Human-readable name used in `meta.json.clock_source_at_start`.
const char* toString(ClockSource source);

/// Best-known source observed since boot. GPS > NTP > RTC.
ClockSource sourceThisBoot();

/// Mark an acquired GPS fix this boot. Idempotent; sticky until boot.
void markGpsFix();

/// Mark a successful NTP sync this boot. Idempotent; sticky until boot.
void markNtpSync();

/// Test seam: when set, `sourceThisBoot()` returns the probe's answer verbatim
/// and ignores the sticky flags. Pass `nullptr` to restore production behaviour.
using Probe = ClockSource (*)();
void setProbeForTest(Probe probe);

/// Test seam: clear both sticky flags. Native tests only.
void resetForTest();

}  // namespace clock
}  // namespace adversary
