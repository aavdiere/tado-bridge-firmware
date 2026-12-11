/* Host tests for src/extui.c (#65 step 2): the z/extui read and write byte
 * for byte against freedo's builders (vectors_freedo.h, freedo f6ded80),
 * the endpoint text, the decision whether to write (freedo's cases of
 * tado/extui_read_test.go at 9dcb9b8), and the exchanges: when a read is
 * due, spacing, one exchange per device, at most EXTUI_BUSY_MAX in flight,
 * retries and giving up, answers matched by Message ID and token, the log
 * lines. */
#include "extui.h"

#include "coap.h"
#include "lowpan.h"

#include "test.h"
#include "vectors_freedo.h"

#include <stdlib.h>

static const uint8_t own[8]  = {0x10, 0x20, 0x30, 0x40, 0x50, 0xC5, 0x1B, 0x00};
static const uint8_t dev1[8] = {0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xC5, 0x1B, 0x00};
static const uint8_t dev2[8] = {0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xC5, 0x1B, 0x00};
static const uint8_t dev3[8] = {0xC1, 0xC2, 0xC3, 0xC4, 0xC5, 0xC5, 0x1B, 0x00};

/* --- Bytes against freedo ------------------------------------------------------- */
static void test_vectors(void) {
    for (unsigned i = 0; i < sizeof v_extui / sizeof v_extui[0]; i++) {
        uint8_t coap[EXTUI_COAP_MAX], dg[LOWPAN_PKT_MAX];
        size_t  n = extui_build_get(coap, sizeof coap, v_extui[i].get_mid, v_extui[i].get_tok.p);
        CHECK(n > 0);
        size_t dl = lowpan_build_udp_ll(
            dg, sizeof dg, v_extui[i].own.p, v_extui[i].dev.p, 4005, 5683, coap, n);
        CHECK_EQ(dl, v_extui[i].get.n);
        CHECK_MEM(dg, v_extui[i].get.p, v_extui[i].get.n);
        CHECK_EQ(lowpan_frag_count(dg, dl), 1u);

        n = extui_build_put(
            coap, sizeof coap, v_extui[i].put_mid, v_extui[i].put_tok.p, v_extui[i].own.p);
        CHECK(n > 0);
        dl = lowpan_build_udp_ll(
            dg, sizeof dg, v_extui[i].own.p, v_extui[i].dev.p, 4005, 5683, coap, n);
        CHECK_EQ(dl, v_extui[i].put.n);
        CHECK_MEM(dg, v_extui[i].put.p, v_extui[i].put.n);
        /* The link layer reserves two frames for a request. */
        CHECK(lowpan_frag_count(dg, dl) >= 1u && lowpan_frag_count(dg, dl) <= 2u);
        /* Too small a buffer: nothing. */
        CHECK_EQ(extui_build_put(coap, n - 1u, 1, v_extui[i].put_tok.p, v_extui[i].own.p), 0);
        CHECK_EQ(extui_build_get(coap, 10, 1, v_extui[i].get_tok.p), 0);
    }
    /* The longest endpoint text there can be (every group of the
     * identifier but the fixed 21b four digits): 30 characters, so the
     * write is at most 9 + 93 bytes: two frames. */
    static const uint8_t wide[8] = {0xFF, 0xEE, 0xDD, 0xCC, 0xBB, 0xC5, 0x1B, 0x00};
    char                 t[64];
    CHECK_EQ(extui_endpoint(wide, 's', t, sizeof t), 30);
    CHECK(strcmp(t, "[aaaa::21b:c5bb:ccdd:eeff]/z/s") == 0);
    CHECK_EQ(extui_endpoint(wide, 'p', t, 30), 0); /* no room for the NUL */
    CHECK_EQ(extui_endpoint(wide, 'p', t, 31), 30);
    CHECK(strcmp(t, "[aaaa::21b:c5bb:ccdd:eeff]/z/p") == 0);
}

/* --- What a body holds ---------------------------------------------------------- */
static size_t body_of(uint8_t *b, const char *s, const char *p) {
    size_t n = 0;
    b[n++]   = 0x01;
    b[n++]   = 0xD4;
    b[n++]   = (uint8_t)strlen(s);
    memcpy(b + n, s, strlen(s));
    n += strlen(s);
    b[n++] = 0x01;
    b[n++] = 0xD5;
    b[n++] = (uint8_t)strlen(p);
    memcpy(b + n, p, strlen(p));
    return n + strlen(p);
}

