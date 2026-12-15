/* Host tests for src/icmp6.c (#88): a Neighbor Solicitation for one of the
 * bridge's addresses gets the Neighbor Advertisement the commercial bridge
 * sends (the bytes of freedo tado/icmp_test.go
 * TestNeighborSolicitationAnswered), an Echo Request the Echo Reply
 * (TestEchoRequestAnswered); everything else gets nothing. The checksums
 * are worked out here independently of src/lowpan.c. */
#include "icmp6.h"
#include "lowpan.h"

#include "test.h"

static const uint8_t own[8]   = {0x10, 0x20, 0x30, 0x40, 0x50, 0xC5, 0x1B, 0x00};
static const uint8_t dev[8]   = {0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xC5, 0x1B, 0x00};
static const uint8_t other[8] = {0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xC5, 0x1B, 0x00};

/* RFC 4443 checksum, written out on its own. */
static uint16_t cksum(const uint8_t src[16], const uint8_t dst[16], const uint8_t *m, size_t n) {
    uint32_t s = 0;
    for (unsigned i = 0; i < 16; i += 2) {
        s += (uint32_t)(src[i] << 8 | src[i + 1]) + (uint32_t)(dst[i] << 8 | dst[i + 1]);
    }
    s += (uint32_t)n + 58u;
    for (size_t i = 0; i < n; i++) {
        s += (i & 1u) ? m[i] : (uint32_t)m[i] << 8;
    }
    while (s >> 16) {
        s = (s & 0xFFFFu) + (s >> 16);
    }
    return (uint16_t)~s;
}

static void set_cksum(const uint8_t src[16], const uint8_t dst[16], uint8_t *m, size_t n) {
    m[2]       = 0;
    m[3]       = 0;
    uint16_t c = cksum(src, dst, m, n);
    m[2]       = (uint8_t)(c >> 8);
    m[3]       = (uint8_t)c;
}

/* fe80:: (ctx0 false) or aaaa:: plus the IID of wire. */
static void addr(const uint8_t wire[8], bool ctx0, uint8_t out[16]) {
    memset(out, 0, 16);
    out[0] = ctx0 ? 0xAA : 0xFE;
    out[1] = ctx0 ? 0xAA : 0x80;
    for (unsigned i = 0; i < 8; i++) {
        out[8 + i] = wire[7 - i];
    }
    out[8] ^= 0x02;
}

/* The solicitation a device broadcasts for target, to its solicited-node
 * group (freedo neighborSolicit): IPHC 7b 39 3a 02 01 ff + 3 bytes, or from
 * aaaa:: (ctx0): 7b f9 00 3a 02 01 ff + 3 bytes. hop: the IPHC hop limit
 * code (3: 255, 2: 64). */
static size_t ns(uint8_t *p, const uint8_t *target, bool ctx0, unsigned hop, bool sllao) {
    uint8_t src[16], dst[16] = {0xFF, 0x02};
    addr(dev, ctx0, src);
    dst[11]  = 0x01;
    dst[12]  = 0xFF;
    memcpy(dst + 13, target + 13, 3);
    size_t i = 0;
    p[i++]   = (uint8_t)(0x78 | hop);
    p[i++]   = ctx0 ? 0xF9 : 0x39;
    if (ctx0) {
        p[i++] = 0x00;
    }
    p[i++] = 58;
    p[i++] = 0x02; /* ff02::1:ffXX:XXXX as ffXX::00XX:XXXX:XXXX (DAM 1) */
    memcpy(p + i, dst + 11, 5);
    i += 5;
    uint8_t *m = p + i;
    memset(m, 0, 24);
    m[0] = 135;
    memcpy(m + 8, target, 16);
    size_t n = 24;
    if (sllao) {
        m[n++] = 1;
        m[n++] = 2;
        for (unsigned k = 0; k < 8; k++) {
            m[n++] = dev[7 - k];
        }
        memset(m + n, 0, 6);
        n += 6;
    }
    set_cksum(src, dst, m, n);
    return i + n;
}

