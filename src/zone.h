/* Zone plane (#65): the datagrams a device sends that are not relayed to
 * the server, and the one kind of them the bridge answers itself.
 * Hardware independent, no allocation; tested on the host
 * (tests/host/test_zone.c, tests/host/test_link.c). Radio task only
 * (src/link.c).
 *
 * The zone plane is the "?lid=" traffic: both IPv6 endpoints compressed
 * against 6LoWPAN context 0, aaaa::/64 (freedo docs/PROTOCOL.md:1686-1692,
 * tado/coap.go:26-42). A device pushes each change of its zone state and
 * its measures as a CON PUT z/s?lid=N or z/p?lid=N to the endpoints of its
 * z/extui record, one of which is the bridge's own context-0 address
 * aaaa::<our IID> (freedo tado/build_extui.go:12-20,120-129). The device
 * shows its sync icon until every push has had a 2.xx or 4.04 (CappyT/
 * freedo#52). The stock bridge answers such a push itself with an empty
 * piggybacked 2.04 under context 0, about 1 s later behind a short CSL
 * train, and does not relay it to the server [V: SDR on channel 26 and the
 * P8.2 captures, issue #65]. freedo does the same (tado/emu.go:1196-1209,
 * BuildContextAck at tado/coap.go:518-537).
 *
 * zone_inspect() describes one such datagram for the log and decides
 * whether it gets that answer; zone_build_ack() builds the answer. The
 * answer is due only when all of these hold:
 *   - UDP to port 5683, both addresses under context 0 (no multicast);
 *   - the IPv6 destination is our own context-0 address, aaaa::<our IID>
 *     (the L2 destination is ours already: src/link.c on_data());
 *   - the IPv6 source is the L2 sender itself (its IID elided, or inline
 *     and equal to the sender's), because the answer goes back to the L2
 *     sender with both IIDs elided;
 *   - a CoAP CON request, PUT or POST, to Uri-Path z/s, z/p or z/cpe (any
 *     Uri-Query: "lid=N");
 *   - the sender is a member of our network (src/members.h; the caller
 *     says so).
 * Everything else, NON requests included, gets no answer and is only
 * logged. Nothing of the zone plane goes to the server. */
#ifndef ZONE_H
#define ZONE_H

#include "lowpan.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ZONE_PORT_COAP 5683u

/* Uri-Path and Uri-Query as the log shows them ("z/s?lid=3"), cut to fit. */
#define ZONE_URI_MAX 40u

enum zone_verdict {
    ZONE_ANSWER,     /* an empty 2.04 is due: zone_build_ack() */
    ZONE_NOT_UDP,    /* ICMPv6 or another next header */
    ZONE_NOT_CTX0,   /* not context 0 on both ends (link-local, multicast) */
    ZONE_NOT_OWN,    /* the IPv6 destination is another node */
    ZONE_NOT_SENDER, /* the IPv6 source is not the L2 sender */
    ZONE_NOT_PORT,   /* UDP destination port is not 5683 */
    ZONE_NOT_COAP,   /* no CoAP message */
    ZONE_NOT_CON,    /* NON, ACK or RST */
    ZONE_NOT_METHOD, /* a CON that is not PUT or POST */
    ZONE_NOT_PATH,   /* not z/s, z/p or z/cpe */
    ZONE_NOT_MEMBER, /* the sender is not a member of our network */
    /* Set by the link layer after ZONE_ANSWER. */
    ZONE_QUEUED,     /* the answer is queued with the coordinator */
    ZONE_QUEUE_FULL, /* no job free: no answer, the device sends the push again */
    ZONE_NOT_PEER,   /* channel-26 build only: not the named spare (src/txgate.h rule 6) */
    ZONE_BUILD_FAILED,
    ZONE_VERDICT_COUNT,
};

/* Context of one address for the log. */
enum zone_addr { ZONE_ADDR_LL, ZONE_ADDR_CTX0, ZONE_ADDR_MCAST, ZONE_ADDR_OTHER };

/* One datagram, as the log line shows it. No payload and no key; the
 * token is kept only for the answer and never logged. */
struct zone_note {
    enum zone_verdict verdict;
    uint16_t          dgram_len;
    enum zone_addr    src, dst;
    bool              dst_own;     /* the IPv6 destination's IID is ours */
    bool              udp;         /* sport, dport valid */
    uint8_t           next_header; /* when not UDP (LOWPAN_NH_*; 0 if compressed) */
    uint16_t          sport, dport;
    bool              coap; /* type .. uri valid */
    uint8_t           type, code, tkl;
    uint16_t          mid;
    uint8_t           token[8];
    char              uri[ZONE_URI_MAX];
    uint16_t          answer_id; /* with ZONE_QUEUED: the coordinator's datagram id */
};

/* Describes the datagram dg (dl bytes, from the plaintext of a Data frame
 * that src_wire sent to own_wire, reassembled if it came in fragments) and
 * decides its verdict. member: the sender is a member of our network. */
void zone_inspect(const uint8_t    *dg,
                  size_t            dl,
                  const uint8_t     src_wire[8],
                  const uint8_t     own_wire[8],
                  bool              member,
                  struct zone_note *n);

/* The answer to a datagram zone_inspect() found ZONE_ANSWER: the CoAP ACK
 * 2.04 with the request's Message ID and token, Content-Format 42 and no
 * payload (src/coap.h coap_reply(), as stock answers), in a context-0
 * datagram from own_wire to dst_wire (the request's L2 sender) with the
 * UDP ports swapped (lowpan_build_udp_ctx0()). At most ZONE_ACK_MAX bytes,
 * one Data frame. Returns its length, or 0 if n is not ZONE_ANSWER or cap
 * is too small. */
#define ZONE_ACK_MAX (LOWPAN_CTX0_HDR_LEN + 4u + 8u + 2u)
size_t zone_build_ack(const struct zone_note *n,
                      const uint8_t           own_wire[8],
                      const uint8_t           dst_wire[8],
                      uint8_t                *out,
                      size_t                  cap);

/* The log line's text after "rx: dgram not relayed: " (src/radio_rx.c),
 * at most ZONE_TEXT_MAX - 1 characters, always terminated. No address, no
 * payload, no token, no key. */
#define ZONE_TEXT_MAX \
    160u /* with the 23-character prefix, within the 191 of a log line (src/log.c) */
void zone_note_text(const struct zone_note *n, char *out, size_t cap);

#endif
