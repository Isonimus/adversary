/**
 * @file sd_session_event_io.h
 * @brief Arduino-SD backed SessionEventIO (device-only, slices 0251-0252).
 *
 * Appends to `/adversary/sessions/<id>/events-YYYY-MM-DD.ndjson` (per-day
 * rotation, slice-0252). Open-append-close per call so a reboot mid-stream
 * cannot leave a half-flushed buffer; the per-event rate the recorder
 * operates at makes the open cost acceptable (measured only once a consumer
 * is wired in a later slice). Does NOT create the session directory: a
 * missing dir is reported back as false so the operator's log cannot be
 * silently redirected.
 *
 * `hasRecordedDay`/`recordDay` patch `meta.json.days[]` in place: the raw
 * JSON doc is parsed, the `days` array is read/appended, and the file is
 * rewritten atomically (write-then-rename). The `days[]` field was reserved
 * as `[]` from slice-0247 onward, so this slice is purely additive on the
 * on-disk schema. Fields the in-RAM `CurrentSession` struct does not model
 * are preserved verbatim through the round trip.
 */

#pragma once

#ifdef ESP32

#include "modules/session/session_event_writer.h"

namespace adversary {
namespace session {

class SdSessionEventIO : public SessionEventIO {
public:
    SdSessionEventIO() = default;
    bool append(const SessionId& id, const char* day,
                const char* bytes, size_t len) override;
    bool hasRecordedDay(const SessionId& id, const char* day) override;
    bool recordDay(const SessionId& id, const char* day) override;
    size_t dayBytes(const SessionId& id, const char* day) override;
};

}  // namespace session
}  // namespace adversary

#endif  // ESP32