static void test_holds(void) {
    char s[64], p[64], cs[80], cp[80];
    CHECK(extui_endpoint(own, 's', s, sizeof s) > 0);
    CHECK(extui_endpoint(own, 'p', p, sizeof p) > 0);
    snprintf(cs, sizeof cs, "coap://%s", s);
    snprintf(cp, sizeof cp, "coap://%s", p);
    uint8_t          b[300];
    enum extui_holds hs, hp;

    /* freedo's cases (TestExtuiReadAnswerDecidesTheWrite). */
    size_t n = body_of(b, s, p);
    CHECK(extui_body_holds(b, n, own, &hs, &hp));
    CHECK(hs == EXTUI_OURS && hp == EXTUI_OURS);
    n = body_of(b, cs, cp);
    CHECK(extui_body_holds(b, n, own, &hs, &hp));
    CHECK(!extui_body_holds(v_extui_other_body.p, v_extui_other_body.n, own, &hs, &hp));
    CHECK(hs == EXTUI_OTHER && hp == EXTUI_OTHER);
    n = body_of(b, s, "[aaaa::21b:c507:1:2]/z/p");
    CHECK(!extui_body_holds(b, n, own, &hs, &hp));
    CHECK(hs == EXTUI_OURS && hp == EXTUI_OTHER);
    memset(b, 0, 12);
    CHECK(!extui_body_holds(b, 12, own, &hs, &hp)); /* empty store: zero fill */
    CHECK(hs == EXTUI_MISSING && hp == EXTUI_MISSING);
    CHECK(!extui_body_holds(NULL, 0, own, &hs, &hp)); /* no body */
    CHECK(hs == EXTUI_MISSING && hp == EXTUI_MISSING);

    /* As a device answers: its whole 134-byte buffer, zero after the
     * records (freedo docs/PROTOCOL.md, read of 2026-12-03). */
    memset(b, 0, sizeof b);
    n = body_of(b, s, p);
    CHECK(n < 134u);
    CHECK(extui_body_holds(b, 134, own, &hs, &hp));
    /* Order does not matter; the meas first, as the bridge writes it. */
    n                      = body_of(b, p, s);
    b[1]                   = 0xD5;
    b[3u + strlen(p) + 1u] = 0xD4;
    CHECK(extui_body_holds(b, n, own, &hs, &hp));
    /* Our endpoints swapped: both another node's. */
    n = body_of(b, p, s);
    CHECK(!extui_body_holds(b, n, own, &hs, &hp));
    CHECK(hs == EXTUI_OTHER && hp == EXTUI_OTHER);
    /* Another tag between them is skipped; a zero-length record is fill. */
    n = body_of(b, s, p);
    uint8_t c[300];
    memcpy(c, b, 3u + strlen(s));
    size_t m = 3u + strlen(s);
    c[m++]   = 0x01;
    c[m++]   = 0xD6;
    c[m++]   = 2;
    c[m++]   = 'x';
    c[m++]   = 'y';
    c[m++]   = 0x01;
    c[m++]   = 0xD5;
    c[m++]   = 0;
    memcpy(c + m, b + 3u + strlen(s), n - (3u + strlen(s)));
    m += n - (3u + strlen(s));
    CHECK(extui_body_holds(c, m, own, &hs, &hp));
    /* A truncated tail ends the parse: the record cut off is missing. */
    n = body_of(b, s, p);
    CHECK(!extui_body_holds(b, n - 1u, own, &hs, &hp));
    CHECK(hs == EXTUI_OURS && hp == EXTUI_MISSING);
    /* A value longer than 53 bytes: the device's parser gives up, so do we
     * (both another node's: the write is due). */
    n      = body_of(b, s, p);
    b[n++] = 0x01;
    b[n++] = 0xD6;
    b[n++] = 54;
    memset(b + n, 'a', 54);
    n += 54;
    CHECK(!extui_body_holds(b, n, own, &hs, &hp));
    CHECK(hs == EXTUI_OTHER && hp == EXTUI_OTHER);
    /* One character off, or a prefix only: another node's. */
    n = body_of(b, s, p);
    b[5] ^= 1;
    CHECK(!extui_body_holds(b, n, own, &hs, &hp));
    CHECK(hs == EXTUI_OTHER && hp == EXTUI_OURS);
    char shorter[64];
    snprintf(shorter, sizeof shorter, "%.*s", (int)strlen(s) - 1, s);
    n = body_of(b, shorter, p);
    CHECK(!extui_body_holds(b, n, own, &hs, &hp));
    CHECK(hs == EXTUI_OTHER);
}

