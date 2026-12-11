/* Host tests for src/zone.c and lowpan_build_udp_ctx0() (#65): the answer
 * to a device's context-0 push, byte for byte against freedo's
 * BuildContextAck (a captured stock answer and the generated vectors), the
 * decision which datagrams get it, the Message ID, token and port echo,
 * and the log line. */
#include "zone.h"

#include "coap.h"
#include "lowpan.h"

#include "test.h"
#include "vectors_freedo.h"

static const uint8_t own[8]   = {0x10, 0x20, 0x30, 0x40, 0x50, 0xC5, 0x1B, 0x00};
static const uint8_t dev[8]   = {0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xC5, 0x1B, 0x00};
static const uint8_t other[8] = {0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xC5, 0x1B, 0x00};

/* A CoAP message: type, code, MID, token, Uri-Path segments ("z/s"),
 * Uri-Query (NULL for none), Content-Format 42 and a short payload. */
static size_t coap_msg(uint8_t       *buf,
                       uint8_t        type,
                       uint8_t        code,
                       uint16_t       mid,
                       const uint8_t *tok,
                       size_t         tkl,
                       const char    *path,
                       const char    *query) {
    static const uint8_t none[1] = {0};
    struct coap_writer   w;
    coap_begin(&w, buf, 96, type, code, mid, tok ? tok : none, tkl);
    const char *s = path;
    while (s && *s) {
        const char *e = strchr(s, '/');
        size_t      n = e ? (size_t)(e - s) : strlen(s);
        coap_option(&w, COAP_OPT_URI_PATH, s, n);
        s += n + (e ? 1u : 0u);
    }
    uint8_t cf = COAP_CF_OCTET_STREAM;
    coap_option(&w, COAP_OPT_CONTENT_FORMAT, &cf, 1);
    if (query) {
        coap_option(&w, 15u, query, strlen(query));
    }
    static const uint8_t body[] = {0x62, 0x40, 0x01, 0x00};
    coap_payload(&w, body, sizeof body);
    CHECK(!w.overflow);
    return w.len;
}

/* A context-0 datagram from src to dst; an IID given inline (src_iid,
 * dst_iid non-NULL: SAM or DAM 1), else elided (3). The checksum is not
 * checked by zone_inspect(); it is computed anyway. */
static size_t ctx0_dgram(uint8_t       *out,
                         const uint8_t *src_iid,
                         const uint8_t *dst_iid,
                         uint16_t       sport,
                         uint16_t       dport,
                         const uint8_t *coap,
                         size_t         n) {
    size_t i = 0;
    out[i++] = 0x7E;
    out[i++] = (uint8_t)(0x80u | 0x40u | (src_iid ? 0x10u : 0x30u) | 0x04u | (dst_iid ? 1u : 3u));
    out[i++] = 0x00;
    if (src_iid) {
        memcpy(out + i, src_iid, 8);
        i += 8;
    }
    if (dst_iid) {
        memcpy(out + i, dst_iid, 8);
        i += 8;
    }
    out[i++] = 0xF0;
    out[i++] = (uint8_t)(sport >> 8);
    out[i++] = (uint8_t)sport;
    out[i++] = (uint8_t)(dport >> 8);
    out[i++] = (uint8_t)dport;
    out[i++] = 0;
    out[i++] = 0;
    memcpy(out + i, coap, n);
    return i + n;
}

static enum zone_verdict verdict_of(const uint8_t *dg, size_t dl, bool member) {
    struct zone_note n;
    zone_inspect(dg, dl, dev, own, member, &n);
    return n.verdict;
}

/* The captured stock answer freedo pins its builder to: bridge -> bedroom,
 * ACK 2.04, MID 0x2722, no token (freedo tado/coap_test.go:166-189; the
 * addresses are freedo's fixture, tado/fixture_install_test.go:12,19). */
static void test_capture(void) {
    static const uint8_t bridge[8]  = {0x09, 0xa1, 0xce, 0xfa, 0x07, 0xc5, 0x1b, 0x00};
    static const uint8_t bedroom[8] = {0x02, 0xa6, 0xce, 0xfa, 0x07, 0xc5, 0x1b, 0x00};
    static const uint8_t want[16]   = {0x7e, 0xf7, 0x00, 0xf0, 0x16, 0x33, 0x16, 0x33,
                                       0x6a, 0x96, 0x60, 0x44, 0x27, 0x22, 0xc1, 0x2a};
    /* The answer to a push with that MID, through zone_inspect(). */
    uint8_t c[96], dg[128], out[ZONE_ACK_MAX];
    size_t  cn = coap_msg(c, COAP_CON, COAP_PUT, 0x2722, NULL, 0, "z/s", "lid=1");
    size_t  dl = ctx0_dgram(dg, NULL, NULL, 5683, 5683, c, cn);
    struct zone_note n;
    zone_inspect(dg, dl, bedroom, bridge, true, &n);
    CHECK_EQ(n.verdict, ZONE_ANSWER);
    size_t al = zone_build_ack(&n, bridge, bedroom, out, sizeof out);
    CHECK_EQ(al, sizeof want);
    CHECK_MEM(out, want, sizeof want);
    /* And the builder alone. */
    static const uint8_t ack[] = {0x60, 0x44, 0x27, 0x22, 0xc1, 0x2a};
    CHECK_EQ(lowpan_build_udp_ctx0(out, sizeof out, bridge, bedroom, 5683, 5683, ack, sizeof ack),
             sizeof want);
    CHECK_MEM(out, want, sizeof want);
    CHECK_EQ(lowpan_build_udp_ctx0(out, sizeof want - 1u, bridge, bedroom, 5683, 5683, ack,
                                   sizeof ack),
             0);
}

