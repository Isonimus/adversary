/**
 * @file pwncrack_breaker.h
 * @brief Consecutive-failure circuit breaker for pwncrack.org uploads.
 *
 * pwncrack.org is often down for stretches at a time. Without a breaker, a bulk
 * sync of N captures pays the full TLS handshake + retry cost for each, N times,
 * and stalls the operator for minutes on a known-dead endpoint. This header
 * exposes the two pure predicates and the constants the service wraps around
 * its real `uploadHandshake()` call; the state (counter + cooldown deadline)
 * lives on the `PwncrackService` singleton.
 *
 * Semantics:
 *   - A service-health failure (connection, upload stream, response timeout,
 *     server-rejected) bumps `consecutiveFailures`. Three in a row trips the
 *     breaker for `kCooldownMs`, during which every upload short-circuits.
 *   - A local failure (no wifi, low heap, bad file, missing key) does NOT bump
 *     the counter: a breaker that trips on "low heap" would be wrong.
 *   - A success or an already-uploaded reply (server responded) resets the
 *     counter and clears any pending cooldown: the service is healthy enough.
 */

#pragma once

#include <cstdint>
#include <cstring>

namespace adversary {
namespace pwncrack_breaker {

/// Consecutive service-health failures before the breaker trips.
constexpr uint8_t kFailureThreshold = 3;

/// Time the breaker stays closed after it trips (5 minutes).
constexpr uint32_t kCooldownMs = 5UL * 60UL * 1000UL;

/**
 * @brief Does @p reason name a failure that likely means pwncrack is down?
 *
 * Pure, bounded, static-literal comparison. Local failures (no wifi, low heap,
 * bad file, missing key, overflow) are deliberately excluded: they are our
 * problem, not the service's, and must not trip the breaker.
 */
inline bool isServiceHealthFailure(const char* reason) {
    if (reason == nullptr) return false;
    static const char* const kHealthReasons[] = {
        "connection failed",
        "upload failed",
        "upload timeout",
        "server rejected",
    };
    for (const char* r : kHealthReasons) {
        if (std::strcmp(reason, r) == 0) return true;
    }
    return false;
}

/**
 * @brief Is the breaker currently open (short-circuiting uploads)?
 *
 * @p breakerUntilMs is the millis() deadline set when the breaker tripped;
 * a sentinel of 0 means "never tripped" and always returns false.
 */
inline bool isBreakerOpen(uint32_t now, uint32_t breakerUntilMs) {
    return breakerUntilMs != 0 && now < breakerUntilMs;
}

}  // namespace pwncrack_breaker
}  // namespace adversary
