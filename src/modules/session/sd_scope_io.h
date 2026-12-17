/**
 * @file sd_scope_io.h
 * @brief Arduino-SD backed ScopeIO implementation (device-only, slice-0248).
 *
 * Reads the operator-picked CSV at `CurrentSession.scope_csv` line by line
 * into a fixed-cap stack buffer and invokes the parser callback for each
 * non-empty, non-comment line. The native build does not include this
 * translation unit (no SD on the host); unit tests pass an in-memory stub.
 */

#pragma once

#ifdef ESP32

#include "modules/session/scope_table.h"

namespace adversary {
namespace scope {

class SdScopeIO : public ScopeIO {
public:
    SdScopeIO();
    bool readLines(const char* path,
                   void (*on_line)(const char* text, size_t line_no, void* ctx),
                   void* ctx) override;
};

// Process-wide instance for the session lifecycle wiring. Kept behind a
// function to avoid a static-init-order dependency on SD being mounted.
SdScopeIO& sdScopeIO();

}  // namespace scope
}  // namespace adversary

#endif  // ESP32