/* freedo's push and answer, generated (tests/host/gen_vectors.go). */
static void test_vectors(void) {
    static const char *const path[3] = {"z/s", "z/p", "z/cpe"};
    for (unsigned i = 0; i < sizeof v_zone / sizeof v_zone[0]; i++) {
        struct zone_note n;
        zone_inspect(v_zone[i].push.p, v_zone[i].push.n, v_zone[i].dev.p, v_zone[i].own.p, true, &n);
        CHECK_EQ(n.verdict, ZONE_ANSWER);
        CHECK_EQ(n.src, ZONE_ADDR_CTX0);
        CHECK_EQ(n.dst, ZONE_ADDR_CTX0);
        CHECK(n.dst_own);
        CHECK_EQ(n.type, COAP_CON);
        CHECK_EQ(n.code, COAP_PUT);
        CHECK_EQ(n.dport, 5683);
        char want_uri[24];
        snprintf(want_uri, sizeof want_uri, "%s?lid=%u", path[i % 3u], i + 1u);
        CHECK(strcmp(n.uri, want_uri) == 0);
        uint8_t out[ZONE_ACK_MAX];
        size_t  al = zone_build_ack(&n, v_zone[i].own.p, v_zone[i].dev.p, out, sizeof out);
        CHECK_EQ(al, v_zone[i].ack.n);
        CHECK_MEM(out, v_zone[i].ack.p, v_zone[i].ack.n);
        /* Not a member: no answer. */
        zone_inspect(v_zone[i].push.p, v_zone[i].push.n, v_zone[i].dev.p, v_zone[i].own.p, false,
                     &n);
        CHECK_EQ(n.verdict, ZONE_NOT_MEMBER);
        CHECK_EQ(zone_build_ack(&n, v_zone[i].own.p, v_zone[i].dev.p, out, sizeof out), 0);
        /* From another node than the L2 sender: the source IID is elided,
         * so it is the sender's by definition, whoever is passed. */
        zone_inspect(v_zone[i].push.p, v_zone[i].push.n, other, v_zone[i].own.p, true, &n);
        CHECK_EQ(n.verdict, ZONE_ANSWER);
    }
}

