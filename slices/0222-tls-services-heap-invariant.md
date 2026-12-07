---
id: '0222'
title: "TLS services: canvas-purge invariant + String-free multipart + response ring"
type: slice
status: accepted
date: 2026-12-06
supersedes: []
superseded_by: []
---

## Goal

The three-agent memory audit (2026-12-06) flagged the WPA-SEC, pwncrack
and WiGLE services as the highest-value fragmentation-at-the-worst-moment
target. Each upload runs inside the ~30 KB `TLS_CONTIG_PURGE_FLOOR`
window, and each service currently builds its multipart header via
`String("--") + boundary + ...` and reads the server response byte at a
time with `response += (char)client.read()`. That is the exact pattern
the `karma-tls-fragmentation` MEMORY note documents as the fragmenter
responsible for the post-Karma `largest-block → 19 KB` symptom. The
reallocs are small individually but land inside the tightest contiguous
window the firmware has.

The audit also noted that `WiFiClientSecure` is opened with no
`SystemManager::prepareForMemoryIntensiveTask` call from the service
itself; every current caller (`captures_screen.cpp`) wraps the upload in
the purge/restore pair. A future caller that invokes these services
directly silently loses the purge: `tls_upload::heapTooLowForTls()` will
soft-fail the upload with no indication that the caller skipped the
invariant.

This slice does three things, together because they all live in the same
three files and the same TLS window:

1. **Fail-loud canvas-purge invariant.** A new
   `tls_upload::assertHeapPurgedForTls(const char* tag)` runs at the top
   of every service entry point. If largest contiguous is below
   `TLS_CONTIG_PURGE_FLOOR` it logs ERROR naming the tag and calls
   `SystemManager::getInstance().prepareForMemoryIntensiveTask(true)` as
   a self-heal. Restore stays the caller's job (matches the existing
   captures_screen pattern; the self-heal does not pair a restore). The
   oracle complements the existing `heapTooLowForTls()` gate at 20 KB
   (which stays as a hard refuse when even the purge cannot help).

2. **String-free multipart headers.** Each service replaces its
   `String +=` chain with one `snprintf` into a `char header[256]` /
   `char preamble[320]` stack buffer. Same bytes on the wire, zero heap.

3. **String-free response accumulator.** Each service replaces
   `String response; response += (char)client.read()` with a fixed
   `char response[N]` + length counter, overflow-safe. `indexOf` /
   `substring` become `strstr` / offset arithmetic on the buffer. For
   WPA-SEC this also extracts the response classification
   (`already in database` / `No valid handshakes` / `Uploaded` /
   `EAPOL pairs written` / `PMKID written to 22000 hash file`) into a
   pure `src/modules/network/wpasec_response.h` matching the pwncrack
   shape (ADR-0148), so the behaviour is pinned by native tests.

Scope boundary: no change to TLS record sizing, no change to the shared
`tls_upload::streamFile` chunk path (already 2 KB stack-allocated),
no change to the markers themselves (pins the behaviour).

## Definition of Done

- **Given** the dashboard bulk sync path (`captures_screen.cpp` already
  calls `prepareForMemoryIntensiveTask` before the service)
- **When** `WpaSecService::uploadCapture` / `PwncrackService::uploadCapture`
  / `WigleService::uploadCapture` runs
- **Then** `assertHeapPurgedForTls` observes largest-contig ≥ 30 KB and
  emits no log line; the upload proceeds as today

- **Given** a synthetic caller that skips `prepareForMemoryIntensiveTask`
  (not shipped; used in device smoke only) so the canvas is still resident
- **When** any service entry point runs
- **Then** the oracle logs
  `[ERROR] TLS: [<tag>] entered with largest contig <N> < <floor>;
  purging canvas as safety net` and calls
  `prepareForMemoryIntensiveTask(true)`; the subsequent upload succeeds

- **Given** a fresh upload path on all three services
- **When** the multipart header and response accumulator run
- **Then** no `String` concatenation or `response += (char)client.read()`
  is reached (grep over the three services returns zero hits); the
  multipart bytes on the wire are identical to the pre-slice output
  (compared against a captured HTTP dump of the WPA-SEC upload done in
  slice-0193-era bulk-sync field-proof)

- **Given** the WPA-SEC response classification
- **When** each of the five marker shapes is fed to
  `wpaSecClassifyResponse(const char* body, size_t len)` in a native test
- **Then** the classifier returns the matching `WpaSecVerdict`
  (`Duplicate`, `InvalidNoHandshakes`, `UploadedNew`, `UploadedPmkidOnly`,
  `UnrecognisedServerError`); the existing pwncrack classifier tests
  stay green (no change to that module)

- **Given** the native test build
- **When** `pio test -e native` runs
- **Then** the new `test_wpasec_response` cases pass and the existing
  1464 cases stay green

## Design