static void test_ns(void) {
    uint8_t p[128], out[128], self[16], dsta[16];
    addr(own, false, self);
    addr(dev, false, dsta);

    /* The captured form: answered with the advertisement's bytes. */
    size_t          n = ns(p, self, false, 3, true);
    enum icmp6_seen s;
    uint8_t         t = 0;
    size_t          a = icmp6_answer(p, n, dev, NULL, own, out, sizeof out, &s, &t);
    CHECK_EQ(s, ICMP6_SEEN_NS_OWN);
    CHECK_EQ(t, ICMP6_NA);
    CHECK_EQ(a, 3u + 40u);
    uint8_t want[43] = {0x7B, 0x33, 58, 136, 0, 0, 0, 0xE0, 0, 0, 0};
    memcpy(want + 11, self, 16);
    want[27] = 2;
    want[28] = 2;
    for (unsigned k = 0; k < 8; k++) {
        want[29 + k] = own[7 - k];
    }
    set_cksum(self, dsta, want + 3, 40);
    CHECK_MEM(out, want, sizeof want);
    CHECK_EQ(want[29], 0x00); /* 00 1b c5 ...: the EUI-64 as printed */
    CHECK_EQ(want[30], 0x1B);

    /* Without the source link-layer option, and unicast to our address
     * in a Data frame to us (IPHC 7b 33): the same answer. */
    uint8_t u[64] = {0x7B, 0x33, 58};
    memset(u + 3, 0, 24);
    u[3] = 135;
    memcpy(u + 3 + 8, self, 16);
    set_cksum(dsta, self, u + 3, 24);
    CHECK_EQ(icmp6_answer(u, 27, dev, own, own, out, sizeof out, &s, NULL), 43u);
    CHECK_EQ(s, ICMP6_SEEN_NS_OWN);
    CHECK_MEM(out, want, sizeof want);
    /* ... but not in a broadcast (no L2 destination to expand it from). */
    CHECK_EQ(icmp6_answer(u, 27, dev, NULL, own, out, sizeof out, &s, NULL), 0u);
    CHECK_EQ(s, ICMP6_SEEN_NONE);

    /* For our aaaa:: address, from the device's aaaa:: address: answered
     * in that scope, 7b f7 00 3a, the target the address asked for. */
    uint8_t g[16], gd[16];
    addr(own, true, g);
    addr(dev, true, gd);
    n = ns(p, g, true, 3, true);
    a = icmp6_answer(p, n, dev, NULL, own, out, sizeof out, &s, &t);
    CHECK_EQ(s, ICMP6_SEEN_NS_OWN);
    CHECK_EQ(a, 4u + 40u);
    CHECK_EQ(out[0], 0x7B);
    CHECK_EQ(out[1], 0xF7);
    CHECK_EQ(out[2], 0x00);
    CHECK_EQ(out[3], 58);
    CHECK_EQ(out[4], 136);
    CHECK_EQ(out[8], 0xE0);
    CHECK_MEM(out + 12, g, 16);
    CHECK_EQ(cksum(g, gd, out + 4, 40), 0);
    /* For our aaaa:: address from its fe80:: address: from our fe80::. */
    n = ns(p, g, false, 3, false);
    a = icmp6_answer(p, n, dev, NULL, own, out, sizeof out, &s, &t);
    CHECK_EQ(a, 43u);
    CHECK_MEM(out + 11, g, 16);
    CHECK_EQ(cksum(self, dsta, out + 3, 40), 0);
    /* The answer goes in one frame; a buffer too small gets none. */
    CHECK_EQ(icmp6_answer(p, n, dev, NULL, own, out, 42, &s, &t), 0u);
    CHECK_EQ(s, ICMP6_SEEN_NS_OWN);

    /* Not ours to answer: another node's address. */
    uint8_t oth[16];
    addr(other, false, oth);
    n = ns(p, oth, false, 3, true);
    CHECK_EQ(icmp6_answer(p, n, dev, NULL, own, out, sizeof out, &s, &t), 0u);
    CHECK_EQ(s, ICMP6_SEEN_OTHER);
    CHECK_EQ(t, 0);
    /* Hop limit 64 (RFC 4861 7.1.1): for us, but invalid. */
    n = ns(p, self, false, 2, true);
    CHECK_EQ(icmp6_answer(p, n, dev, NULL, own, out, sizeof out, &s, &t), 0u);
    CHECK_EQ(s, ICMP6_SEEN_NS_INVALID);
    /* An option of length 0. */
    n                     = ns(p, self, false, 3, true);
    uint8_t      *m       = p + 9;
    m[25]                 = 0;
    uint8_t srcd[16], mc[16] = {0xFF, 0x02};
    addr(dev, false, srcd);
    mc[11] = 0x01;
    mc[12] = 0xFF;
    memcpy(mc + 13, self + 13, 3);
    set_cksum(srcd, mc, m, n - 9);
    CHECK_EQ(icmp6_answer(p, n, dev, NULL, own, out, sizeof out, &s, &t), 0u);
    CHECK_EQ(s, ICMP6_SEEN_NS_INVALID);
    /* A bad checksum: nothing at all. */
    n = ns(p, self, false, 3, true);
    p[n - 1] ^= 1;
    CHECK_EQ(icmp6_answer(p, n, dev, NULL, own, out, sizeof out, &s, &t), 0u);
    CHECK_EQ(s, ICMP6_SEEN_NONE);
    /* To all nodes (ff02::1), not our group: invalid. */
    uint8_t q[64] = {0x7B, 0x3B, 58, 0x01};
    memset(q + 4, 0, 24);
    q[4] = 135;
    memcpy(q + 4 + 8, self, 16);
    uint8_t all[16] = {0xFF, 0x02};
    all[15]         = 1;
    set_cksum(srcd, all, q + 4, 24);
    CHECK_EQ(icmp6_answer(q, 28, dev, NULL, own, out, sizeof out, &s, &t), 0u);
    CHECK_EQ(s, ICMP6_SEEN_NS_INVALID);
    /* Duplicate address detection (source ::, SAC 1 SAM 0): not answered. */
    uint8_t dad[64] = {0x7B, 0x49, 58, 0x02, 0x01, 0xFF, self[13], self[14], self[15]};
    memset(dad + 9, 0, 24);
    dad[9] = 135;
    memcpy(dad + 9 + 8, self, 16);
    uint8_t zero[16] = {0};
    set_cksum(zero, mc, dad + 9, 24);
    CHECK_EQ(icmp6_answer(dad, 33, dev, NULL, own, out, sizeof out, &s, &t), 0u);
    CHECK_EQ(s, ICMP6_SEEN_NONE);
    /* A source that is not the L2 sender's: none (the answer could not
     * reach it with the destination elided). */
    n = ns(p, self, false, 3, true);
    CHECK_EQ(icmp6_answer(p, n, other, NULL, own, out, sizeof out, &s, &t), 0u);
    CHECK_EQ(s, ICMP6_SEEN_NONE);
    /* UDP, or an RS: not answered here. */
    static const uint8_t udp[] = {0x7E, 0x33, 0xF0, 0, 1, 0, 2, 0, 0, 1};
    CHECK_EQ(icmp6_answer(udp, sizeof udp, dev, own, own, out, sizeof out, &s, &t), 0u);
    CHECK_EQ(s, ICMP6_SEEN_NONE);
}