static void test_matrix(void) {
    static const uint8_t tok[3] = {0xAB, 0xCD, 0xEF};
    uint8_t              c[96], dg[160];
    size_t               cn, dl;
    uint8_t              own_iid[8], dev_iid[8], other_iid[8];
    lowpan_iid_from_wire(own, own_iid);
    lowpan_iid_from_wire(dev, dev_iid);
    lowpan_iid_from_wire(other, other_iid);

    /* The three paths, PUT and POST, with and without a query: answered. */
    static const char *const paths[3] = {"z/s", "z/p", "z/cpe"};
    for (unsigned p = 0; p < 3u; p++) {
        for (unsigned m = 0; m < 2u; m++) {
            cn = coap_msg(c, COAP_CON, m ? COAP_POST : COAP_PUT, 0x100, tok, 3, paths[p],
                          p == 1 ? NULL : "lid=2");
            dl = ctx0_dgram(dg, NULL, NULL, 5683, 5683, c, cn);
            CHECK_EQ(verdict_of(dg, dl, true), ZONE_ANSWER);
            CHECK_EQ(verdict_of(dg, dl, false), ZONE_NOT_MEMBER);
        }
    }

    /* Inline IIDs: ours and the sender's are answered; others are not. */
    cn = coap_msg(c, COAP_CON, COAP_PUT, 0x101, tok, 3, "z/s", "lid=1");
    dl = ctx0_dgram(dg, dev_iid, own_iid, 5683, 5683, c, cn);
    CHECK_EQ(verdict_of(dg, dl, true), ZONE_ANSWER);
    dl = ctx0_dgram(dg, NULL, other_iid, 5683, 5683, c, cn);
    CHECK_EQ(verdict_of(dg, dl, true), ZONE_NOT_OWN);
    dl = ctx0_dgram(dg, other_iid, NULL, 5683, 5683, c, cn);
    CHECK_EQ(verdict_of(dg, dl, true), ZONE_NOT_SENDER);
    /* Another bridge's context-0 address: the stock bridge's endpoints in
     * a device moved from it (#65 step 2) are not answered here. */
    dl = ctx0_dgram(dg, dev_iid, other_iid, 5683, 5683, c, cn);
    CHECK_EQ(verdict_of(dg, dl, true), ZONE_NOT_OWN);

    /* Link-local, mixed and multicast: not the zone plane. */
    dl = lowpan_build_udp_ll(dg, sizeof dg, dev, own, 5683, 5683, c, cn);
    CHECK_EQ(verdict_of(dg, dl, true), ZONE_NOT_CTX0);
    dl         = ctx0_dgram(dg, NULL, NULL, 5683, 5683, c, cn);
    uint8_t mx = dg[1];
    dg[1]      = (uint8_t)(mx & ~0x40u); /* SAC 0: source fe80:: */
    CHECK_EQ(verdict_of(dg, dl, true), ZONE_NOT_CTX0);
    dg[1] = (uint8_t)(mx & ~0x04u); /* DAC 0: destination fe80:: */
    CHECK_EQ(verdict_of(dg, dl, true), ZONE_NOT_CTX0);
    {
        /* ff02::1 (M 1, DAC 0, DAM 3: one byte). */
        uint8_t mc[128];
        size_t  i = 0;
        mc[i++]   = 0x7E;
        mc[i++]   = 0xF0 | 0x08 | 0x03;
        mc[i++]   = 0x00;
        mc[i++]   = 0x01;
        mc[i++]   = 0xF0;
        mc[i++]   = 0x16;
        mc[i++]   = 0x33;
        mc[i++]   = 0x16;
        mc[i++]   = 0x33;
        mc[i++]   = 0;
        mc[i++]   = 0;
        memcpy(mc + i, c, cn);
        struct zone_note n;
        zone_inspect(mc, i + cn, dev, own, true, &n);
        CHECK_EQ(n.verdict, ZONE_NOT_CTX0);
        CHECK_EQ(n.dst, ZONE_ADDR_MCAST);
    }

    /* Port, type, method, path. */
    dl = ctx0_dgram(dg, NULL, NULL, 5683, 5684, c, cn);
    CHECK_EQ(verdict_of(dg, dl, true), ZONE_NOT_PORT);
    cn = coap_msg(c, COAP_NON, COAP_PUT, 0x102, tok, 3, "z/s", "lid=1");
    dl = ctx0_dgram(dg, NULL, NULL, 5683, 5683, c, cn);
    CHECK_EQ(verdict_of(dg, dl, true), ZONE_NOT_CON);
    cn = coap_msg(c, COAP_ACK, COAP_CHANGED, 0x102, NULL, 0, NULL, NULL);
    dl = ctx0_dgram(dg, NULL, NULL, 5683, 5683, c, cn);
    CHECK_EQ(verdict_of(dg, dl, true), ZONE_NOT_CON);
    cn = coap_msg(c, COAP_CON, COAP_GET, 0x103, tok, 3, "z/p", "lid=1");
    dl = ctx0_dgram(dg, NULL, NULL, 5683, 5683, c, cn);
    CHECK_EQ(verdict_of(dg, dl, true), ZONE_NOT_METHOD);
    cn = coap_msg(c, COAP_CON, COAP_CODE(0, 4), 0x104, tok, 3, "z/s", "lid=1");
    dl = ctx0_dgram(dg, NULL, NULL, 5683, 5683, c, cn);
    CHECK_EQ(verdict_of(dg, dl, true), ZONE_NOT_METHOD);
    static const char *const no[] = {"z/extui", "z/s/x", "z", "", "h/1/z/1/s", "z/S", "zz/s"};
    for (unsigned i = 0; i < sizeof no / sizeof no[0]; i++) {
        cn = coap_msg(c, COAP_CON, COAP_PUT, 0x105, tok, 3, no[i], "lid=1");
        dl = ctx0_dgram(dg, NULL, NULL, 5683, 5683, c, cn);
        CHECK_EQ(verdict_of(dg, dl, true), ZONE_NOT_PATH);
    }

    /* No CoAP, not UDP, not 6LoWPAN. */
    dl = ctx0_dgram(dg, NULL, NULL, 5683, 5683, c, 3);
    CHECK_EQ(verdict_of(dg, dl, true), ZONE_NOT_COAP);
    static const uint8_t bad_ver[4] = {0x00, 0x03, 0, 1};
    dl = ctx0_dgram(dg, NULL, NULL, 5683, 5683, bad_ver, sizeof bad_ver);
    CHECK_EQ(verdict_of(dg, dl, true), ZONE_NOT_COAP);
    static const uint8_t rs[] = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    struct zone_note     n;
    zone_inspect(rs, sizeof rs, dev, own, true, &n);
    CHECK_EQ(n.verdict, ZONE_NOT_UDP);
    CHECK_EQ(n.next_header, 58);
    CHECK_EQ(n.dst, ZONE_ADDR_MCAST);
    static const uint8_t junk[] = {0x00, 0x01, 0x02};
    zone_inspect(junk, sizeof junk, dev, own, true, &n);
    CHECK_EQ(n.verdict, ZONE_NOT_UDP);
    zone_inspect(junk, 0, dev, own, true, &n);
    CHECK_EQ(n.verdict, ZONE_NOT_UDP);
}

