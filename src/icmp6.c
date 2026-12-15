/* ICMPv6 answers (#88). See icmp6.h.
 *
 * Ported from freedo: tado/icmp.go (parseICMPv6, solicitedNode,
 * icmpv6Answer). Copyright 2026 The freedo contributors. Licensed under the
 * Apache License, Version 2.0; see https://www.apache.org/licenses/LICENSE-2.0.
 *
 * Changes for this project:
 * - C, no allocation; the IPHC header is read by src/lowpan.c, which also
 *   gives the inline hop limit and every multicast form (freedo: the
 *   ff02::XX and ffXX::00XX:XXXX:XXXX forms only).
 * - The context-0 address aaaa:: of the bridge (the zone plane, #65) is one
 *   of its addresses too: a solicitation for it, or an echo to it, is
 *   answered from it in the same scope. freedo answers fe80:: only.
 * - The advertisement's target is the solicitation's (one of ours); the
 *   options of a solicitation are checked (RFC 4861 7.1.1).
 * - The device's source must be the L2 sender's own address, since the
 *   answer's destination is elided from the L2 address it goes to. */
#include "icmp6.h"

#include "lowpan.h"

#include <string.h>

#define NA_FLAGS_RSO 0xE0u /* Router, Solicited, Override (freedo naFlagsRSO) */
#define OPT_TLLA     2u
#define NS_LEN       24u   /* type .. target */
#define NA_LEN       40u   /* type .. target, TLLA option of 16 bytes */
#define IPHC_HL64    0x7Au /* TF elided, next header inline, hop limit 64 */
#define IPHC_HL255   0x7Bu /* the same, hop limit 255 (RFC 4861 for ND) */
#define IPHC_LL      0x33u /* both link-local, from the L2 addresses */
#define IPHC_CTX0    0xF7u /* both context 0, from the L2 addresses: CID byte 00 */

static const uint8_t ctx0_prefix[8] = {0xAA, 0xAA, 0, 0, 0, 0, 0, 0};

/* Expands an address of the IPHC header (unicast): fe80:: or aaaa:: only. */
static bool unicast(const struct lowpan_addr *a, const uint8_t *l2, uint8_t out[16], bool *ctx0) {
    if (a->ctx != LOWPAN_CTX_STATELESS && a->ctx != 0) {
        return false;
    }
    if (!a->has_iid && !l2) {
        return false; /* elided, and no L2 address to take it from (a broadcast) */
    }
    *ctx0 = a->ctx == 0;
    return lowpan_addr_ipv6(a, l2, out);
}

bool icmp6_parse(const uint8_t   *pkt,
                 size_t           len,
                 const uint8_t    l2_src[8],
                 const uint8_t   *l2_dst,
                 struct icmp6_in *in) {
    struct lowpan_iphc h;
    if (!pkt || !lowpan_parse_iphc(pkt, len, &h) || h.nh_compressed
        || h.next_header != LOWPAN_NH_ICMPV6 || h.len + 4u > len) {
        return false;
    }
    /* The source: the L2 sender's own address. */
    uint8_t sender_iid[8];
    lowpan_iid_from_wire(l2_src, sender_iid);
    if (!unicast(&h.src, l2_src, in->src, &in->src_ctx0)
        || memcmp(in->src + 8, sender_iid, 8) != 0) {
        return false;
    }
    in->dst_mcast = h.dst_multicast;
    memset(in->dst, 0, sizeof in->dst);
    if (h.dst_multicast) {
        unsigned             dac = (pkt[1] >> 2) & 1u, dam = pkt[1] & 3u;
        static const uint8_t inline_n[4] = {16, 6, 4, 1};
        unsigned             n           = inline_n[dam];
        if (dac || h.len < 2u + n) {
            return false; /* unicast-prefix based: no device sends it */
        }
        const uint8_t *m = pkt + h.len - n; /* the destination is the header's last field */
        switch (dam) {
            case 0:
                memcpy(in->dst, m, 16);
                break;
            case 1: /* ffXX::00XX:XXXX:XXXX */
                in->dst[1] = m[0];
                memcpy(in->dst + 11, m + 1, 5);
                break;
            case 2: /* ffXX::00XX:XXXX */
                in->dst[1] = m[0];
                memcpy(in->dst + 13, m + 1, 3);
                break;
            default: /* ff02::00XX */
                in->dst[1]  = 0x02;
                in->dst[15] = m[0];
                break;
        }
        in->dst[0] = 0xFF;
    } else {
        bool ctx0 = false;
        if (!unicast(&h.dst, l2_dst, in->dst, &ctx0)) {
            return false;
        }
    }
    in->hop_limit = h.hop_limit;
    in->msg       = pkt + h.len;
    in->msg_len   = len - h.len;
    in->type      = in->msg[0];
    in->code      = in->msg[1];
    return lowpan_icmp6_checksum(in->src, in->dst, in->msg, in->msg_len) == 0;
}

/* Our address with prefix fe80:: or aaaa::. */
static void own_addr(const uint8_t own[8], bool ctx0, uint8_t out[16]) {
    memset(out, 0, 16);
    if (ctx0) {
        memcpy(out, ctx0_prefix, 8);
    } else {
        out[0] = 0xFE;
        out[1] = 0x80;
    }
    lowpan_iid_from_wire(own, out + 8);
}

/* One of our two unicast addresses: true, and which. */
static bool is_own(const uint8_t a[16], const uint8_t own[8], bool *ctx0) {
    uint8_t x[16];
    for (unsigned k = 0; k < 2u; k++) {
        own_addr(own, k == 1u, x);
        if (memcmp(a, x, 16) == 0) {
            *ctx0 = k == 1u;
            return true;
        }
    }
    return false;
}

