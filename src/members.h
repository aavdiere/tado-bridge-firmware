#ifndef MEMBERS_H
#define MEMBERS_H

/* The devices of our network, and the check every downlink for a device
 * passes before it reaches the radio task's queue, in both server modes
 * (owner decision 2, 2026-12-10, for tado mode, P8.1 stage 2, #46; owner
 * decision 2026-12-10 "relay filter" for tanoclo mode too;
 * docs/design.md "Downlinks to our own network only"). Hardware
 * independent, tested on the host in both modes (tests/host/test_members.c,
 * built as test_members and test_members_tado); src/session.c uses it in
 * the net task.
 *
 * A downlink for a device is relayed only if that device is one of our
 * network, which the bridge knows only by evidence of this boot: it sent
 * us a frame that opened under our network key (a relayed uplink,
 * src/link.c LINK_RX_FORWARDED: the uplink queue is filled only after
 * mac_open_data() under the network key), or it just paired with us (a
 * joiner report, src/pair_found.h). Only a device given our key can do
 * either. Since #61 the same evidence also goes to the device list in
 * flash (src/devlist.h), and at boot both tasks' sets start from it, so a
 * device listed before a restart is ours at once; without the list (a
 * device first heard less than DEVLIST_GAP_MS before the restart, a full
 * list, no flash) it is not ours again until its next uplink (the spare
 * reports about every 12 min [I], src/report.h).
 *
 * In tado mode the check also refuses firmware first (src/cloud_guard.h
 * rule 1), so that no device, ours or not, gets one; tanoclo mode has no
 * firmware rule here (tanoclo's proxy filters firmware itself,
 * tanoclo/ws-server/lib/proxy-manager.js:274-306). */

#include "coap.h"

#include <stdbool.h>
#include <stdint.h>

/* As many as the relay keeps (RELAY_PEERS, the owner's 64 devices,
 * docs/any-device-plan.md); src/session.c checks they agree. */
#define MEMBERS_MAX 64u

struct members {
    bool     used[MEMBERS_MAX];
    uint8_t  iid[MEMBERS_MAX][8]; /* interface identifier of fe80::/64 */
    uint32_t heard_ms[MEMBERS_MAX];
};

void members_init(struct members *s);

/* ipv6 (a link-local address, fe80::/64) opened under our key or paired
 * with us: a member from now on. When the set is full, the member heard
 * longest ago leaves it (never with MEMBERS_MAX devices or fewer). Any other
 * address is ignored. */
void members_heard(struct members *s, const uint8_t ipv6[16], uint32_t now_ms);

/* The same, and true with left set to the interface identifier of the
 * member that had to leave the full set for ipv6, if one did (the radio
 * task forgets its z/extui state, src/extui.h extui_forget(), fw-reviewer
 * nit 2 of #65). */
bool members_heard_left(struct members *s,
                        const uint8_t   ipv6[16],
                        uint32_t        now_ms,
                        uint8_t         left[8]);

/* ipv6 is a member (link-local, its identifier in the set). */
bool members_has(const struct members *s, const uint8_t ipv6[16]);

enum members_down {
    MEMBERS_DOWN_RELAY,    /* to the radio task's queue */
    MEMBERS_DOWN_FIRMWARE, /* tado mode only: a firmware path, not relayed */
    MEMBERS_DOWN_NOT_OURS, /* the device is not one of our network: not relayed */
};

/* A downlink frame from the server for the device at ipv6 (the caller has
 * already found it a device address, not ours) carrying m. Tado mode
 * (SERVER_MODE_TADO, src/server_mode.h): firmware first
 * (cloud_guard_fw_path()), then membership. Tanoclo mode: membership only. */
enum members_down
members_downlink(const struct members *s, const uint8_t ipv6[16], const struct coap_msg *m);

#endif