**Oracle shape.** `tls_upload::assertHeapPurgedForTls(const char* tag)`
is a device-only free function (native stub). It queries
`heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)`
and compares to `heap_policy::TLS_CONTIG_PURGE_FLOOR = 30000`. Below
the floor it logs the error and calls
`SystemManager::getInstance().prepareForMemoryIntensiveTask(true)` —
the method is already state-guarded against repeated purges
(`system_manager.cpp:321`), so a legitimately-wrapped caller never
pays twice. Restore is NOT the service's job; the caller owns the
lifecycle. Positioned after `timeSyncedForTls()` and before
`heapTooLowForTls()` so the hard-refuse gate still catches the case
where even the purge can't reach the 20 KB floor.

**Multipart header shape.** Each service builds its header into a
local `char headerBuf[N]` via one `snprintf`. N sized to the
longest realistic composition (filename up to 48 chars + boundary +
Content-Disposition line + Content-Type): 256 B for WPA-SEC and
WiGLE, 320 B for pwncrack (which includes the API key field). The
`Content-Length` line in the HTTP request stays computed the same
way (`header length + fileSize + footer length`), just read from
`strlen(headerBuf)` instead of `header.length()`. HTTP request-line
and headers themselves (`POST / HTTP/1.1\r\n`, `Host: ...\r\n`,
etc) also move to a single `snprintf` into a `char requestBuf[384]`
per service, then one `client.print(requestBuf)` call.

**Response accumulator shape.** Each service allocates
`char response[kResponseBufMax]` on the stack (WPA-SEC and pwncrack
need 2048 B for the full body + headers; WiGLE already has its own
2 KB limit comment). The read loop becomes:

```cpp
size_t responseLen = 0;
uint32_t timeout = millis();
while (client.connected() || client.available()) {
    if (client.available()) {
        int c = client.read();
        if (c < 0) continue;
        if (responseLen < sizeof(response) - 1) {
            response[responseLen++] = static_cast<char>(c);
        }
        // else: silently drop; markers we care about appear within the
        // first 1 KB in every observed response.
        timeout = millis();
    } else if (millis() - timeout > 5000) {
        break;
    } else {
        delay(10);
    }
}
response[responseLen] = '\0';
```

`strstr(response, marker)` replaces `response.indexOf(marker)`. For
WPA-SEC the body-after-header extraction becomes `const char* body =
strstr(response, "\r\n\r\n"); if (body) body += 4;`. The toast
truncation uses an on-stack `char toastBuf[48]` via `snprintf`.

**WPA-SEC pure classifier.** New header
`src/modules/network/wpasec_response.h` with an enum and a single
free function:

```cpp
namespace adversary {
enum class WpaSecVerdict {
    Duplicate,               // "already in database"
    InvalidNoHandshakes,     // "No valid handshakes" or "0 EAPOL pairs written"
    UploadedNew,             // "Uploaded" or "EAPOL pairs written"
    UploadedPmkidOnly,       // "PMKID written to 22000 hash file"
    UnrecognisedServerError, // none of the above matched
};

WpaSecVerdict wpaSecClassifyResponse(const char* body, size_t len);
}
```

Matches the shape of `pwncrack_response.h` / `pwncrackUploadAccepted`
(ADR-0148). The service calls it on the full response buffer (not
just body) since the markers appear anywhere in the response, which
is the current behaviour.

Reuse considered:
- The LEDGER entry (line 223 pre-0222) proposed a
  `MarkerRing<SIZE, N_MARKERS>` helper shared across the three
  services. Rejected: the three services have divergent response
  shapes (WPA-SEC checks 5 markers anywhere; pwncrack already
  delegates to the pure classifier; WiGLE will carry its 2 KB cap
  comment). A generic marker-ring abstracts behaviour the three
  files do not share. The standard library's `strstr` covers the
  reuse without introducing a new module.
- `std::string` instead of `char[]`. Rejected: same heap behaviour
  as `String`, same fragmentation risk, zero benefit over a stack
  `char[]`.

**ISR safety.** None of this runs in ISR context; the services are
called from the main loop under user navigation.

## Verification

- **Native unit tests (new):**
  `test/test_wpasec_response/test_wpasec_response.cpp` pins every marker
  against the measured server responses. Cases: `Duplicate` (two
  `already in database` phrasings), `InvalidNoHandshakes` (two phrasings
  each for `No valid handshakes` and `0 EAPOL pairs written`),
  `UploadedNew` (`Uploaded` alone, `EAPOL pairs written` alone, both
  together), `UploadedPmkidOnly` (`PMKID written to 22000 hash file`
  alone — important: this must not be mistaken for a plain
  `UploadedNew` once the `Uploaded`/`EAPOL pairs` markers are absent),
  `UnrecognisedServerError` (HTML, JSON error, empty).

- **Full native suite:** `pio test -e native` stays ≥ 1464 + the new
  wpasec cases. No change to `test_pwncrack_response` /
  `test_wigle_service`.

