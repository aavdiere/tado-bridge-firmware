/* Zone plane (#65). See zone.h.
 *
 * The answer is ported from freedo: tado/emu.go handleCoAP (the context-0
 * branch, :1082-1090 and :1196-1209) and tado/coap.go BuildContextAck
 * (:518-537). The relay (#65 step 3) is ported from freedo tado/emu.go
 * relayZone (:2229-2257), buildZoneHop (:2294-2313), queueZoneHop
 * (:2315-2355, the collapse of copies) and wireFromIID (:2211-2227), and
 * tado/build_coap.go BuildZoneRelay (:142-191), freedo f6ded80.
 * Copyright 2026 The freedo contributors. Licensed under the Apache License,
 * Version 2.0; see https://www.apache.org/licenses/LICENSE-2.0. Changes for
 * this project: C, no allocation; answered only for a CON PUT or POST to
 * z/s, z/p or z/cpe from a member (freedo answers every context-0 CON
 * request addressed to it, GET with a 2.05 from its zone cache); no zone
 * cache or fan-out; the relay forwards only between members, from the L2
 * sender itself, writes the hop limit it got minus one (freedo: 63), and
 * neither puts ACKs ahead of queued hops nor lets a newer hop replace an
 * older one (the coordinator's queue is FIFO); the log line is this
 * project's own. */
#include "zone.h"

#include "coap.h"

#include <stdio.h>
#include <string.h>

#define COAP_OPT_URI_QUERY 15u

static enum zone_addr addr_kind(const struct lowpan_addr *a, bool mcast) {
    if (mcast) {
        return ZONE_ADDR_MCAST;
    }
    return a->ctx == LOWPAN_CTX_STATELESS ? ZONE_ADDR_LL
           : a->ctx == 0                  ? ZONE_ADDR_CTX0
                                          : ZONE_ADDR_OTHER;
}

/* The IID an address stands for: inline, or the L2 address's. */
static void addr_iid(const struct lowpan_addr *a, const uint8_t l2_wire[8], uint8_t iid[8]) {
    if (a->has_iid) {
        memcpy(iid, a->iid, 8);
    } else {
        lowpan_iid_from_wire(l2_wire, iid);
    }
}

/* Uri-Path segments joined with '/', then '?' and the Uri-Query ones joined
 * with '&'; printable ASCII only, cut at cap - 1. */
static void uri_text(const struct coap_msg *m, char *out, size_t cap) {
    size_t n = 0;
    out[0]   = '\0';
    for (unsigned pass = 0; pass < 2u; pass++) {
        unsigned       want  = pass == 0 ? COAP_OPT_URI_PATH : COAP_OPT_URI_QUERY;
        char           sep   = pass == 0 ? '/' : '&';
        bool           first = true;
        size_t         pos   = 0, vlen;
        unsigned       num   = 0;
        const uint8_t *val;
        while (coap_next_option(m, &pos, &num, &val, &vlen)) {
            if (num != want) {
                continue;
            }
            char lead = first ? (pass == 0 ? '\0' : '?') : sep;
            first     = false;
            if (lead != '\0' && n + 1u < cap) {
                out[n++] = lead;
            }
            for (size_t i = 0; i < vlen && n + 1u < cap; i++) {
                char c   = (char)val[i];
                out[n++] = (c >= 0x20 && c < 0x7F) ? c : '?';
            }
        }
    }
    out[n] = '\0';
}

static bool zone_path(const struct coap_msg *m) {
    return coap_path_is(m, "z/s") || coap_path_is(m, "z/p") || coap_path_is(m, "z/cpe");
}

