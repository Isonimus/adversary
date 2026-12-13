#include "session_status.h"

namespace adversary {
namespace session {

namespace {
bool g_recording = false;
}

bool isSessionRecording() { return g_recording; }

void setSessionRecording(bool recording) { g_recording = recording; }

void onSessionActivatedForStatus(const CurrentSession& session) {
    (void)session;
    g_recording = true;
}

void onSessionEndedForStatus() { g_recording = false; }

}  // namespace session
}  // namespace adversary