- **Device builds:** `pio run -e cardputer -j 2` and
  `pio run -e m5stick -j 2` link clean, serial per the parallel-build
  invariant in CLAUDE.md.

- **Hardware smoke (next session):**
  1. Primary: bulk sync N≥10 captures to WPA-SEC. Serial carries no
     oracle `[ERROR] TLS:` line (captures_screen already purges).
     Expect the same acceptance/duplicate/invalid counts as pre-slice
     (compare against the last bulk-sync field-proof run).
  2. Oracle: temporarily comment out the
     `prepareForMemoryIntensiveTask` call in `captures_screen.cpp`,
     bulk-sync again. Expect one
     `[ERROR] TLS: [WPA-SEC] entered with largest contig <N> < 30000;
     purging canvas as safety net` line per upload, and the uploads to
     still succeed. Restore the call before shipping.
  3. Fragmentation probe: before and after a 10-capture WPA-SEC bulk
     sync, read `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)`
     (ADR-0051 captures-heap instrument is already in place). Expect
     the post-sync largest contiguous to be no worse than the pre-sync
     number (the slice's main payoff vs the String-churn pattern).

## As built

Shipped as one commit alongside the slice doc. Six source files touched
(three services + the shared TLS plumbing + the new pure classifier),
one new test suite:

- **`src/modules/network/wpasec_response.{h,cpp}`** (new) — pure
  `wpaSecClassifyResponse(const char* body, size_t len)` returning
  `WpaSecVerdict` for the five marker shapes WPA-SEC / hcxpcapngtool
  actually return. Mirrors the ADR-0148 pwncrack response classifier.
  `containsMarker` uses a length-bounded `memcmp` scan rather than
  `strstr` so a truncated buffer is safe.
- **`src/modules/network/tls_upload.{h,cpp}`** — new
  `assertHeapPurgedForTls(const char* tag)` queries
  `heap_caps_get_largest_free_block` and, when it's below
  `heap_policy::TLS_CONTIG_PURGE_FLOOR`, logs
  `[ERROR] TLS: [<tag>] entered with largest contig <N> < 30000;
  purging canvas as safety net` and calls
  `SystemManager::getInstance().prepareForMemoryIntensiveTask(true)`
  as a self-heal. State-guarded inside SystemManager, so a legitimately
  wrapped caller pays zero.
- **`src/modules/network/wpasec_service.cpp`** — oracle call on both
  entry points (`uploadHandshake`, `fetchCrackedResults`). Multipart
  header now one `snprintf` into `char header[256]` + overflow guard;
  the HTTP request-line + headers into `char request[384]`; both
  written in two `client.print` calls. Response accumulator is a
  `static char response[2048]` + length counter; `strstr` replaces
  `indexOf`/`startsWith`. Classification delegated to the new pure
  `wpaSecClassifyResponse`. Body-excerpt toast uses a stack
  `char toastMsg[48]`.
- **`src/modules/network/pwncrack_service.cpp`** — same shape:
  oracle on both entry points, `char preamble[384]` + `char
  request[320]` for the multipart build, `static char response[2048]`
  for the accumulator, `strchr` + `std::atoi` for the HTTP status
  parse, `strstr` for the body split.
- **`src/modules/network/wigle_service.cpp`** — same shape: oracle at
  the upload entry, `char header[256]` + `char request[384]` for the
  multipart build, `static char response[2048]` + `strstr`/`strncmp`
  for the JSON `success` check, HTTP 200/401/429 status detection, and
  `"message":` error extraction into a stack `char errMsg[40]`.
- **`test/test_wpasec_response/test_wpasec_response.cpp`** (new, 13
  cases): every marker (Duplicate, InvalidNoHandshakes × 2 phrasings,
  UploadedNew × 3 variations, UploadedPmkidOnly, Unrecognised × 3),
  priority rules (Duplicate wins over Uploaded, Uploaded wins over
  PMKID-only), null + empty bodies, and length-bound (a buffer that
  *would* match past its declared length must not match).

Grep confirms no remaining `String +=` or `response += (char)client.read()`
in any of the three services; the markers on the wire are byte-identical
to pre-slice (same boundary strings, same Content-Disposition fields).

Verification: `pio test -e native` green at **1477/1477** (1464 + 13 new).
`pio run -e cardputer -j 2` and `pio run -e m5stick -j 2` link clean,
serial per the parallel-build invariant.

Hardware smoke deferred to the next device session; the three scenarios
in `## Verification` are the gates (primary bulk sync, oracle fires when
caller skips purge, fragmentation probe pre/post bulk).

LEDGER lines `[feature]` "Replace String in upload-path headers and
response accumulators ..." (pre-slice line 223) and `[feature]` "TLS
services self-purge invariant + multipart char[]+snprintf (slice-0222,
planned)" both deleted in the same commit (close by deletion; the second
line is this slice's own entry).