/* The answer: ACK 2.04, the request's MID and token, Content-Format 42 and
 * nothing else; ports swapped; a checksum over aaaa:: and both IIDs. */
static void test_answer(void) {
    for (unsigned tkl = 0; tkl <= 8u; tkl++) {
        uint8_t tok[8];
        for (unsigned i = 0; i < 8u; i++) {
            tok[i] = (uint8_t)(0x30u + 7u * i + tkl);
        }
        uint16_t mid = (uint16_t)(0xFFF0u + tkl);
        uint16_t sp  = (uint16_t)(tkl & 1u ? 50000u + tkl : 5683u);
        uint8_t  c[96], dg[128], out[ZONE_ACK_MAX];
        size_t   cn = coap_msg(c, COAP_CON, COAP_PUT, mid, tok, tkl, "z/p", "lid=7");
        size_t   dl = ctx0_dgram(dg, NULL, NULL, sp, 5683, c, cn);
        struct zone_note n;
        zone_inspect(dg, dl, dev, own, true, &n);
        CHECK_EQ(n.verdict, ZONE_ANSWER);
        size_t al = zone_build_ack(&n, own, dev, out, sizeof out);
        CHECK_EQ(al, LOWPAN_CTX0_HDR_LEN + 4u + tkl + 2u);
        CHECK(al <= ZONE_ACK_MAX);
        CHECK_EQ(zone_build_ack(&n, own, dev, out, al - 1u), 0);

        struct lowpan_udp u;
        CHECK(lowpan_parse_udp(out, al, &u));
        CHECK_EQ(u.ip.src.ctx, 0);
        CHECK_EQ(u.ip.dst.ctx, 0);
        CHECK(!u.ip.src.has_iid && !u.ip.dst.has_iid);
        CHECK_EQ(u.ip.hop_limit, 64);
        CHECK_EQ(u.sport, 5683);
        CHECK_EQ(u.dport, sp);
        uint8_t src[16], dst[16];
        CHECK(lowpan_addr_ipv6(&u.ip.src, own, src));
        CHECK(lowpan_addr_ipv6(&u.ip.dst, dev, dst));
        CHECK_EQ(src[0], 0xAA);
        CHECK_EQ(dst[1], 0xAA);
        CHECK_EQ(u.cksum, lowpan_udp_checksum(src, dst, u.sport, u.dport, u.payload, u.payload_len));

        struct coap_msg m;
        CHECK(coap_parse(u.payload, u.payload_len, &m));
        CHECK_EQ(m.type, COAP_ACK);
        CHECK_EQ(m.code, COAP_CHANGED);
        CHECK_EQ(m.mid, mid);
        CHECK_EQ(m.tkl, tkl);
        CHECK_MEM(m.token, tok, tkl);
        CHECK_EQ(m.opts_len, 2);
        CHECK_EQ(m.opts[0], 0xC1);
        CHECK_EQ(m.opts[1], 42);
        CHECK_EQ(m.payload_len, 0);

        /* Nothing is built for any other verdict. */
        n.verdict = ZONE_NOT_CON;
        CHECK_EQ(zone_build_ack(&n, own, dev, out, sizeof out), 0);
    }
}