/* --- Exchanges ---------------------------------------------------------------- */
static struct extui_ack xack; /* extui_answer()'s: an empty ACK due */
static uint32_t rnd_n = 0x12345678u;
static uint32_t next_rnd(void) {
    rnd_n = rnd_n * 1103515245u + 12345u;
    return rnd_n;
}

/* What a device answers to req. */
static size_t answer(uint8_t                *out,
                     size_t                  cap,
                     const struct extui_req *req,
                     uint8_t                 type,
                     uint8_t                 code,
                     const uint8_t          *body,
                     size_t                  bl) {
    struct coap_msg m;
    CHECK(coap_parse(req->coap, req->len, &m));
    struct coap_writer w;
    /* An empty message (RST, or ACK 0.00) has no token (RFC 7252 4.1): the
     * 4 bytes tado devices send (freedo docs/PROTOCOL.md:423-425). */
    bool empty = type == COAP_RST || (type == COAP_ACK && code == 0);
    coap_begin(&w, out, cap, type, code, m.mid, m.token, empty ? 0 : m.tkl);
    if (bl) {
        uint8_t cf = COAP_CF_OCTET_STREAM;
        coap_option(&w, COAP_OPT_CONTENT_FORMAT, &cf, 1);
        coap_payload(&w, body, bl);
    }
    CHECK(!w.overflow);
    return w.len;
}

/* Every log line: printable, no address of ours or of a device. */
static unsigned drain_log(void) {
    char     t[EXTUI_TEXT_MAX];
    unsigned n = 0;
    while (extui_log_next(t, sizeof t)) {
        n++;
        CHECK(strlen(t) > 10u && strlen(t) < EXTUI_TEXT_MAX);
        CHECK(strstr(t, "aaaa") == NULL && strstr(t, "a1a2") == NULL && strstr(t, "21b") == NULL);
        for (const char *c = t; *c; c++) {
            CHECK(*c >= 0x20 && *c < 0x7F);
        }
        if (getenv("EXTUI_LOG")) {
            printf("  extui: %s\n", t);
        }
    }
    return n;
}

static bool due(uint32_t now, bool may, struct extui_req *r) {
    return extui_due(now, next_rnd(), may, r);
}

/* A full exchange: read, our endpoints already: no write. */
static void test_read_same(void) {
    extui_init(own);
    struct extui_req r;
    uint32_t         t = 1000;
    extui_heard(dev1, false, t);
    CHECK(drain_log() == 1);
    CHECK(!due(t, true, &r));
    CHECK(!due(t + EXTUI_HEARD_DELAY_MS - 1u, true, &r));
    CHECK(!due(t + EXTUI_HEARD_DELAY_MS, false, &r)); /* the link's gates say no */
    t += EXTUI_HEARD_DELAY_MS;
    CHECK(due(t, true, &r));
    CHECK_MEM(r.dst, dev1, 8);
    CHECK(!r.write);
    struct coap_msg m;
    CHECK(coap_parse(r.coap, r.len, &m));
    CHECK(m.type == COAP_CON && m.code == COAP_GET && m.tkl == 4 && coap_path_is(&m, "z/extui"));
    CHECK_EQ(m.mid, r.mid);
    /* Not queued yet: asked again, the same device again. */
    struct extui_req r2;
    CHECK(due(t, true, &r2));
    CHECK_EQ(r2.slot, r.slot);
    extui_queued(&r2, EXTUI_Q_OK, t);
    CHECK_EQ(extui_stats()->reads, 1);
    CHECK(!due(t + 1u, true, &r)); /* in flight */
    /* More heard frames change nothing. */
    extui_heard(dev1, false, t);
    /* Its Enhanced ACK, then its answer: 2.05, our endpoints, zero after. */
    extui_report(EXTUI_ID(r2.slot, false), r2.dst, true, true, t + 900u);
    uint8_t body[134] = {0}, a[200];
    char    s[64], p[64];
    extui_endpoint(own, 's', s, sizeof s);
    extui_endpoint(own, 'p', p, sizeof p);
    body_of(body, s, p);
    size_t al = answer(a, sizeof a, &r2, COAP_ACK, COAP_CONTENT, body, sizeof body);
    CHECK(!extui_answer(dev2, a, al, t + 950u, &xack)); /* not this device's */
    CHECK(extui_answer(dev1, a, al, t + 950u, &xack));
    CHECK_EQ(extui_stats()->same, 1);
    CHECK_EQ(extui_stats()->writes, 0);
    /* Nothing more for it, ever, in this boot; its copy is late. */
    CHECK(!due(t + 3600000u, true, &r));
    CHECK(extui_answer(dev1, a, al, t + 2000u, &xack));
    CHECK_EQ(extui_stats()->late, 1);
    CHECK(drain_log() >= 3);
}