static void test_echo(void) {
    uint8_t self[16], src[16], g[16], gd[16], out[128];
    addr(own, false, self);
    addr(dev, false, src);
    addr(own, true, g);
    addr(dev, true, gd);
    /* freedo TestEchoRequestAnswered: 7a 33 3a, identifier 4040, sequence 0708. */
    uint8_t req[16] = {0x7A, 0x33, 58, 128, 0, 0, 0, 0x40, 0x40, 0x07, 0x08, 0xDE, 0xAD};
    set_cksum(src, self, req + 3, 10);
    enum icmp6_seen s;
    uint8_t         t = 0;
    size_t          a = icmp6_answer(req, 13, dev, own, own, out, sizeof out, &s, &t);
    CHECK_EQ(s, ICMP6_SEEN_ECHO_OWN);
    CHECK_EQ(t, ICMP6_ECHO_REPLY);
    CHECK_EQ(a, 13u);
    uint8_t want[13] = {0x7A, 0x33, 58, 129, 0, 0, 0, 0x40, 0x40, 0x07, 0x08, 0xDE, 0xAD};
    set_cksum(self, src, want + 3, 10);
    CHECK_MEM(out, want, sizeof want);
    /* Type 128 -> 129 is the only change: the checksum drops by 0x0100. */
    CHECK_EQ((uint16_t)((req[5] << 8 | req[6]) - (want[5] << 8 | want[6])), 0x0100);
    /* Echo Reply, code 1, a bad checksum, another node, a broadcast: none. */
    uint8_t x[16];
    memcpy(x, req, 13);
    x[3] = 129;
    set_cksum(src, self, x + 3, 10);
    CHECK_EQ(icmp6_answer(x, 13, dev, own, own, out, sizeof out, &s, &t), 0u);
    CHECK_EQ(s, ICMP6_SEEN_OTHER);
    memcpy(x, req, 13);
    x[4] = 1;
    set_cksum(src, self, x + 3, 10);
    CHECK_EQ(icmp6_answer(x, 13, dev, own, own, out, sizeof out, &s, &t), 0u);
    CHECK_EQ(s, ICMP6_SEEN_ECHO_OWN);
    memcpy(x, req, 13);
    x[12] ^= 1;
    CHECK_EQ(icmp6_answer(x, 13, dev, own, own, out, sizeof out, &s, &t), 0u);
    CHECK_EQ(s, ICMP6_SEEN_NONE);
    CHECK_EQ(icmp6_answer(req, 13, dev, other, own, out, sizeof out, &s, &t), 0u);
    CHECK_EQ(s, ICMP6_SEEN_NONE); /* its checksum is over our address */
    CHECK_EQ(icmp6_answer(req, 13, dev, NULL, own, out, sizeof out, &s, &t), 0u);
    /* To our aaaa:: address from its aaaa:: address (7a f7 00 3a): from
     * aaaa::. */
    uint8_t r2[16] = {0x7A, 0xF7, 0x00, 58, 128, 0, 0, 0, 0x12, 0x34, 0x00, 0x01};
    set_cksum(gd, g, r2 + 4, 8);
    a = icmp6_answer(r2, 12, dev, own, own, out, sizeof out, &s, &t);
    CHECK_EQ(a, 12u);
    CHECK_EQ(out[1], 0xF7);
    CHECK_EQ(out[4], 129);
    CHECK_EQ(cksum(g, gd, out + 4, 8), 0);
    /* Across the scopes (from fe80:: to aaaa::, IPHC 7a 73 + CID): none. */
    uint8_t r3[16] = {0x7A, 0xB7, 0x00, 58, 128, 0, 0, 0, 0x12, 0x34, 0x00, 0x01};
    set_cksum(src, g, r3 + 4, 8);
    CHECK_EQ(icmp6_answer(r3, 12, dev, own, own, out, sizeof out, &s, &t), 0u);
    CHECK_EQ(s, ICMP6_SEEN_ECHO_OWN);
    /* A reply that does not fit gets none. */
    CHECK_EQ(icmp6_answer(req, 13, dev, own, own, out, 12, &s, &t), 0u);
}