void zone_inspect(const uint8_t    *dg,
                  size_t            dl,
                  const uint8_t     src_wire[8],
                  const uint8_t     own_wire[8],
                  bool              member,
                  struct zone_note *n) {
    memset(n, 0, sizeof *n);
    n->dgram_len = (uint16_t)(dl > UINT16_MAX ? UINT16_MAX : dl);
    n->src = n->dst = ZONE_ADDR_OTHER;

    struct lowpan_udp u;
    if (!lowpan_parse_udp(dg, dl, &u)) {
        struct lowpan_iphc h;
        if (lowpan_parse_iphc(dg, dl, &h)) {
            n->src         = addr_kind(&h.src, false);
            n->dst         = addr_kind(&h.dst, h.dst_multicast);
            n->next_header = h.nh_compressed ? 0u : h.next_header;
            if (!h.dst_multicast && n->dst != ZONE_ADDR_OTHER) {
                uint8_t iid[8], own_iid[8];
                addr_iid(&h.dst, own_wire, iid);
                lowpan_iid_from_wire(own_wire, own_iid);
                n->dst_own = memcmp(iid, own_iid, 8) == 0;
            }
        }
        n->verdict = ZONE_NOT_UDP;
        return;
    }
    n->udp   = true;
    n->sport = u.sport;
    n->dport = u.dport;
    n->src   = addr_kind(&u.ip.src, false);
    n->dst   = addr_kind(&u.ip.dst, u.ip.dst_multicast);
    uint8_t own_iid[8], iid[8];
    lowpan_iid_from_wire(own_wire, own_iid);
    if (!u.ip.dst_multicast && n->dst != ZONE_ADDR_OTHER) {
        /* An elided destination IID is the L2 destination's: ours. */
        addr_iid(&u.ip.dst, own_wire, iid);
        n->dst_own = memcmp(iid, own_iid, 8) == 0;
    }

    struct coap_msg m;
    if (u.payload_len >= 4u && coap_parse(u.payload, u.payload_len, &m)) {
        n->coap = true;
        n->type = m.type;
        n->code = m.code;
        n->mid  = m.mid;
        n->tkl  = m.tkl;
        memcpy(n->token, m.token, m.tkl);
        uri_text(&m, n->uri, sizeof n->uri);
    }

    if (n->src != ZONE_ADDR_CTX0 || n->dst != ZONE_ADDR_CTX0) {
        n->verdict = ZONE_NOT_CTX0;
        return;
    }
    if (!n->dst_own) {
        /* Another node's address: its IID is inline (an elided one is the
         * L2 destination's, ours). For the relay (zone_relay_build()). */
        addr_iid(&u.ip.dst, own_wire, n->target_iid);
        n->hop_limit = u.ip.hop_limit;
        n->verdict   = ZONE_NOT_OWN;
        return;
    }
    uint8_t sender_iid[8];
    lowpan_iid_from_wire(src_wire, sender_iid);
    addr_iid(&u.ip.src, src_wire, iid);
    if (memcmp(iid, sender_iid, 8) != 0) {
        n->verdict = ZONE_NOT_SENDER;
        return;
    }
    if (u.dport != ZONE_PORT_COAP) {
        n->verdict = ZONE_NOT_PORT;
        return;
    }
    if (!n->coap) {
        n->verdict = ZONE_NOT_COAP;
        return;
    }
    if (m.type != COAP_CON) {
        n->verdict = ZONE_NOT_CON;
        return;
    }
    if (m.code != COAP_PUT && m.code != COAP_POST) {
        n->verdict = ZONE_NOT_METHOD;
        return;
    }
    if (!zone_path(&m)) {
        n->verdict = ZONE_NOT_PATH;
        return;
    }
    n->verdict = member ? ZONE_ANSWER : ZONE_NOT_MEMBER;
}

size_t zone_build_ack(const struct zone_note *n,
                      const uint8_t           own_wire[8],
                      const uint8_t           dst_wire[8],
                      uint8_t                *out,
                      size_t                  cap) {
    if (n->verdict != ZONE_ANSWER || n->tkl > 8u) {
        return 0;
    }
    const struct coap_msg req = {.type = COAP_CON, .tkl = n->tkl, .mid = n->mid, .token = n->token};
    uint8_t               ack[COAP_REPLY_MAX];
    size_t                al = coap_reply(&req, COAP_CHANGED, ack, sizeof ack);
    if (al == 0) {
        return 0;
    }
    /* The answer's ports are the request's, swapped. */
    return lowpan_build_udp_ctx0(out, cap, own_wire, dst_wire, n->dport, n->sport, ack, al);
}

/* --- Relay (#65 step 3) ------------------------------------------------------ */
bool zone_relay_target(const struct zone_note *n, uint8_t target_wire[8]) {
    if (n->verdict != ZONE_NOT_OWN) {
        return false;
    }
    static const uint8_t tado_tail[3] = {0xC5, 0x1B, 0x00}; /* mac_eui_suffix */
    lowpan_wire_from_iid(n->target_iid, target_wire);
    return memcmp(target_wire + 5, tado_tail, 3) == 0;
}