/* Another node's endpoints: the write follows at once (no read spacing),
 * as a PUT with ours; its 2.04 (or 2.01) ends it. */
static void test_read_write(void) {
    extui_init(own);
    struct extui_req r;
    uint32_t         t = 50000;
    extui_heard(dev1, true, t); /* paired */
    CHECK(!due(t + EXTUI_PAIRED_DELAY_MS - 1u, true, &r));
    t += EXTUI_PAIRED_DELAY_MS;
    CHECK(due(t, true, &r));
    extui_queued(&r, EXTUI_Q_OK, t);
    uint8_t a[200];
    size_t  al =
        answer(a, sizeof a, &r, COAP_ACK, COAP_CONTENT, v_extui_other_body.p, v_extui_other_body.n);
    /* The answer before the coordinator's report (its Enhanced ACK lost):
     * taken; the read's report after it changes nothing. */
    CHECK(extui_answer(dev1, a, al, t + 500u, &xack));
    extui_report(EXTUI_ID(r.slot, false), r.dst, true, false, t + 4000u);
    CHECK(due(t + 600u, true, &r));
    CHECK(r.write);
    CHECK(EXTUI_ID(r.slot, true) != EXTUI_ID(r.slot, false));
    struct coap_msg m;
    CHECK(coap_parse(r.coap, r.len, &m));
    CHECK(m.type == COAP_CON && m.code == COAP_PUT && coap_path_is(&m, "z/extui"));
    enum extui_holds hs, hp;
    CHECK(extui_body_holds(m.payload, m.payload_len, own, &hs, &hp));
    extui_queued(&r, EXTUI_Q_OK, t + 600u);
    CHECK_EQ(extui_stats()->writes, 1);
    extui_report(EXTUI_ID(r.slot, true), r.dst, false, false, t + 2000u); /* a MAC retry follows */
    extui_report(EXTUI_ID(r.slot, true), r.dst, true, true, t + 4000u);
    /* An answer with another token or Message ID is not ours. */
    al = answer(a, sizeof a, &r, COAP_ACK, COAP_CODE(2, 1), NULL, 0);
    a[4] ^= 0xFF;
    CHECK(!extui_answer(dev1, a, al, t + 4100u, &xack));
    a[4] ^= 0xFF;
    a[3] ^= 0x01;
    CHECK(!extui_answer(dev1, a, al, t + 4100u, &xack));
    a[3] ^= 0x01;
    CHECK(extui_answer(dev1, a, al, t + 4100u, &xack));
    CHECK_EQ(extui_stats()->written, 1);
    CHECK(!due(t + 100000u, true, &r));
    drain_log();

    /* A read answered 4.04: no write (freedo). */
    extui_init(own);
    extui_heard(dev2, false, t);
    CHECK(due(t + EXTUI_HEARD_DELAY_MS, true, &r));
    extui_queued(&r, EXTUI_Q_OK, t + EXTUI_HEARD_DELAY_MS);
    al = answer(a, sizeof a, &r, COAP_ACK, COAP_NOT_FOUND, NULL, 0);
    CHECK(extui_answer(dev2, a, al, t + EXTUI_HEARD_DELAY_MS + 100u, &xack));
    CHECK_EQ(extui_stats()->no_write, 1);
    CHECK(!due(t + 1000000u, true, &r));
    /* A write answered 4.00: refused, not tried again. */
    extui_init(own);
    extui_heard(dev2, false, t);
    CHECK(due(t + EXTUI_HEARD_DELAY_MS, true, &r));
    extui_queued(&r, EXTUI_Q_OK, t + EXTUI_HEARD_DELAY_MS);
    al = answer(a, sizeof a, &r, COAP_ACK, COAP_CONTENT, NULL, 0); /* no body: missing */
    CHECK(extui_answer(dev2, a, al, t + EXTUI_HEARD_DELAY_MS + 100u, &xack));
    CHECK(due(t + EXTUI_HEARD_DELAY_MS + 200u, true, &r) && r.write);
    extui_queued(&r, EXTUI_Q_OK, t + EXTUI_HEARD_DELAY_MS + 200u);
    al = answer(a, sizeof a, &r, COAP_ACK, COAP_BAD_REQUEST, NULL, 0);
    CHECK(extui_answer(dev2, a, al, t + EXTUI_HEARD_DELAY_MS + 300u, &xack));
    CHECK_EQ(extui_stats()->refused, 1);
    CHECK(!due(t + 1000000u, true, &r));
    /* A Reset to the read: refused. */
    extui_init(own);
    extui_heard(dev2, false, t);
    CHECK(due(t + EXTUI_HEARD_DELAY_MS, true, &r));
    extui_queued(&r, EXTUI_Q_OK, t + EXTUI_HEARD_DELAY_MS);
    al = answer(a, sizeof a, &r, COAP_RST, 0, NULL, 0);
    CHECK(extui_answer(dev2, a, al, t + EXTUI_HEARD_DELAY_MS + 100u, &xack));
    CHECK_EQ(extui_stats()->refused, 1);
    CHECK(!due(t + 1000000u, true, &r));
    /* An empty ACK, then the answer as a separate CON with our token. */
    extui_init(own);
    extui_heard(dev2, false, t);
    CHECK(due(t + EXTUI_HEARD_DELAY_MS, true, &r));
    extui_queued(&r, EXTUI_Q_OK, t + EXTUI_HEARD_DELAY_MS);
    al = answer(a, sizeof a, &r, COAP_ACK, 0, NULL, 0);
    /* The device's 4 bytes: 60 00 and our Message ID, no token (#65
     * review L1). Another Message ID is not ours. */
    CHECK_EQ(al, 4);
    CHECK_EQ(a[0], 0x60);
    CHECK_EQ(a[1], 0x00);
    a[3] ^= 0x01;
    CHECK(!extui_answer(dev2, a, al, t + EXTUI_HEARD_DELAY_MS + 100u, &xack));
    a[3] ^= 0x01;
    CHECK(extui_answer(dev2, a, al, t + EXTUI_HEARD_DELAY_MS + 100u, &xack));
    CHECK(!xack.due);
    CHECK(!due(t + EXTUI_HEARD_DELAY_MS + 200u, true, &r));
    al =
        answer(a, sizeof a, &r, COAP_CON, COAP_CONTENT, v_extui_other_body.p, v_extui_other_body.n);
    a[2] ^= 0x55; /* its own Message ID */
    uint16_t con_mid = (uint16_t)(a[2] << 8 | a[3]);
    /* With another token it is not ours. */
    a[4] ^= 0xFF;
    CHECK(!extui_answer(dev2, a, al, t + EXTUI_HEARD_DELAY_MS + 3000u, &xack));
    CHECK(!xack.due);
    a[4] ^= 0xFF;
    /* A CON: taken, and our empty ACK with its Message ID is due (#65
     * review L2). */
    CHECK(extui_answer(dev2, a, al, t + EXTUI_HEARD_DELAY_MS + 3000u, &xack));
    CHECK(xack.due);
    CHECK_EQ(xack.mid, con_mid);
    CHECK(due(t + EXTUI_HEARD_DELAY_MS + 3100u, true, &r) && r.write);
    /* Its retransmission (our ACK not there yet), after the exchange moved
     * on to the write with a new token: late, ACKed again, not for the
     * server; the write goes on. */
    CHECK(extui_answer(dev2, a, al, t + EXTUI_HEARD_DELAY_MS + 5000u, &xack));
    CHECK(xack.due);
    CHECK_EQ(xack.mid, con_mid);
    CHECK_EQ(extui_stats()->late, 1);
    extui_queued(&r, EXTUI_Q_OK, t + EXTUI_HEARD_DELAY_MS + 5000u);
    CHECK_EQ(extui_stats()->writes, 1);
    /* Another CON of the device with another Message ID and the old token:
     * not ours. */
    a[3] ^= 0x01;
    CHECK(!extui_answer(dev2, a, al, t + EXTUI_HEARD_DELAY_MS + 5100u, &xack));
    CHECK(!xack.due);
    a[3] ^= 0x01;
    /* The same copy once EXTUI_CON_COPY_MS have passed: not ours any more. */
    CHECK(extui_answer(dev2, a, al, t + EXTUI_HEARD_DELAY_MS + 5000u + EXTUI_CON_COPY_MS - 1u, &xack));
    CHECK(!extui_answer(dev2, a, al, t + EXTUI_HEARD_DELAY_MS + 5000u + 2u * EXTUI_CON_COPY_MS, &xack));
    CHECK(!xack.due);
    drain_log();
    /* The empty ACK we send. */
    uint8_t e[8];
    CHECK_EQ(extui_build_ack(e, sizeof e, 0xBEEFu), EXTUI_ACK_LEN);
    CHECK(e[0] == 0x60 && e[1] == 0x00 && e[2] == 0xBE && e[3] == 0xEF);
    CHECK_EQ(extui_build_ack(e, 3, 0xBEEFu), 0);
    /* An empty ACK that carries our token anyway, then a NON answer: both
     * taken, neither needs our ACK. */
    extui_init(own);
    extui_heard(dev2, false, t);
    CHECK(due(t + EXTUI_HEARD_DELAY_MS, true, &r));
    extui_queued(&r, EXTUI_Q_OK, t + EXTUI_HEARD_DELAY_MS);
    CHECK(coap_parse(r.coap, r.len, &m));
    struct coap_writer w;
    coap_begin(&w, a, sizeof a, COAP_ACK, 0, m.mid, m.token, m.tkl);
    CHECK(extui_answer(dev2, a, w.len, t + EXTUI_HEARD_DELAY_MS + 100u, &xack));
    CHECK(!xack.due);
    al = answer(a, sizeof a, &r, COAP_NON, COAP_NOT_FOUND, NULL, 0);
    CHECK(extui_answer(dev2, a, al, t + EXTUI_HEARD_DELAY_MS + 3000u, &xack));
    CHECK(!xack.due);
    CHECK_EQ(extui_stats()->no_write, 1);
    /* A piggybacked answer needs no ACK either. */
    uint32_t t2 = t + EXTUI_HEARD_DELAY_MS + EXTUI_READ_GAP_MS;
    extui_heard(dev2, true, t2);
    CHECK(due(t2 + EXTUI_PAIRED_DELAY_MS, true, &r));
    extui_queued(&r, EXTUI_Q_OK, t2 + EXTUI_PAIRED_DELAY_MS);
    al = answer(a, sizeof a, &r, COAP_ACK, COAP_NOT_FOUND, NULL, 0);
    CHECK(extui_answer(dev2, a, al, t2 + EXTUI_PAIRED_DELAY_MS + 100u, &xack));
    CHECK(!xack.due);
    drain_log();
}

