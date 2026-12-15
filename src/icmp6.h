/* ICMPv6 a device sends the bridge (#88): a Neighbor Solicitation for one
 * of the bridge's own addresses gets a unicast Neighbor Advertisement, an
 * Echo Request to one of them an Echo Reply, as the commercial bridge does
 * (freedo docs/PROTOCOL.md:1015-1024, "Echo and neighbor discovery"). Also
 * the check of a Router Solicitation's source for a unicast advertisement
 * (#73). Ported from freedo (Apache-2.0, see icmp6.c). Hardware
 * independent, no allocation; the link layer (src/link.c) decides whom it
 * answers and queues the answer; tested on the host (tests/host/test_icmp6.c).
 *
 * The bridge's addresses: fe80:: and the context-0 prefix aaaa:: (the zone
 * plane, src/zone.h), each with the bridge's interface identifier, and the
 * solicited-node group ff02::1:ffXX:XXXX of both. Packets are compressed
 * IPv6 as they come in a Data frame or a broadcast (the plaintext after the
 * 2-byte counter); the device's source address must be the L2 sender's
 * (its interface identifier taken from its EUI-64, fe80:: or aaaa::), since
 * the answer elides the destination from the L2 address it goes to. */
#ifndef ICMP6_H
#define ICMP6_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ICMP6_RS         133u
#define ICMP6_RA         134u
#define ICMP6_NS         135u
#define ICMP6_NA         136u
#define ICMP6_ECHO_REQ   128u
#define ICMP6_ECHO_REPLY 129u

/* What one packet was, for the counters and the log (the answer, if any,
 * is returned by icmp6_answer()). */
enum icmp6_seen {
    ICMP6_SEEN_NONE,       /* not ICMPv6 in a form this link uses, or a bad checksum */
    ICMP6_SEEN_NS_OWN,     /* a Neighbor Solicitation for one of our addresses */
    ICMP6_SEEN_ECHO_OWN,   /* an Echo Request to one of our addresses */
    ICMP6_SEEN_NS_INVALID, /* for our address, but not valid (RFC 4861 7.1.1): no answer */
    ICMP6_SEEN_OTHER,      /* any other ICMPv6 message, or not for us */
};

/* A parsed packet: its type and the expanded addresses. */
struct icmp6_in {
    uint8_t        type, code, hop_limit;
    bool           src_ctx0;  /* the source is aaaa:: (else fe80::) */
    bool           dst_mcast; /* the destination is a multicast group */
    uint8_t        src[16], dst[16];
    const uint8_t *msg; /* inside the packet */
    size_t         msg_len;
};

/* Parses pkt (len bytes) from l2_src (wire EUI-64) to l2_dst (the wire
 * address of a Data frame's destination; NULL for a broadcast): IPHC with
 * the next header inline (58), no flow label or traffic class it does not
 * elide, a source that is the L2 sender's fe80:: or aaaa:: address, a
 * destination that is fe80:: or aaaa:: (elided from l2_dst, or inline) or
 * a multicast group, and a correct ICMPv6 checksum. False otherwise. */
bool icmp6_parse(const uint8_t   *pkt,
                 size_t           len,
                 const uint8_t    l2_src[8],
                 const uint8_t   *l2_dst,
                 struct icmp6_in *in);

/* The answer to pkt from l2_src (to l2_dst, NULL for a broadcast), when
 * own is the bridge's wire EUI-64:
 *   - a Neighbor Solicitation (hop limit 255, code 0, at least 24 bytes,
 *     well-formed options) whose target is one of our addresses, sent to
 *     that address or to its solicited-node group: a Neighbor
 *     Advertisement with R, S and O set, that target, and our EUI-64 as
 *     target link-layer address option, hop limit 255 (freedo
 *     tado/icmp.go icmpv6Answer);
 *   - an Echo Request (code 0) to one of our addresses: an Echo Reply with
 *     its identifier, sequence and data, hop limit 64.
 * From our address in the scope of the device's source (fe80:: to fe80::,
 * aaaa:: to aaaa::; an Echo Request across the two scopes gets none), to
 * the device's address, both elided (IPHC 7a/7b 33, or 7a/7b f7 00 for
 * aaaa::). Writes it to out and returns its length (at most cap), or 0 if
 * none is due or it does not fit. *seen (may be NULL): what pkt was;
 * *type (may be NULL): the answer's ICMPv6 type. */
size_t icmp6_answer(const uint8_t   *pkt,
                    size_t           len,
                    const uint8_t    l2_src[8],
                    const uint8_t   *l2_dst,
                    const uint8_t    own[8],
                    uint8_t         *out,
                    size_t           cap,
                    enum icmp6_seen *seen,
                    uint8_t         *type);

/* A Router Solicitation (code 0, hop limit 255, correct checksum) from the
 * L2 sender's own fe80:: address (not the unspecified address): one that
 * a unicast advertisement to that address may answer (#73, RFC 4861
 * 6.2.6). */
bool icmp6_rs_unicast_ok(const uint8_t *pkt,
                         size_t         len,
                         const uint8_t  l2_src[8],
                         const uint8_t *l2_dst);

#endif
