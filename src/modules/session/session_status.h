/**
 * @file session_status.h
 * @brief Global "is a session recording right now?" flag (ADR-0246, slice-0249).
 *
 * The StatusBar renders the REC indicator every frame on every screen. Routing
 * that read through the EventBus or forcing every screen to hold a SessionStore
 * handle would bill a growing number of listeners for a steady-state flag read.
 * A plain global boolean behind an accessor is the right fit, following the
 * same pattern as `g_gpsDetected` / `g_rfidDetected` in main.cpp.
 *
 * Writers: the two callbacks `onSessionActivatedForStatus` /
 * `onSessionEndedForStatus` are installed on the active SessionStore by
 * SessionsScreen alongside the scope-table callbacks. The module itself has no
 * knowledge of SessionStore, so the native test binary can exercise it without
 * pulling the Arduino SD headers in.
 */

#pragma once

#include "session_store.h"

namespace adversary {
namespace session {

/// Non-allocating accessor. Returns the current recording flag.
bool isSessionRecording();

/// Direct setter. Tests use this to force a state without constructing a
/// CurrentSession. Device code should use the callbacks below instead.
void setSessionRecording(bool recording);

/// SessionStore `OnSessionActivated` callback: flips the flag to true.
void onSessionActivatedForStatus(const CurrentSession& session);

/// SessionStore `OnSessionEnded` callback: flips the flag to false.
void onSessionEndedForStatus();

}  // namespace session
}  // namespace adversary