/* No answer, not delivered, not queued: three tries, EXTUI_RETRY_MS apart,
 * then given up for the boot; a pairing starts it again. */
static void test_retries(void) {
    extui_init(own);
    struct extui_req r;
    uint32_t         t = 1u << 31; /* across the clock's wrap */
    t -= 70000u;
    extui_heard(dev1, false, t);
    t += EXTUI_HEARD_DELAY_MS;
    CHECK(due(t, true, &r));
    extui_queued(&r, EXTUI_Q_OK, t);
    extui_report(EXTUI_ID(r.slot, false), r.dst, true, true, t + 1000u);
    CHECK(!due(t + 1000u + EXTUI_ANSWER_MS - 1u, true, &r));
    t += 1000u + EXTUI_ANSWER_MS;
    CHECK(!due(t, true, &r)); /* timed out: the next try waits */
    CHECK_EQ(extui_stats()->failed_tries, 1);
    CHECK(!due(t + EXTUI_RETRY_MS - 1u, true, &r));
    t += EXTUI_RETRY_MS;
    CHECK(due(t, true, &r));
    uint16_t mid2 = r.mid;
    extui_queued(&r, EXTUI_Q_OK, t);
    extui_report(EXTUI_ID(r.slot, false), r.dst, true, false, t + 9000u); /* no MAC ACK */
    CHECK_EQ(extui_stats()->failed_tries, 2);
    t += 9000u + EXTUI_RETRY_MS;
    CHECK(due(t, true, &r));
    CHECK(r.mid != mid2); /* a new Message ID each send */
    extui_queued(&r, EXTUI_Q_FAILED, t);
    CHECK_EQ(extui_stats()->failed_tries, 3);
    CHECK_EQ(extui_stats()->gave_up, 1);
    CHECK(!due(t + 10u * EXTUI_RETRY_MS, true, &r));
    CHECK(drain_log() >= 4);
    /* A pairing reads it again. */
    extui_heard(dev1, true, t);
    CHECK(due(t + EXTUI_PAIRED_DELAY_MS, true, &r));
    /* Not a member any more: given up at once. */
    extui_queued(&r, EXTUI_Q_NOT_MEMBER, t + EXTUI_PAIRED_DELAY_MS);
    CHECK(!due(t + 10u * EXTUI_RETRY_MS, true, &r));
    /* A report that never came: not delivered after EXTUI_QUEUED_MAX_MS. */
    extui_heard(dev1, true, t);
    t += EXTUI_PAIRED_DELAY_MS;
    CHECK(due(t, true, &r));
    extui_queued(&r, EXTUI_Q_OK, t);
    CHECK(!due(t + EXTUI_QUEUED_MAX_MS - 1u, true, &r));
    unsigned f = extui_stats()->failed_tries;
    CHECK(!due(t + EXTUI_QUEUED_MAX_MS, true, &r));
    CHECK_EQ(extui_stats()->failed_tries, f + 1u);
    drain_log();
}