static void test_rs(void) {
    uint8_t src[16], all_r[16] = {0xFF, 0x02};
    addr(dev, false, src);
    all_r[15]      = 2;
    uint8_t rs[16] = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    set_cksum(src, all_r, rs + 4, 8);
    CHECK(icmp6_rs_unicast_ok(rs, 12, dev, NULL));
    CHECK(!icmp6_rs_unicast_ok(rs, 12, other, NULL)); /* not the sender's address */
    enum icmp6_seen s;
    uint8_t         out[64];
    CHECK_EQ(icmp6_answer(rs, 12, dev, NULL, own, out, sizeof out, &s, NULL), 0u);
    CHECK_EQ(s, ICMP6_SEEN_OTHER);
    uint8_t bad[16];
    memcpy(bad, rs, 12);
    bad[11] = 1;
    CHECK(!icmp6_rs_unicast_ok(bad, 12, dev, NULL)); /* checksum */
    /* Hop limit 64. */
    memcpy(bad, rs, 12);
    bad[0] = 0x7A;
    CHECK(!icmp6_rs_unicast_ok(bad, 12, dev, NULL));
    /* From the unspecified address (SAC 1 SAM 0): broadcast only. */
    uint8_t     un[16] = {0x7B, 0x4B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    uint8_t     zero[16] = {0};
    set_cksum(zero, all_r, un + 4, 8);
    CHECK(!icmp6_rs_unicast_ok(un, 12, dev, NULL));
    /* The zero checksum of the link tests' solicitations: not for unicast. */
    static const uint8_t z[] = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    CHECK(!icmp6_rs_unicast_ok(z, sizeof z, dev, NULL));
}

int main(void) {
    test_ns();
    test_echo();
    test_rs();
    return TEST_REPORT("test_icmp6");
}
