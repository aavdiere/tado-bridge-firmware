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
 * logged. Nothing of the zone plane goes to the server.
 *
 * Relay (#65 step 3): a device addresses its zone peer's own context-0
 * address and uses the bridge as the L2 next hop; the bridge forwards the
 * datagram to that peer, as stock does (IPv6 forwarding, hop limit minus
 * one, freedo docs/PROTOCOL.md "Zone owner, measure and state pushes") and
 * freedo does (tado/emu.go relayZone, buildZoneHop, queueZoneHop;
 * tado/build_coap.go BuildZoneRelay). zone_relay_target() and
 * zone_relay_build() decide and build the hop for a datagram zone_inspect()
 * found for another node; it is forwarded only when all of these hold:
 *   - UDP, both addresses context 0, the destination another node's own
 *     context-0 address whose IID is a tado node's (freedo wireFromIID);
 *   - the IPv6 source is the L2 sender itself, so nothing that was
 *     forwarded once (its source is not its L2 sender) and nothing of ours
 *     goes round again, and the destination is not the sender;
 *   - a CoAP message (freedo forwards CoAP only), hop limit above 1;
 *   - the sender and the destination are members of our network (the
 *     caller says so);
 *   - an inline UDP checksum is right (freedo refuses one it cannot
 *     reproduce), and the hop fits one Data frame (freedo: the relay path
 *     does not fragment; stock would).
 * The hop keeps the Message ID, token, options and payload and the ports,
 * the source IID goes inline, the hop limit is one less (freedo writes 63:
 * every device sends 64). struct zone_hops (below) keeps the hops in flight,
 * so that a copy of a datagram still queued for the same destination is not
 * queued again (freedo queueZoneHop collapses the same origin, type, code
 * and Message ID). */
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
    /* Relay (#65 step 3), from zone_relay_build() after ZONE_NOT_OWN. */
    ZONE_RELAY,            /* forward it: the hop is built */
    ZONE_RELAY_NOT_TADO,   /* the destination's IID is not a tado node's */
    ZONE_RELAY_SELF,       /* the destination is the sender */
    ZONE_RELAY_HOP,        /* hop limit 1 or less */
    ZONE_RELAY_NOT_MEMBER, /* the destination is not a member */
    ZONE_RELAY_CKSUM,      /* the inline UDP checksum is wrong */
    ZONE_RELAY_TOO_LARGE,  /* the hop does not fit one Data frame */
    /* Set by the link layer after ZONE_RELAY. */
    ZONE_RELAYED,       /* queued with the coordinator as datagram answer_id */
    ZONE_RELAY_DUP,     /* a copy is still queued for the destination: not again */
    ZONE_RELAY_FULL,    /* no hop slot or no job free */
    ZONE_RELAY_OFF,     /* channel-26 build: nothing is forwarded */
    ZONE_RELAY_AIRTIME, /* airtime over AIRTIME_ADMIT_HIGH_US: no new hop (#65 review L4) */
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
    uint16_t          answer_id; /* with ZONE_QUEUED, ZONE_RELAYED: the coordinator's datagram id */
    /* For another node (ZONE_NOT_OWN and the relay verdicts): its IID and
     * the hop limit the datagram came with. */
    uint8_t target_iid[8];
    uint8_t hop_limit;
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

/* --- Relay (#65 step 3) ------------------------------------------------------ */
/* After zone_inspect() found ZONE_NOT_OWN: the destination's wire address,
 * if its IID is a tado node's (the caller then asks whether it is a
 * member). False otherwise. */
bool zone_relay_target(const struct zone_note *n, uint8_t target_wire[8]);

/* Decides whether the datagram dg (dl bytes, the one zone_inspect() read,
 * from src_wire) is forwarded to target_wire (from zone_relay_target(), or
 * anything if that was false) and builds the hop into out: sets n->verdict
 * to ZONE_RELAY and returns the hop's length (at most LOWPAN_FRAME_MAX), or
 * to the reason it is not forwarded and returns 0. Does nothing (0) unless
 * n->verdict is ZONE_NOT_OWN. src_member, target_member: the sender and the
 * destination are members of our network. */
size_t zone_relay_build(struct zone_note *n,
                        const uint8_t    *dg,
                        size_t            dl,
                        const uint8_t     src_wire[8],
                        const uint8_t     target_wire[8],
                        bool              src_member,
                        bool              target_member,
                        uint8_t          *out,
                        size_t            cap);

/* The hops queued and not yet reported final, to collapse copies. */
#define ZONE_HOPS         16u
#define ZONE_HOPS_PER_DST 8u /* freedo maxZoneHopsPerTarget (tado/emu.go:51) */
struct zone_hop {
    bool     used;
    uint8_t  origin[8], target[8]; /* wire addresses */
    uint8_t  type, code;
    uint16_t mid;
};
struct zone_hops {
    struct zone_hop h[ZONE_HOPS];
};
enum zone_hop_take {
    ZONE_HOP_NEW,  /* *slot taken for it */
    ZONE_HOP_COPY, /* the same origin, destination, type, code and MID is in flight */
    ZONE_HOP_FULL, /* no slot, or ZONE_HOPS_PER_DST for this destination already */
};
void               zone_hops_init(struct zone_hops *t);
enum zone_hop_take zone_hop_take(struct zone_hops       *t,
                                 const uint8_t           origin[8],
                                 const uint8_t           target[8],
                                 const struct zone_note *n,
                                 unsigned               *slot);
void               zone_hop_release(struct zone_hops *t, unsigned slot);

/* The log line's text after "rx: dgram not relayed: " (src/radio_rx.c),
 * at most ZONE_TEXT_MAX - 1 characters, always terminated. No address, no
 * payload, no token, no key. */
#define ZONE_TEXT_MAX \
    160u /* with the 23-character prefix, within the 191 of a log line (src/log_fmt.h) */
void zone_note_text(const struct zone_note *n, char *out, size_t cap);

#endif