/* Our solicited-node group, ff02::1:ffXX:XXXX (freedo solicitedNode): the
 * same for both addresses, which share the interface identifier. */
static bool is_own_solicited(const uint8_t a[16], const uint8_t own[8]) {
    uint8_t x[16] = {0xFF, 0x02}, iid[8];
    lowpan_iid_from_wire(own, iid);
    x[11] = 0x01;
    x[12] = 0xFF;
    memcpy(x + 13, iid + 5, 3);
    return memcmp(a, x, 16) == 0;
}

/* RFC 4861 4.6: every option has a length of at least 1 (8 bytes) and
 * ends inside the message. */
static bool options_ok(const uint8_t *opt, size_t n) {
    size_t i = 0;
    while (i < n) {
        if (n - i < 2u || opt[i + 1] == 0 || (size_t)opt[i + 1] * 8u > n - i) {
            return false;
        }
        i += (size_t)opt[i + 1] * 8u;
    }
    return true;
}

size_t icmp6_answer(const uint8_t   *pkt,
                    size_t           len,
                    const uint8_t    l2_src[8],
                    const uint8_t   *l2_dst,
                    const uint8_t    own[8],
                    uint8_t         *out,
                    size_t           cap,
                    enum icmp6_seen *seen,
                    uint8_t         *type) {
    enum icmp6_seen s = ICMP6_SEEN_NONE;
    uint8_t         t = 0;
    size_t          n = 0;
    struct icmp6_in in;
    uint8_t         from[16];
    bool            ctx0 = false;
    if (!icmp6_parse(pkt, len, l2_src, l2_dst, &in)) {
        goto done;
    }
    s                = ICMP6_SEEN_OTHER;
    const uint8_t *m = in.msg;
    if (in.type == ICMP6_NS && in.msg_len >= NS_LEN && is_own(m + 8, own, &ctx0)) {
        /* RFC 4861 7.1.1, as freedo: hop limit 255, code 0, the target ours
         * and sent to it or to its solicited-node group. */
        bool to_us = (!in.dst_mcast && memcmp(in.dst, m + 8, 16) == 0)
                     || (in.dst_mcast && is_own_solicited(in.dst, own));
        if (in.hop_limit != 255u || in.code != 0u || !to_us
            || !options_ok(m + NS_LEN, in.msg_len - NS_LEN)) {
            s = ICMP6_SEEN_NS_INVALID;
            goto done;
        }
        s          = ICMP6_SEEN_NS_OWN;
        size_t hdr = in.src_ctx0 ? 4u : 3u;
        if (cap < hdr + NA_LEN) {
            goto done;
        }
        uint8_t *a = out + hdr;
        memset(a, 0, NA_LEN);
        a[0] = ICMP6_NA;
        a[4] = NA_FLAGS_RSO;
        memcpy(a + 8, m + 8, 16); /* the target: the address asked for */
        a[24] = OPT_TLLA;
        a[25] = 2; /* 16 bytes: the EUI-64 and 6 bytes of padding (freedo) */
        for (unsigned i = 0; i < 8u; i++) {
            a[26 + i] = own[7 - i]; /* big-endian EUI-64, as in the advertisement */
        }
        own_addr(own, in.src_ctx0, from);
        uint16_t ck = lowpan_icmp6_checksum(from, in.src, a, NA_LEN);
        a[2]        = (uint8_t)(ck >> 8);
        a[3]        = (uint8_t)ck;
        out[0]      = IPHC_HL255;
        t           = ICMP6_NA;
        n           = hdr + NA_LEN;
    } else if (in.type == ICMP6_ECHO_REQ && !in.dst_mcast && is_own(in.dst, own, &ctx0)) {
        s = ICMP6_SEEN_ECHO_OWN;
        if (in.code != 0u || ctx0 != in.src_ctx0) {
            goto done; /* across fe80:: and aaaa::: not answered */
        }
        size_t hdr = in.src_ctx0 ? 4u : 3u;
        if (cap < hdr + in.msg_len) {
            goto done;
        }
        uint8_t *a = out + hdr;
        memcpy(a, m, in.msg_len);
        a[0]        = ICMP6_ECHO_REPLY;
        a[2]        = 0;
        a[3]        = 0;
        uint16_t ck = lowpan_icmp6_checksum(in.dst, in.src, a, in.msg_len);
        a[2]        = (uint8_t)(ck >> 8);
        a[3]        = (uint8_t)ck;
        out[0]      = IPHC_HL64;
        t           = ICMP6_ECHO_REPLY;
        n           = hdr + in.msg_len;
    } else {
        goto done;
    }
    if (in.src_ctx0) {
        out[1] = IPHC_CTX0;
        out[2] = 0x00; /* CID byte: source and destination context 0 */
        out[3] = LOWPAN_NH_ICMPV6;
    } else {
        out[1] = IPHC_LL;
        out[2] = LOWPAN_NH_ICMPV6;
    }
done:
    if (seen) {
        *seen = s;
    }
    if (type) {
        *type = t;
    }
    return n;
}

bool icmp6_rs_unicast_ok(const uint8_t *pkt,
                         size_t         len,
                         const uint8_t  l2_src[8],
                         const uint8_t *l2_dst) {
    struct icmp6_in in;
    return icmp6_parse(pkt, len, l2_src, l2_dst, &in) && in.type == ICMP6_RS && in.code == 0u
           && in.hop_limit == 255u && !in.src_ctx0 && in.msg_len >= 8u;
}
