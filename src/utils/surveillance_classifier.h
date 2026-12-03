/**
 * @file surveillance_classifier.h
 * @brief Pure classifier for the SURVEILLANCE scanner badge (slice-0190).
 *
 * Spots Flock Safety ALPR cameras (and the Penguin / FS Ext Battery
 * accessories) and ShotSpotter / SoundThinking Raven acoustic gunshot
 * sensors from signals the WiFi and BLE scanners already surface.
 *
 * Contract (ADR-0189): pure functions over row structs. No sockets, no
 * singletons, no heap past the inline constexpr signature tables. The
 * caller owns the row; the classifier returns a BadgeVerdict by value.
 *
 * Signature table credits: `src/utils/surveillance_classifier.md`.
 */

#pragma once

#include "passive_classifier.h"

namespace adversary {

struct NetworkInfo;
struct BLEDeviceInfo;

/**
 * Classify a WiFi row. Returns a verdict with `kind == BadgeKind::NONE` when
 * nothing matched. A non-NONE verdict is always `SURVEILLANCE`.
 */
BadgeVerdict classifyWifiRowForSurveillance(const NetworkInfo& net);

/**
 * Classify a BLE row. Returns a verdict with `kind == BadgeKind::NONE` when
 * nothing matched. Reads only `BLEDeviceInfo` fields (name, manufacturerId,
 * service_uuid16[], service_uuid128), so the scanner is responsible for
 * populating them before calling.
 */
BadgeVerdict classifyBleRowForSurveillance(const BLEDeviceInfo& dev);

} // namespace adversary
