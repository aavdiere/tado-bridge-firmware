#ifndef CLOUD_GUARD_H
#define CLOUD_GUARD_H

/* What the bridge refuses from tado's cloud in tado mode (SERVER_MODE=tado,
 * P8.1 stage 2, #46; docs/direct-cloud-plan.md "Stage 2"). Hardware
 * independent, tested on the host (tests/host/test_cloud_guard.c);
 * src/session.c and src/tls.c use it only under `#if SERVER_MODE_TADO`, and
 * the tanoclo build does not compile it (cmake/CMakeLists.txt).
 *
 * In tanoclo mode the bridge talks to tanoclo, which knows only the devices
 * paired with this bridge, and, when it proxies to the cloud, drops every
 * firmware message itself (tanoclo/ws-server/lib/proxy-manager.js:274-306).
 * In tado mode nobody stands in between, so the bridge does both:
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
 *   2. Our network only (owner decision 2, 2026-12-10): a downlink for a
 *      device is relayed only if that device is one of our network, which
 *      the bridge knows only by evidence of this boot: it sent us a frame
 *      that opened under our network key (a relayed uplink, src/link.c
 *      LINK_RX_FORWARDED), or it just paired with us (a joiner report,
 *      src/pair_found.h). Only a device given our key can do either. The
 *      bridge keeps no device list in flash, so after a restart a device
 *      is not ours again until its next uplink. The cloud resent its
 *      confirmable d/rfkey for about 96 s (stage 0) [V]; a device's
 *      downlink probably alike [I].
 *   3. Certificate expiry: cloud_guard_expired(), for src/tls.c. */

#include "coap.h"

#include <stdbool.h>
#include <stddef.h>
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

/* --- 2. Devices of our network ------------------------------------------------ */
/* As many as the relay keeps (RELAY_PEERS, the owner's 16 devices,
 * docs/design.md); src/session.c checks they agree. */
#define CLOUD_GUARD_MEMBERS 16u

struct cloud_members {
    bool     used[CLOUD_GUARD_MEMBERS];
    uint8_t  iid[CLOUD_GUARD_MEMBERS][8]; /* interface identifier of fe80::/64 */
    uint32_t heard_ms[CLOUD_GUARD_MEMBERS];
};

void cloud_members_init(struct cloud_members *s);

/* ipv6 (a link-local address, fe80::/64) opened under our key or paired
 * with us: a member from now on. When the set is full, the member heard
 * longest ago leaves it (never with 16 devices or fewer). Any other
 * address is ignored. */
void cloud_members_heard(struct cloud_members *s, const uint8_t ipv6[16], uint32_t now_ms);

/* ipv6 is a member (link-local, its identifier in the set). */
bool cloud_members_has(const struct cloud_members *s, const uint8_t ipv6[16]);

/* --- Decisions ------------------------------------------------------------------ */
enum cloud_down {
    CLOUD_DOWN_RELAY,    /* to the radio, as in tanoclo mode */
    CLOUD_DOWN_FIRMWARE, /* firmware path: not relayed (rule 1) */
    CLOUD_DOWN_NOT_OURS, /* the device is not one of our network: not relayed (rule 2) */
};

/* A downlink frame from the cloud for the device at ipv6 (the caller has
 * already found it a device address, not ours) carrying m. Firmware first,
 * so that no device, ours or not, gets one. */
enum cloud_down cloud_guard_downlink(const struct cloud_members *s,
                                     const uint8_t               ipv6[16],
                                     const struct coap_msg      *m);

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