/* Reads spaced EXTUI_READ_GAP_MS; at most EXTUI_BUSY_MAX in flight; a
 * write goes ahead of reads; a pairing during an exchange reads again
 * after it; the table holds EXTUI_DEVICES. */
static void test_bounds(void) {
    extui_init(own);
    struct extui_req r1, r2, r3;
    uint32_t         t = 7000;
    extui_heard(dev1, false, t);
    extui_heard(dev2, false, t);
    extui_heard(dev3, false, t);
    t += EXTUI_HEARD_DELAY_MS;
    CHECK(due(t, true, &r1));
    CHECK_MEM(r1.dst, dev1, 8);
    extui_queued(&r1, EXTUI_Q_OK, t);
    CHECK(!due(t + EXTUI_READ_GAP_MS - 1u, true, &r2));
    t += EXTUI_READ_GAP_MS;
    CHECK(due(t, true, &r2));
    CHECK_MEM(r2.dst, dev2, 8);
    extui_queued(&r2, EXTUI_Q_OK, t);
    t += EXTUI_READ_GAP_MS;
    CHECK(!due(t, true, &r3)); /* two in flight */
    /* dev1 answers with another node's endpoints: its write is due, and
     * goes ahead of dev3's read (dev1's exchange is still the one). */
    uint8_t a[200];
    size_t  al = answer(a, sizeof a, &r1, COAP_ACK, COAP_CONTENT, NULL, 0);
    CHECK(extui_answer(dev1, a, al, t, &xack));
    CHECK(due(t, true, &r3));
    CHECK_MEM(r3.dst, dev1, 8);
    CHECK(r3.write);
    extui_queued(&r3, EXTUI_Q_OK, t);
    /* dev1 pairs again meanwhile: read again after the write. */
    extui_heard(dev1, true, t);
    al = answer(a, sizeof a, &r3, COAP_ACK, COAP_CHANGED, NULL, 0);
    CHECK(extui_answer(dev1, a, al, t + 100u, &xack));
    al = answer(a, sizeof a, &r2, COAP_ACK, COAP_NOT_FOUND, NULL, 0);
    CHECK(extui_answer(dev2, a, al, t + 100u, &xack));
    /* Now dev3's read (it was due first), then dev1's again. */
    t += EXTUI_PAIRED_DELAY_MS;
    CHECK(due(t, true, &r3));
    CHECK_MEM(r3.dst, dev3, 8);
    extui_queued(&r3, EXTUI_Q_OK, t);
    CHECK(!due(t + EXTUI_READ_GAP_MS - 1u, true, &r1));
    CHECK(due(t + EXTUI_READ_GAP_MS, true, &r1));
    CHECK_MEM(r1.dst, dev1, 8);
    CHECK(!r1.write);
    drain_log();

    /* The table: EXTUI_DEVICES; one more is counted every time, and logged
     * at most once a minute (#65 review nit 2). */
    extui_init(own);
    uint8_t w[8] = {0, 0, 0, 0, 0x77, 0xC5, 0x1B, 0x00};
    for (unsigned i = 0; i < EXTUI_DEVICES + 1u; i++) {
        w[0] = (uint8_t)i;
        extui_heard(w, false, t);
        CHECK_EQ(drain_log(), 1);
    }
    CHECK_EQ(extui_stats()->full, 1);
    extui_heard(w, false, t + EXTUI_FULL_LOG_MS - 1u);
    CHECK_EQ(drain_log(), 0);
    CHECK_EQ(extui_stats()->full, 2);
    extui_heard(w, false, t + EXTUI_FULL_LOG_MS);
    CHECK_EQ(drain_log(), 1);
    CHECK_EQ(extui_stats()->full, 3);
    /* A device that left the member set is forgotten: its slot takes the
     * new one, whose read is due as for any device first heard. */
    uint8_t gone[8];
    memcpy(gone, w, 8);
    gone[0] = 5;
    extui_forget(gone);
    CHECK_EQ(extui_stats()->forgotten, 1);
    extui_forget(gone); /* not there any more: nothing */
    CHECK_EQ(extui_stats()->forgotten, 1);
    extui_heard(w, false, t);
    CHECK_EQ(extui_stats()->full, 3);
    CHECK_EQ(drain_log(), 2);
    /* Forgotten during an exchange: the coordinator's report for its
     * request is not taken for the device that has the slot now. */
    extui_init(own);
    extui_heard(dev1, false, t);
    CHECK(due(t + EXTUI_HEARD_DELAY_MS, true, &r1));
    extui_queued(&r1, EXTUI_Q_OK, t + EXTUI_HEARD_DELAY_MS);
    extui_forget(dev1);
    extui_heard(dev2, false, t + EXTUI_HEARD_DELAY_MS);
    CHECK(due(t + 2u * EXTUI_HEARD_DELAY_MS + EXTUI_READ_GAP_MS, true, &r2));
    CHECK_EQ(r2.slot, r1.slot);
    extui_queued(&r2, EXTUI_Q_OK, t + 2u * EXTUI_HEARD_DELAY_MS + EXTUI_READ_GAP_MS);
    unsigned f = extui_stats()->failed_tries;
    extui_report(EXTUI_ID(r1.slot, false), r1.dst, true, false, t + 2u * EXTUI_HEARD_DELAY_MS + EXTUI_READ_GAP_MS + 1u);
    CHECK_EQ(extui_stats()->failed_tries, f);
    extui_report(EXTUI_ID(r2.slot, false), r2.dst, true, false, t + 2u * EXTUI_HEARD_DELAY_MS + EXTUI_READ_GAP_MS + 2u);
    CHECK_EQ(extui_stats()->failed_tries, f + 1u);
    /* Its late answer is not taken either: for the server. */
    al = answer(a, sizeof a, &r1, COAP_ACK, COAP_NOT_FOUND, NULL, 0);
    CHECK(!extui_answer(dev1, a, al, t + 2u * EXTUI_HEARD_DELAY_MS + EXTUI_READ_GAP_MS + 3u, &xack));
    drain_log();
    /* The log ring overflows when nobody reads it; nothing breaks. */
    extui_init(own);
    for (unsigned i = 0; i < 20u; i++) {
        w[0] = (uint8_t)i;
        extui_heard(w, false, t);
    }
    CHECK_EQ(extui_stats()->log_lost, 12);
    CHECK_EQ(drain_log(), 8);
}

int main(void) {
    test_vectors();
    test_holds();
    test_read_same();
    test_read_write();
    test_retries();
    test_bounds();
    return TEST_REPORT("test_extui");
}