static void test_text(void) {
    static const uint8_t tok[2] = {0x5A, 0xA5};
    uint8_t              c[96], dg[128];
    size_t               cn = coap_msg(c, COAP_CON, COAP_PUT, 0x2722, tok, 2, "z/s", "lid=3");
    size_t               dl = ctx0_dgram(dg, NULL, NULL, 5683, 5683, c, cn);
    struct zone_note     n;
    char                 t[ZONE_TEXT_MAX];
    zone_inspect(dg, dl, dev, own, true, &n);
    n.verdict   = ZONE_QUEUED;
    n.answer_id = 0xFFF0;
    zone_note_text(&n, t, sizeof t);
    char want[ZONE_TEXT_MAX];
    snprintf(want, sizeof want,
             "%u B, ctx0>ctx0 own, udp 5683>5683, CON PUT mid 2722 z/s?lid=3: answer 2.04 queued "
             "as datagram 65520",
             (unsigned)dl);
    CHECK(strcmp(t, want) == 0);
    if (strcmp(t, want) != 0) {
        printf("  got  %s\n  want %s\n", t, want);
    }

    /* Every verdict has its text, and the longest line fits uncut. */
    memset(&n, 0, sizeof n);
    n.dgram_len = 65535;
    n.src = n.dst = ZONE_ADDR_CTX0;
    n.udp         = true;
    n.sport = n.dport = 65535;
    n.coap            = true;
    n.code            = COAP_CODE(7, 31);
    n.mid             = 0xFFFF;
    n.answer_id       = 65533;
    memset(n.uri, 'x', ZONE_URI_MAX - 1u);
    n.uri[ZONE_URI_MAX - 1u] = '\0';
    for (int v = 0; v < ZONE_VERDICT_COUNT; v++) {
        n.verdict = (enum zone_verdict)v;
        zone_note_text(&n, t, sizeof t);
        CHECK(strlen(t) < ZONE_TEXT_MAX - 1u);
        CHECK(strstr(t, ": ?") == NULL);
    }
    /* "rx: dgram not relayed: " and CR LF within the 191 of a log line. */
    CHECK(23u + ZONE_TEXT_MAX - 1u + 2u <= 191u);

    /* A long Uri-Path is cut, never overrun. */
    cn = coap_msg(c,
                  COAP_CON,
                  COAP_PUT,
                  1,
                  NULL,
                  0,
                  "aaaaaaaaaaaaaaaaaaaa/bbbbbbbbbbbbbbbbbbbb/cccccccccccc",
                  "lid=1");
    dl = ctx0_dgram(dg, NULL, NULL, 5683, 5683, c, cn);
    zone_inspect(dg, dl, dev, own, true, &n);
    CHECK_EQ(n.verdict, ZONE_NOT_PATH);
    CHECK_EQ(strlen(n.uri), ZONE_URI_MAX - 1u);

    /* Not UDP: the next header. */
    static const uint8_t rs[] = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    zone_inspect(rs, sizeof rs, dev, own, true, &n);
    zone_note_text(&n, t, sizeof t);
    CHECK(strcmp(t, "12 B, ll>mcast, next header 58: not udp") == 0);
    /* Link-local (the destination elided: the L2 one, ours), no CoAP. */
    static const uint8_t empty[1] = {0};
    dl                            = lowpan_build_udp_ll(dg, sizeof dg, dev, other, 1, 5683, empty, 0);
    zone_inspect(dg, dl, dev, own, true, &n);
    zone_note_text(&n, t, sizeof t);
    CHECK(strcmp(t, "9 B, ll>ll own, udp 1>5683: not zone plane") == 0);
    /* A cap of 1 or 0 is safe. */
    zone_note_text(&n, t, 1);
    CHECK_EQ(t[0], '\0');
    zone_note_text(&n, t, 0);
}

/* --- Relay (#65 step 3) ------------------------------------------------------- */
/* A device's datagram to another node's own context-0 address, as it sends
 * it to the bridge: its own IID elided (the L2 sender), the destination's
 * inline, hop limit 64 (or hlim inline when not 64), the checksum inline
 * (right, or wrong when bad) or elided (NHC f4). */
static size_t first_hop(uint8_t       *out,
                        const uint8_t *src_wire,
                        const uint8_t *dst_wire,
                        int            hlim,
                        bool           elide_ck,
                        bool           bad,
                        uint16_t       sport,
                        uint16_t       dport,
                        const uint8_t *coap,
                        size_t         n) {
    uint8_t s[16] = {0xAA, 0xAA}, d[16] = {0xAA, 0xAA};
    lowpan_iid_from_wire(src_wire, s + 8);
    lowpan_iid_from_wire(dst_wire, d + 8);
    size_t i = 0;
    out[i++] = hlim == 64 ? 0x7E : 0x7C;
    out[i++] = 0xF5; /* CID, SAC/SAM 1/3, DAC/DAM 1/1 */
    out[i++] = 0x00;
    if (hlim != 64) {
        out[i++] = (uint8_t)hlim;
    }
    memcpy(out + i, d + 8, 8);
    i += 8;
    out[i++] = elide_ck ? 0xF4 : 0xF0;
    out[i++] = (uint8_t)(sport >> 8);
    out[i++] = (uint8_t)sport;
    out[i++] = (uint8_t)(dport >> 8);
    out[i++] = (uint8_t)dport;
    if (!elide_ck) {
        uint16_t ck = lowpan_udp_checksum(s, d, sport, dport, coap, n);
        ck          = bad ? (uint16_t)(ck ^ 0x0100u) : ck;
        out[i++]    = (uint8_t)(ck >> 8);
        out[i++]    = (uint8_t)ck;
    }
    memcpy(out + i, coap, n);
    return i + n;
}

