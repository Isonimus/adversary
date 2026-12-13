/**
 * @file sd_session_event_io.h
 * @brief Arduino-SD backed SessionEventIO (device-only, slice-0251).
 *
 * Appends to `/adversary/sessions/<id>/events.ndjson`. Open-append-close per
 * call so a reboot mid-stream cannot leave a half-flushed buffer; the
 * per-event rate the recorder operates at makes the open cost acceptable
 * (measured only once a consumer is wired in a later slice). Does NOT create
 * the session directory: a missing dir is reported back as false so the
 * operator's log cannot be silently redirected.
 */

#pragma once

#ifdef ESP32

#include "modules/session/session_event_writer.h"

namespace adversary {
namespace session {

class SdSessionEventIO : public SessionEventIO {
public:
    SdSessionEventIO() = default;
    bool append(const SessionId& id, const char* bytes, size_t len) override;
};

}  // namespace session
}  // namespace adversary

#endif  // ESP32
