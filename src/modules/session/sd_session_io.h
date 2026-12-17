/**
 * @file sd_session_io.h
 * @brief Arduino-SD backed SessionIO implementation (device-only, slice-0247).
 *
 * Wraps `/adversary/sessions/<id>/meta.json` reads, writes and recursive
 * removes. The native build does not include this translation unit (no
 * directory iteration in the test SD mock); unit tests use the in-memory
 * FakeIO under test/test_session_meta_store/.
 */

#pragma once

#ifdef ESP32

#include "modules/session/session_store.h"

namespace adversary {
namespace session {

class SdSessionIO : public SessionIO {
public:
    SdSessionIO();
    size_t listIds(SessionId* out, size_t cap) override;
    bool readMeta(const SessionId& id, CurrentSession& out) override;
    bool writeMeta(const CurrentSession& session) override;
    bool removeSession(const SessionId& id) override;
    bool removeSession(const SessionId& id, DeleteProgress onStep) override;
};

}  // namespace session
}  // namespace adversary

#endif  // ESP32