size_t zone_relay_build(struct zone_note *n,
                        const uint8_t    *dg,
                        size_t            dl,
                        const uint8_t     src_wire[8],
                        const uint8_t     target_wire[8],
                        bool              src_member,
                        bool              target_member,
                        uint8_t          *out,
                        size_t            cap) {
    if (n->verdict != ZONE_NOT_OWN) {
        return 0;
    }
    uint8_t           tw[8];
    struct lowpan_udp u;
    if (!zone_relay_target(n, tw) || memcmp(tw, target_wire, 8) != 0) {
        n->verdict = ZONE_RELAY_NOT_TADO;
        return 0;
    }
    if (!lowpan_parse_udp(dg, dl, &u)) { /* zone_inspect() read it as UDP */
        n->verdict = ZONE_NOT_UDP;
        return 0;
    }
    /* The source must be the L2 sender: a forwarded datagram never comes
     * back to be forwarded again, and nothing of ours is forwarded. */
    uint8_t sender_iid[8], src_iid[8];
    lowpan_iid_from_wire(src_wire, sender_iid);
    addr_iid(&u.ip.src, src_wire, src_iid);
    if (memcmp(src_iid, sender_iid, 8) != 0) {
        n->verdict = ZONE_NOT_SENDER;
        return 0;
    }
    if (memcmp(target_wire, src_wire, 8) == 0) {
        n->verdict = ZONE_RELAY_SELF;
        return 0;
    }
    if (!n->coap) {
        n->verdict = ZONE_NOT_COAP;
        return 0;
    }
    if (n->hop_limit <= 1u) {
        n->verdict = ZONE_RELAY_HOP;
        return 0;
    }
    if (!src_member) {
        n->verdict = ZONE_NOT_MEMBER;
        return 0;
    }
    if (!target_member) {
        n->verdict = ZONE_RELAY_NOT_MEMBER;
        return 0;
    }
    if (LOWPAN_CTX0_RELAY_HDR_LEN + u.payload_len > LOWPAN_FRAME_MAX
        || LOWPAN_CTX0_RELAY_HDR_LEN + u.payload_len > cap) {
        n->verdict = ZONE_RELAY_TOO_LARGE;
        return 0;
    }
    size_t hl = lowpan_build_udp_ctx0_relay(out,
                                            cap,
                                            src_iid,
                                            target_wire,
                                            (uint8_t)(n->hop_limit - 1u),
                                            u.sport,
                                            u.dport,
                                            u.payload,
                                            u.payload_len);
    /* The checksum over the same two addresses is the sender's own: an
     * inline one that differs is a damaged datagram. */
    if (hl == 0 || (u.has_cksum && (uint16_t)(out[17] << 8 | out[18]) != u.cksum)) {
        n->verdict = hl == 0 ? ZONE_RELAY_TOO_LARGE : ZONE_RELAY_CKSUM;
        return 0;
    }
    n->verdict = ZONE_RELAY;
    return hl;
}

void zone_hops_init(struct zone_hops *t) {
    memset(t, 0, sizeof *t);
}

enum zone_hop_take zone_hop_take(struct zone_hops       *t,
                                 const uint8_t           origin[8],
                                 const uint8_t           target[8],
                                 const struct zone_note *n,
                                 unsigned               *slot) {
    unsigned per_dst = 0, free_slot = ZONE_HOPS;
    for (unsigned i = 0; i < ZONE_HOPS; i++) {
        const struct zone_hop *h = &t->h[i];
        if (!h->used) {
            free_slot = free_slot < ZONE_HOPS ? free_slot : i;
            continue;
        }
        if (memcmp(h->target, target, 8) != 0) {
            continue;
        }
        per_dst++;
        if (memcmp(h->origin, origin, 8) == 0 && h->type == n->type && h->code == n->code
            && h->mid == n->mid) {
            return ZONE_HOP_COPY;
        }
    }
    if (free_slot == ZONE_HOPS || per_dst >= ZONE_HOPS_PER_DST) {
        return ZONE_HOP_FULL;
    }
    struct zone_hop *h = &t->h[free_slot];
    h->used            = true;
    memcpy(h->origin, origin, 8);
    memcpy(h->target, target, 8);
    h->type = n->type;
    h->code = n->code;
    h->mid  = n->mid;
    *slot   = free_slot;
    return ZONE_HOP_NEW;
}

void zone_hop_release(struct zone_hops *t, unsigned slot) {
    if (slot < ZONE_HOPS) {
        t->h[slot].used = false;
    }
}