/* inspect + target + build, as src/link.c does. */
static size_t relay(const uint8_t   *dg,
                    size_t           dl,
                    const uint8_t   *src,
                    bool             src_member,
                    bool             target_member,
                    struct zone_note *n,
                    uint8_t         *out,
                    uint8_t          target[8]) {
    zone_inspect(dg, dl, src, own, src_member, n);
    memset(target, 0, 8);
    (void)zone_relay_target(n, target);
    return zone_relay_build(n, dg, dl, src, target, src_member, target_member, out, LOWPAN_FRAME_MAX);
}

static void test_relay_vectors(void) {
    /* freedo's BuildZoneRelay for the same message, ports and addresses. */
    for (unsigned i = 0; i < sizeof v_zrelay / sizeof v_zrelay[0]; i++) {
        uint8_t          dg[160], hop[LOWPAN_FRAME_MAX], target[8];
        struct zone_note n;
        size_t           dl = first_hop(dg, v_zrelay[i].src.p, v_zrelay[i].dst.p, 64, false, false,
                              v_zrelay[i].sport, v_zrelay[i].dport, v_zrelay[i].msg.p, v_zrelay[i].msg.n);
        size_t           hl = relay(dg, dl, v_zrelay[i].src.p, true, true, &n, hop, target);
        CHECK_EQ(n.verdict, ZONE_RELAY);
        CHECK_MEM(target, v_zrelay[i].dst.p, 8);
        CHECK_EQ(hl, v_zrelay[i].hop.n);
        CHECK_MEM(hop, v_zrelay[i].hop.p, v_zrelay[i].hop.n);
        /* The same with the checksum elided by the sender: the hop carries
         * the computed one, the same bytes. */
        dl = first_hop(dg, v_zrelay[i].src.p, v_zrelay[i].dst.p, 64, true, false, v_zrelay[i].sport,
                       v_zrelay[i].dport, v_zrelay[i].msg.p, v_zrelay[i].msg.n);
        hl = relay(dg, dl, v_zrelay[i].src.p, true, true, &n, hop, target);
        CHECK_EQ(n.verdict, ZONE_RELAY);
        CHECK_EQ(hl, v_zrelay[i].hop.n);
        CHECK_MEM(hop, v_zrelay[i].hop.p, v_zrelay[i].hop.n);
        /* The hop as the destination reads it: context 0 on both ends, the
         * source IID the sender's, the destination's from the L2 address,
         * hop limit 63, the checksum right. */
        struct lowpan_udp u;
        CHECK(lowpan_parse_udp(hop, hl, &u));
        CHECK(u.ip.src.ctx == 0 && u.ip.src.has_iid && u.ip.dst.ctx == 0 && !u.ip.dst.has_iid);
        CHECK_EQ(u.ip.hop_limit, 63);
        uint8_t s16[16], d16[16];
        CHECK(lowpan_addr_ipv6(&u.ip.src, v_zrelay[i].dst.p, s16));
        CHECK(lowpan_addr_ipv6(&u.ip.dst, v_zrelay[i].dst.p, d16));
        uint8_t want_iid[8];
        lowpan_iid_from_wire(v_zrelay[i].src.p, want_iid);
        CHECK_MEM(s16 + 8, want_iid, 8);
        CHECK(u.has_cksum);
        CHECK_EQ(u.cksum, lowpan_udp_checksum(s16, d16, u.sport, u.dport, u.payload, u.payload_len));
        CHECK_EQ(u.sport, v_zrelay[i].sport);
        CHECK_EQ(u.dport, v_zrelay[i].dport);
        CHECK_EQ(u.payload_len, v_zrelay[i].msg.n);
        CHECK_MEM(u.payload, v_zrelay[i].msg.p, v_zrelay[i].msg.n);
    }
}

