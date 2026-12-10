#ifndef CLOUD_GUARD_H
#define CLOUD_GUARD_H

/* What the bridge refuses from tado's cloud in tado mode (SERVER_MODE=tado,
 * P8.1 stage 2, #46; docs/direct-cloud-plan.md "Stage 2"). Hardware
 * independent, tested on the host (tests/host/test_cloud_guard.c);
 * src/session.c, src/members.c and src/tls.c use it only under
 * `#if SERVER_MODE_TADO`, and the tanoclo build does not compile it
 * (cmake/CMakeLists.txt).
 *
 * In tanoclo mode the bridge talks to tanoclo, which, when it proxies to the
 * cloud, drops every firmware message itself
 * (tanoclo/ws-server/lib/proxy-manager.js:274-306). In tado mode nobody
 * stands in between, so the bridge does it:
 *
 *   1. Firmware (owner decision 3, 2026-12-10): a message whose Uri-Path is
 *      a firmware path (cloud_guard_fw_path()) gets no action. To the
 *      bridge (d/fw, fw/rq, our own b/fw, ...): no answer, nothing done;
 *      for a device: not relayed; from a device: not sent to the cloud.
 *      The same paths and both directions as the proxy's filter, so the
 *      cloud sees what it saw through the proxy in stage 0. No answer
 *      rather than a CoAP error: the cloud gave up a CON nobody answered
 *      after 5 sends and kept the session (d/rfkey through the proxy,
 *      stage 0, docs/direct-cloud-plan.md) [V], and the bridge has never
 *      answered d/fw or fw/rq [V from code]; what a refusal code would make
 *      it do was never seen [I].
 *   2. Our network only (owner decision 2, 2026-12-10): in src/members.h
 *      since it applies in both server modes (owner decision 2026-12-10,
 *      relay filter); in tado mode members_downlink() applies rule 1
 *      first.
 *   3. Certificate expiry: cloud_guard_expired(), for src/tls.c. */

#include "coap.h"

#include <stdbool.h>
#include <stdint.h>

/* --- 1. Firmware paths ------------------------------------------------------- */
/* The Uri-Path, segments joined with '/', is a firmware path: exactly the
 * proxy's rule (proxy-manager.js:290-296: "d/fw", ends with "/fw",
 * contains "/fw/", contains "fw/rq", starts with "fw/"; never if it
 * contains "fw/state", so the bridge's PUT d/<IB>/fw/state still goes),
 * and also the lone path "fw". A path too long to join in
 * CLOUD_GUARD_PATH_MAX bytes counts as one (refused: no tado path seen
 * comes near it). No Uri-Path (an answer): not one. */
#define CLOUD_GUARD_PATH_MAX 128u
bool cloud_guard_fw_path(const struct coap_msg *m);

/* --- 3. Certificate expiry ---------------------------------------------------- */
/* A certificate whose notAfter is the given UTC date and time (as mbedTLS
 * parses it: year, month 1-12, ...) has expired at now_unix, the time the
 * cloud gave in an earlier session of this boot (src/session.h
 * session_unix_time()). Only expiry, not notBefore: the bridge's clock can
 * only fall behind (no RTC, the tick count wraps after 49.7 days without a
 * new time), which makes this test let more through, never less, whereas a
 * notBefore test could refuse a newly issued certificate. A date mbedTLS
 * could not have parsed (year before 1970 or after 9999, month or day out
 * of range) counts as expired. */
bool cloud_guard_expired(int year, int mon, int day, int hour, int min, int sec, uint32_t now_unix);

#endif