/* --- Log line ------------------------------------------------------------- */
static const char *const verdict_text[ZONE_VERDICT_COUNT] = {
    [ZONE_ANSWER]           = "answer 2.04 due",
    [ZONE_NOT_UDP]          = "not udp",
    [ZONE_NOT_CTX0]         = "not zone plane",
    [ZONE_NOT_OWN]          = "for another node",
    [ZONE_NOT_SENDER]       = "source not the sender",
    [ZONE_NOT_PORT]         = "not port 5683",
    [ZONE_NOT_COAP]         = "no coap",
    [ZONE_NOT_CON]          = "not con: no answer",
    [ZONE_NOT_METHOD]       = "not put/post: no answer",
    [ZONE_NOT_PATH]         = "not z/s z/p z/cpe: no answer",
    [ZONE_NOT_MEMBER]       = "NOT A MEMBER: no answer",
    [ZONE_QUEUED]           = "answer 2.04 queued as datagram",
    [ZONE_QUEUE_FULL]       = "ANSWER DROPPED, job pool full",
    [ZONE_NOT_PEER]         = "not the named spare: no answer",
    [ZONE_BUILD_FAILED]     = "ANSWER NOT BUILT",
    [ZONE_RELAY]            = "forward due",
    [ZONE_RELAY_NOT_TADO]   = "for a node outside our network: not forwarded",
    [ZONE_RELAY_SELF]       = "for the sender itself: not forwarded",
    [ZONE_RELAY_HOP]        = "hop limit spent: not forwarded",
    [ZONE_RELAY_NOT_MEMBER] = "for another node, NOT A MEMBER: not forwarded",
    [ZONE_RELAY_CKSUM]      = "BAD UDP CHECKSUM: not forwarded",
    [ZONE_RELAY_TOO_LARGE]  = "TOO LARGE for one frame: not forwarded",
    [ZONE_RELAYED]          = "forwarded to a member as datagram",
    [ZONE_RELAY_DUP]        = "a copy is still queued for that member: not again",
    [ZONE_RELAY_FULL]       = "FORWARD DROPPED, hop table or job pool full",
    [ZONE_RELAY_OFF]        = "channel-26 build: not forwarded",
    [ZONE_RELAY_AIRTIME]    = "OVER HALF THE AIRTIME BUDGET: not forwarded",
};

static const char *addr_text(enum zone_addr a) {
    switch (a) {
        case ZONE_ADDR_LL:
            return "ll";
        case ZONE_ADDR_CTX0:
            return "ctx0";
        case ZONE_ADDR_MCAST:
            return "mcast";
        default:
            return "?";
    }
}

static const char *type_text(uint8_t t) {
    static const char *const s[4] = {"CON", "NON", "ACK", "RST"};
    return s[t & 3u];
}

static const char *method_text(uint8_t code, char *buf, size_t cap) {
    switch (code) {
        case COAP_GET:
            return "GET";
        case COAP_POST:
            return "POST";
        case COAP_PUT:
            return "PUT";
        case COAP_CODE(0, 4):
            return "DELETE";
        default:
            snprintf(buf, cap, "%u.%02u", (unsigned)(code >> 5), (unsigned)(code & 0x1Fu));
            return buf;
    }
}

void zone_note_text(const struct zone_note *n, char *out, size_t cap) {
    if (cap == 0) {
        return;
    }
    const char *v     = (unsigned)n->verdict < ZONE_VERDICT_COUNT && verdict_text[n->verdict]
                            ? verdict_text[n->verdict]
                            : "?";
    char        id[8] = "";
    if (n->verdict == ZONE_QUEUED || n->verdict == ZONE_RELAYED) {
        snprintf(id, sizeof id, " %u", (unsigned)n->answer_id);
    }
    const char *own = n->dst == ZONE_ADDR_MCAST || n->dst == ZONE_ADDR_OTHER ? ""
                      : n->dst_own                                           ? " own"
                                                                             : " other";
    int         k;
    if (!n->udp) {
        k = snprintf(out,
                     cap,
                     "%u B, %s>%s%s, next header %u: %s",
                     (unsigned)n->dgram_len,
                     addr_text(n->src),
                     addr_text(n->dst),
                     own,
                     (unsigned)n->next_header,
                     v);
    } else if (!n->coap) {
        k = snprintf(out,
                     cap,
                     "%u B, %s>%s%s, udp %u>%u: %s",
                     (unsigned)n->dgram_len,
                     addr_text(n->src),
                     addr_text(n->dst),
                     own,
                     (unsigned)n->sport,
                     (unsigned)n->dport,
                     v);
    } else {
        char c[8];
        k = snprintf(out,
                     cap,
                     "%u B, %s>%s%s, udp %u>%u, %s %s mid %04x %s: %s%s",
                     (unsigned)n->dgram_len,
                     addr_text(n->src),
                     addr_text(n->dst),
                     own,
                     (unsigned)n->sport,
                     (unsigned)n->dport,
                     type_text(n->type),
                     method_text(n->code, c, sizeof c),
                     (unsigned)n->mid,
                     n->uri[0] ? n->uri : "-",
                     v,
                     id);
    }
    (void)k; /* snprintf cuts and terminates */
}