/* Which datagrams are forwarded. */
static void test_relay_matrix(void) {
    static const uint8_t tok[2] = {0x01, 0x02};
    uint8_t              c[96], dg[200], hop[LOWPAN_FRAME_MAX], target[8];
    struct zone_note     n;
    size_t               cn = coap_msg(c, COAP_CON, COAP_PUT, 0x4242, tok, 2, "z/s", "lid=2");
    size_t               dl = first_hop(dg, dev, other, 64, false, false, 5683, 5683, c, cn);

    CHECK(relay(dg, dl, dev, true, true, &n, hop, target) > 0);
    CHECK_EQ(n.verdict, ZONE_RELAY);
    CHECK_MEM(target, other, 8);
    CHECK_EQ(n.hop_limit, 64);
    /* Not members: the sender, the destination. */
    CHECK_EQ(relay(dg, dl, dev, false, true, &n, hop, target), 0);
    CHECK_EQ(n.verdict, ZONE_NOT_MEMBER);
    CHECK_EQ(relay(dg, dl, dev, true, false, &n, hop, target), 0);
    CHECK_EQ(n.verdict, ZONE_RELAY_NOT_MEMBER);
    /* To the sender itself. */
    dl = first_hop(dg, dev, dev, 64, false, false, 5683, 5683, c, cn);
    CHECK_EQ(relay(dg, dl, dev, true, true, &n, hop, target), 0);
    CHECK_EQ(n.verdict, ZONE_RELAY_SELF);
    /* To a node that is not a tado device (another OUI). */
    static const uint8_t alien[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    dl                            = first_hop(dg, dev, alien, 64, false, false, 5683, 5683, c, cn);
    CHECK_EQ(relay(dg, dl, dev, true, true, &n, hop, target), 0);
    CHECK_EQ(n.verdict, ZONE_RELAY_NOT_TADO);
    /* Hop limit 1 (and 0) spent; 2 gives a hop with 1. */
    for (int h = 0; h <= 2; h++) {
        dl        = first_hop(dg, dev, other, h, false, false, 5683, 5683, c, cn);
        size_t hl = relay(dg, dl, dev, true, true, &n, hop, target);
        CHECK_EQ(n.verdict, h <= 1 ? ZONE_RELAY_HOP : ZONE_RELAY);
        if (h == 2) {
            CHECK(hl > 4u && hop[3] == 1);
        }
    }
    /* A wrong checksum: damaged, not forwarded. */
    dl = first_hop(dg, dev, other, 64, false, true, 5683, 5683, c, cn);
    CHECK_EQ(relay(dg, dl, dev, true, true, &n, hop, target), 0);
    CHECK_EQ(n.verdict, ZONE_RELAY_CKSUM);
    /* Not CoAP. */
    static const uint8_t junk[3] = {0x00, 0x01, 0x02};
    dl                           = first_hop(dg, dev, other, 64, false, false, 5683, 5683, junk, 3);
    CHECK_EQ(relay(dg, dl, dev, true, true, &n, hop, target), 0);
    CHECK_EQ(n.verdict, ZONE_NOT_COAP);
    /* Its source not the L2 sender: a hop we forwarded (7c d7, the source
     * inline), heard again from its destination, is not forwarded again;
     * nor a datagram that names our own address as its source. */
    dl        = first_hop(dg, dev, other, 64, false, false, 5683, 5683, c, cn);
    size_t hl = relay(dg, dl, dev, true, true, &n, hop, target);
    CHECK(hl > 0);
    zone_inspect(hop, hl, other, own, true, &n); /* its elided destination is then ours */
    CHECK_EQ(n.verdict, ZONE_NOT_SENDER);        /* no answer for dev's datagram either */
    uint8_t t2[8];
    CHECK(!zone_relay_target(&n, t2));
    CHECK_EQ(zone_relay_build(&n, hop, hl, other, dev, true, true, dg, sizeof dg), 0);
    uint8_t own_iid[8], src_iid_dg[200];
    lowpan_iid_from_wire(own, own_iid);
    size_t sl = ctx0_dgram(src_iid_dg, own_iid, (const uint8_t[8]){0}, 5683, 5683, c, cn);
    lowpan_iid_from_wire(other, src_iid_dg + 11);
    CHECK_EQ(relay(src_iid_dg, sl, dev, true, true, &n, hop, target), 0);
    CHECK_EQ(n.verdict, ZONE_NOT_SENDER);
    /* Too large for one frame: 19 + CoAP > 97. The largest that fits. */
    uint8_t big[120];
    struct coap_writer w;
    coap_begin(&w, big, sizeof big, COAP_CON, COAP_PUT, 7, tok, 2);
    static const uint8_t fill[100] = {0};
    coap_payload(&w, fill, LOWPAN_FRAME_MAX - LOWPAN_CTX0_RELAY_HDR_LEN - 4u - 2u - 1u);
    CHECK_EQ(w.len, LOWPAN_FRAME_MAX - LOWPAN_CTX0_RELAY_HDR_LEN);
    dl = first_hop(dg, dev, other, 64, false, false, 5683, 5683, big, w.len);
    CHECK_EQ(relay(dg, dl, dev, true, true, &n, hop, target), LOWPAN_FRAME_MAX);
    CHECK_EQ(n.verdict, ZONE_RELAY);
    big[w.len] = 0xAB;
    dl         = first_hop(dg, dev, other, 64, false, false, 5683, 5683, big, w.len + 1u);
    CHECK_EQ(relay(dg, dl, dev, true, true, &n, hop, target), 0);
    CHECK_EQ(n.verdict, ZONE_RELAY_TOO_LARGE);
    /* Any other verdict is left alone: nothing built. */
    dl = ctx0_dgram(dg, NULL, NULL, 5683, 5683, c, cn); /* to our own address */
    zone_inspect(dg, dl, dev, own, true, &n);
    CHECK_EQ(n.verdict, ZONE_ANSWER);
    CHECK(!zone_relay_target(&n, target));
    CHECK_EQ(zone_relay_build(&n, dg, dl, dev, other, true, true, hop, sizeof hop), 0);
    CHECK_EQ(n.verdict, ZONE_ANSWER);
    /* Link-local or multicast destinations never reach the relay. */
    dl = lowpan_build_udp_ll(dg, sizeof dg, dev, other, 5683, 5683, c, cn);
    zone_inspect(dg, dl, dev, own, true, &n);
    CHECK_EQ(n.verdict, ZONE_NOT_CTX0);
    /* The text of a forwarded one. */
    dl = first_hop(dg, dev, other, 64, false, false, 5683, 5683, c, cn);
    (void)relay(dg, dl, dev, true, true, &n, hop, target);
    n.verdict   = ZONE_RELAYED;
    n.answer_id = 0xFF80;
    char t[ZONE_TEXT_MAX];
    zone_note_text(&n, t, sizeof t);
    char want[ZONE_TEXT_MAX];
    snprintf(want, sizeof want,
             "%u B, ctx0>ctx0 other, udp 5683>5683, CON PUT mid 4242 z/s?lid=2: forwarded to a member "
             "as datagram 65408",
             (unsigned)dl);
    CHECK(strcmp(t, want) == 0);
    if (strcmp(t, want) != 0) {
        printf("  got  %s\n  want %s\n", t, want);
    }
}

/* The hops in flight: a copy (same origin, destination, type, code, MID)
 * is not taken again; ZONE_HOPS_PER_DST per destination, ZONE_HOPS in
 * all; a slot released is free again. */
static void test_hops(void) {
    struct zone_hops t;
    struct zone_note n = {.type = COAP_CON, .code = COAP_PUT, .mid = 1};
    unsigned         slot = 99, s2 = 99;
    zone_hops_init(&t);
    CHECK_EQ(zone_hop_take(&t, dev, other, &n, &slot), ZONE_HOP_NEW);
    CHECK_EQ(slot, 0);
    CHECK_EQ(zone_hop_take(&t, dev, other, &n, &s2), ZONE_HOP_COPY);
    /* Another MID, type, code, origin or destination is another hop. */
    n.mid = 2;
    CHECK_EQ(zone_hop_take(&t, dev, other, &n, &s2), ZONE_HOP_NEW);
    n.mid  = 1;
    n.type = COAP_ACK;
    CHECK_EQ(zone_hop_take(&t, dev, other, &n, &s2), ZONE_HOP_NEW);
    n.type = COAP_CON;
    n.code = COAP_POST;
    CHECK_EQ(zone_hop_take(&t, dev, other, &n, &s2), ZONE_HOP_NEW);
    n.code = COAP_PUT;
    CHECK_EQ(zone_hop_take(&t, other, dev, &n, &s2), ZONE_HOP_NEW);
    CHECK_EQ(zone_hop_take(&t, own, other, &n, &s2), ZONE_HOP_NEW);
    /* Released: taken anew. */
    zone_hop_release(&t, slot);
    CHECK_EQ(zone_hop_take(&t, dev, other, &n, &s2), ZONE_HOP_NEW);
    CHECK_EQ(s2, slot);
    zone_hop_release(&t, 99); /* out of range: nothing */
    /* Per destination: 5 for other so far, 3 more, then full. */
    for (uint16_t m = 10; m < 13; m++) {
        n.mid = m;
        CHECK_EQ(zone_hop_take(&t, dev, other, &n, &s2), ZONE_HOP_NEW);
    }
    n.mid = 13;
    CHECK_EQ(zone_hop_take(&t, dev, other, &n, &s2), ZONE_HOP_FULL);
    /* In all: 9 taken, 7 more for a third device, then full. */
    static const uint8_t third[8] = {0xC1, 0xC2, 0xC3, 0xC4, 0xC5, 0xC5, 0x1B, 0x00};
    for (uint16_t m = 20; m < 27; m++) {
        n.mid = m;
        CHECK_EQ(zone_hop_take(&t, dev, third, &n, &s2), m < 20u + ZONE_HOPS_PER_DST ? ZONE_HOP_NEW : ZONE_HOP_FULL);
    }
    n.mid = 30;
    CHECK_EQ(zone_hop_take(&t, own, third, &n, &s2), ZONE_HOP_FULL);
    zone_hop_release(&t, 3);
    CHECK_EQ(zone_hop_take(&t, own, third, &n, &s2), ZONE_HOP_NEW);
    CHECK_EQ(s2, 3);
}

int main(void) {
    test_capture();
    test_vectors();
    test_matrix();
    test_answer();
    test_text();
    test_relay_vectors();
    test_relay_matrix();
    test_hops();
    return TEST_REPORT("test_zone");
}
