/* Host tests for src/pair_found.c: the joiner report (#41) on the stock
 * bridge's URI d/I/IB0000FT0100<digits>/pair/found (P8.2 capture B, #55;
 * #59). The request bytes come from tanoclo's own codec (ws-server/lib/
 * coap.js buildRequest with that path, the payload, contentFormat 42 and
 * option 2048 for req_session) for a made-up bridge serial IB1234567890,
 * a made-up network key 10 21 32 ... 0f (#59: the stock form, 05 10
 * <address> 06 10 <key>, option 12 = 42; P8.2 capture B, B1), and so do the
 * answer bytes (buildAck and buildAckWithPayload on coap.parse(req_session),
 * as handlePairFound() calls them, lib/handlers.js:197-211), for MID 0x1234,
 * token a1 b2 c3 d4 and a made-up device address fe80::21b:c500:102:304.
 * tanoclo's coap.parse() reads req_session back as path
 * d/I/IB0000FT01001234567890/pair/found, a payload of 36 bytes, and its
 * path classifier routes that path to pair_found
 * (lib/handlers/path-classifier.js:59; run against it with a stub
 * database). */
#include "pair_found.h"

#include "test.h"

#include <stdint.h>

static const uint8_t ipv6[16] = {
    0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x02, 0x1b, 0xc5, 0x00, 0x01, 0x02, 0x03, 0x04};
static const uint8_t ipv6_b[16] = {
    0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x02, 0x1b, 0xc5, 0x00, 0x09, 0x09, 0x09, 0x09};
static const uint8_t tok[4]     = {0xa1, 0xb2, 0xc3, 0xd4};
static const uint8_t session[8] = {1, 2, 3, 4, 5, 6, 7, 8};
#define SERIAL "IB1234567890"

static const uint8_t key[16] = {
    0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87, 0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f};

#define PAYLOAD_ADDR                                                                          \
    0xff, 0x05, 0x10, 0xfe, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x1b, 0xc5, 0x00, \
        0x01, 0x02, 0x03, 0x04
#define PAYLOAD                                                                                 \
    PAYLOAD_ADDR, 0x06, 0x10, 0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87, 0x98, 0xa9, 0xba, \
        0xcb, 0xdc, 0xed, 0xfe, 0x0f
/* Header, token, Uri-Path d / I / IB0000FT01001234567890 / pair / found. */
#define REQ_HEAD                                                                                  \
    0x44, 0x02, 0x12, 0x34, 0xa1, 0xb2, 0xc3, 0xd4, 0xb1, 0x64, 0x01, 0x49, 0x0d, 0x09, 0x49,     \
        0x42, 0x30, 0x30, 0x30, 0x30, 0x46, 0x54, 0x30, 0x31, 0x30, 0x30, 0x31, 0x32, 0x33, 0x34, \
        0x35, 0x36, 0x37, 0x38, 0x39, 0x30, 0x04, 0x70, 0x61, 0x69, 0x72, 0x05, 0x66, 0x6f, 0x75, \
        0x6e, 0x64
/* Option 12 = 42, then (req_session) option 2048 with the session token. */
static const uint8_t req_plain[]   = {REQ_HEAD, 0x11, 0x2a, PAYLOAD};
static const uint8_t req_session[] = {REQ_HEAD,
                                      0x11,
                                      0x2a,
                                      0xe8,
                                      0x06,
                                      0xe7,
                                      0x01,
                                      0x02,
                                      0x03,
                                      0x04,
                                      0x05,
                                      0x06,
                                      0x07,
                                      0x08,
                                      PAYLOAD};
/* A report without the key (its window had closed): 05 10 <address> only. */
static const uint8_t req_no_key[] = {REQ_HEAD,
                                     0x11,
                                     0x2a,
                                     0xe8,
                                     0x06,
                                     0xe7,
                                     0x01,
                                     0x02,
                                     0x03,
                                     0x04,
                                     0x05,
                                     0x06,
                                     0x07,
                                     0x08,
                                     PAYLOAD_ADDR};
/* buildAck(m, CODE_VALID): no device row with a factory key. */
static const uint8_t ack_203[] = {0x64, 0x43, 0x12, 0x34, 0xa1, 0xb2, 0xc3, 0xd4};
/* buildAck(m): the router's answer to a resent copy (coap-helpers.js sendCoAPAck). */
static const uint8_t ack_204[] = {0x64, 0x44, 0x12, 0x34, 0xa1, 0xb2, 0xc3, 0xd4};
/* buildAckWithPayload(m, CODE_CONTENT, 06 10 <16 x 5a>): a factory key. */
static const uint8_t ack_205[] = {0x64, 0x45, 0x12, 0x34, 0xa1, 0xb2, 0xc3, 0xd4, 0xff,
                                  0x06, 0x10, 0x5a, 0x5a, 0x5a, 0x5a, 0x5a, 0x5a, 0x5a,
                                  0x5a, 0x5a, 0x5a, 0x5a, 0x5a, 0x5a, 0x5a, 0x5a, 0x5a};

static bool all_zero(const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (b[i] != 0u) {
            return false;
        }
    }
    return true;
}

static void test_build(void) {
    struct pair_found_report r = {.has_key = true};
    memcpy(r.ipv6, ipv6, 16);
    memcpy(r.key, key, 16);
    uint8_t b[PAIR_FOUND_COAP_MAX + 8];
    size_t  n = pair_found_build(b, sizeof b, 0x1234, tok, NULL, SERIAL, &r);
    CHECK_EQ(n, sizeof req_plain);
    CHECK_MEM(b, req_plain, sizeof req_plain);
    n = pair_found_build(b, sizeof b, 0x1234, tok, session, SERIAL, &r);
    CHECK_EQ(n, sizeof req_session);
    CHECK_EQ(n, 97);
    CHECK_MEM(b, req_session, sizeof req_session);
    /* Too small: nothing, and no key bytes left in the buffer. */
    memset(b, 0xee, sizeof b);
    CHECK_EQ(pair_found_build(b, sizeof req_session - 1u, 0x1234, tok, session, SERIAL, &r), 0);
    CHECK(all_zero(b, sizeof req_session - 1u));
    /* The largest it gets: a serial of 16 without "IB", a segment of 28. */
    n = pair_found_build(b, sizeof b, 0x1234, tok, session, "XX12345678901234", &r);
    CHECK_EQ(n, PAIR_FOUND_COAP_MAX);
    CHECK_EQ(
        pair_found_build(b, PAIR_FOUND_COAP_MAX - 1u, 0x1234, tok, session, "XX12345678901234", &r),
        0);
    /* No serial, or one too long: no segment, no request. */
    CHECK_EQ(pair_found_build(b, sizeof b, 0x1234, tok, session, "", &r), 0);
    CHECK_EQ(pair_found_build(b, sizeof b, 0x1234, tok, session, "XX123456789012345", &r), 0);
    /* Without a key: the address only. */
    r.has_key = false;
    n         = pair_found_build(b, sizeof b, 0x1234, tok, session, SERIAL, &r);
    CHECK_EQ(n, sizeof req_no_key);
    CHECK_MEM(b, req_no_key, sizeof req_no_key);

    /* Our own parser reads it back as tanoclo does. */
    struct coap_msg m;
    CHECK(coap_parse(req_session, sizeof req_session, &m));
    CHECK_EQ(m.type, COAP_CON);
    CHECK_EQ(m.code, COAP_POST);
    CHECK(coap_path_is(&m, "d/I/IB0000FT01001234567890/pair/found"));
    /* The same segment as the pair request's path (src/pair_remote.h). */
    char seg[PAIR_REMOTE_SEGMENT_MAX];
    CHECK_EQ(pair_remote_segment(SERIAL, seg), 22);
    CHECK_MEM(seg, "IB0000FT01001234567890", 22);
    CHECK_EQ(m.payload_len, PAIR_FOUND_PAYLOAD_MAX);
    CHECK_EQ(m.payload[0], PAIR_FOUND_TAG_IPV6);
    CHECK_EQ(m.payload[1], 16);
    CHECK_MEM(m.payload + 2, ipv6, 16);
    CHECK_EQ(m.payload[18], PAIR_FOUND_TAG_KEY);
    CHECK_EQ(m.payload[19], 16);
    CHECK_MEM(m.payload + 20, key, 16);
}

static enum pair_found_answer answer_of(const uint8_t *b, size_t n, struct pair_found_tx *tx) {
    struct coap_msg m;
    if (!coap_parse(b, n, &m) || !pair_found_tx_match(tx, &m)) {
        return (enum pair_found_answer)99;
    }
    return pair_found_answer(&m);
}

static void test_answer(void) {
    struct pair_found_tx tx;
    pair_found_tx_start(&tx, 0x1234, tok, 0, 0);
    CHECK_EQ(answer_of(ack_203, sizeof ack_203, &tx), PAIR_FOUND_ANS_NO_KEY);
    CHECK_EQ(answer_of(ack_204, sizeof ack_204, &tx), PAIR_FOUND_ANS_NO_KEY);
    CHECK_EQ(answer_of(ack_205, sizeof ack_205, &tx), PAIR_FOUND_ANS_KEY);

    /* A key of another length, or under another tag, is not one. */
    uint8_t b[sizeof ack_205];
    memcpy(b, ack_205, sizeof b);
    b[10] = 0x0f;
    CHECK_EQ(answer_of(b, sizeof b, &tx), PAIR_FOUND_ANS_NO_KEY);
    memcpy(b, ack_205, sizeof b);
    b[9] = 0x05;
    CHECK_EQ(answer_of(b, sizeof b, &tx), PAIR_FOUND_ANS_NO_KEY);
    /* A value running past the end: not read. */
    CHECK_EQ(answer_of(ack_205, sizeof ack_205 - 1u, &tx), PAIR_FOUND_ANS_NO_KEY);

    /* Errors, an empty ACK and a Reset end it too. */
    static const uint8_t ack_404[] = {0x64, 0x84, 0x12, 0x34, 0xa1, 0xb2, 0xc3, 0xd4};
    static const uint8_t ack_503[] = {0x64, 0xa3, 0x12, 0x34, 0xa1, 0xb2, 0xc3, 0xd4};
    static const uint8_t empty[]   = {0x60, 0x00, 0x12, 0x34};
    static const uint8_t rst[]     = {0x70, 0x00, 0x12, 0x34};
    CHECK_EQ(answer_of(ack_404, sizeof ack_404, &tx), PAIR_FOUND_ANS_REFUSED);
    CHECK_EQ(answer_of(ack_503, sizeof ack_503, &tx), PAIR_FOUND_ANS_REFUSED);
    CHECK_EQ(answer_of(empty, sizeof empty, &tx), PAIR_FOUND_ANS_EMPTY);
    CHECK_EQ(answer_of(rst, sizeof rst, &tx), PAIR_FOUND_ANS_REFUSED);

    /* Not ours: another Message ID, another token, a request, or nothing
     * active. */
    static const uint8_t other_mid[] = {0x64, 0x43, 0x12, 0x35, 0xa1, 0xb2, 0xc3, 0xd4};
    static const uint8_t other_tok[] = {0x64, 0x43, 0x12, 0x34, 0xa1, 0xb2, 0xc3, 0xd5};
    static const uint8_t short_tok[] = {0x63, 0x43, 0x12, 0x34, 0xa1, 0xb2, 0xc3};
    static const uint8_t con[]       = {0x44, 0x02, 0x12, 0x34, 0xa1, 0xb2, 0xc3, 0xd4};
    struct coap_msg      m;
    CHECK(coap_parse(other_mid, sizeof other_mid, &m) && !pair_found_tx_match(&tx, &m));
    CHECK(coap_parse(other_tok, sizeof other_tok, &m) && !pair_found_tx_match(&tx, &m));
    CHECK(coap_parse(short_tok, sizeof short_tok, &m) && !pair_found_tx_match(&tx, &m));
    CHECK(coap_parse(con, sizeof con, &m) && !pair_found_tx_match(&tx, &m));
    tx.active = false;
    CHECK(coap_parse(ack_203, sizeof ack_203, &m) && !pair_found_tx_match(&tx, &m));
}

/* RFC 7252 4.2: sends at 0, T, 3T, 7T, 15T; given up at 31T. */
static void test_schedule(uint32_t t0, uint32_t rnd, uint32_t want_t) {
    struct pair_found_tx tx;
    pair_found_tx_start(&tx, 7, tok, t0, rnd);
    CHECK(tx.active);
    CHECK_EQ(tx.sends, 1);
    CHECK_EQ(tx.timeout_ms, want_t);
    static const uint32_t at[] = {1, 3, 7, 15};
    for (unsigned i = 0; i < 4u; i++) {
        uint32_t when = t0 + at[i] * want_t;
        CHECK_EQ(pair_found_tx_due(&tx, when - 1u), PAIR_FOUND_WAIT);
        CHECK_EQ(pair_found_tx_due(&tx, when), PAIR_FOUND_RESEND);
        CHECK_EQ(tx.sends, i + 2u);
        CHECK_EQ(pair_found_tx_due(&tx, when), PAIR_FOUND_WAIT);
    }
    CHECK_EQ(pair_found_tx_due(&tx, t0 + 31u * want_t - 1u), PAIR_FOUND_WAIT);
    CHECK_EQ(pair_found_tx_due(&tx, t0 + 31u * want_t), PAIR_FOUND_GIVE_UP);
    CHECK(!tx.active);
    CHECK_EQ(tx.sends, PAIR_FOUND_SENDS);
    CHECK_EQ(pair_found_tx_due(&tx, t0 + 100u * want_t), PAIR_FOUND_WAIT);
}

static void test_retransmit(void) {
    test_schedule(1000, 0, 2000);
    test_schedule(1000, 1000, 3000);
    test_schedule(1000, 1001, 2000);              /* rnd % 1001 */
    test_schedule(UINT32_MAX - 5000u, 500, 2500); /* across the clock's wrap */
    /* The longest: given up 93 s after the first send (MAX_TRANSMIT_WAIT). */
    CHECK_EQ(31u * 3000u, 93000u);
}

static void test_queue(void) {
    struct pair_found_report got;
    CHECK(!pair_found_peek(&got));
    pair_found_pop(); /* nothing to pop: no effect */
    CHECK(!pair_found_peek(&got));

    CHECK_EQ(pair_found_post(ipv6, key), PAIR_FOUND_QUEUED);
    CHECK(pair_found_peek(&got));
    CHECK_MEM(got.ipv6, ipv6, 16);
    CHECK(got.has_key);
    CHECK_MEM(got.key, key, 16);
    /* The same device again while its report is the one being sent: a
     * second report (it paired again); once more: already waiting. */
    CHECK_EQ(pair_found_post(ipv6, key), PAIR_FOUND_QUEUED);
    CHECK_EQ(pair_found_post(ipv6, NULL), PAIR_FOUND_ALREADY);
    CHECK_EQ(pair_found_post(ipv6_b, NULL), PAIR_FOUND_QUEUED);
    uint8_t c[16];
    memcpy(c, ipv6_b, 16);
    c[15] = 0x0a;
    CHECK_EQ(pair_found_post(c, key), PAIR_FOUND_QUEUED);
    /* Several devices of one window (#62): each its own report, up to
     * PAIR_FOUND_QUEUE (8). */
    CHECK_EQ(PAIR_FOUND_QUEUE, 8);
    for (unsigned i = 4; i < PAIR_FOUND_QUEUE; i++) {
        c[15] = (uint8_t)(0x20 + i);
        CHECK_EQ(pair_found_post(c, key), PAIR_FOUND_QUEUED);
    }
    /* Full at PAIR_FOUND_QUEUE: counted, nothing replaced. */
    c[15] = 0x0b;
    CHECK_EQ(pair_found_full_count(), 0);
    CHECK_EQ(pair_found_post(c, key), PAIR_FOUND_FULL);
    CHECK_EQ(pair_found_full_count(), 1);
    CHECK(pair_found_peek(&got));
    CHECK_MEM(got.ipv6, ipv6, 16); /* still the first */

    /* In order, each until popped; a slot posted without a key has none. */
    pair_found_pop();
    CHECK(pair_found_peek(&got) && memcmp(got.ipv6, ipv6, 16) == 0 && got.has_key);
    pair_found_pop();
    CHECK(pair_found_peek(&got) && memcmp(got.ipv6, ipv6_b, 16) == 0 && !got.has_key);
    CHECK(all_zero(got.key, 16));
    pair_found_pop();
    CHECK(pair_found_peek(&got) && got.ipv6[15] == 0x0a && got.has_key);
    pair_found_pop();
    for (unsigned i = 4; i < PAIR_FOUND_QUEUE; i++) {
        CHECK(pair_found_peek(&got) && got.ipv6[15] == 0x20 + i && got.has_key);
        pair_found_pop();
    }
    CHECK(!pair_found_peek(&got));

    /* Many rounds: the counters run on, the ring wraps; the slots popped
     * hold no key. */
    for (unsigned i = 0; i < 1000u; i++) {
        c[14] = (uint8_t)i;
        CHECK_EQ(pair_found_post(c, key), PAIR_FOUND_QUEUED);
        CHECK(pair_found_peek(&got) && got.ipv6[14] == (uint8_t)i);
        pair_found_pop();
    }
    CHECK(!pair_found_peek(&got));
    CHECK_EQ(pair_found_full_count(), 1);
}

/* #62 review L1: several joiners a few seconds apart. Every report's first
 * copy goes before any second copy, and a device's uplinks are held while
 * its report's first copy has not gone (pair_found_unsent()). The calls
 * follow src/session.c found_poll(): one copy in flight at a time. */
static void test_order(void) {
    struct pair_found_report got;
    CHECK(!pair_found_peek(&got) && !pair_found_second_peek(&got));
    CHECK_EQ(pair_found_next(0), PAIR_FOUND_NEXT_NONE);
    pair_found_first_done(true, 0); /* nothing queued: no effect */
    pair_found_second_done();
    CHECK_EQ(pair_found_next(0), PAIR_FOUND_NEXT_NONE);
    CHECK(!pair_found_unsent(ipv6, false));

    /* A pairs at 0: its first copy is next; its uplinks wait until sent. */
    CHECK_EQ(pair_found_post(ipv6, key), PAIR_FOUND_QUEUED);
    CHECK_EQ(pair_found_next(0), PAIR_FOUND_NEXT_FIRST);
    CHECK(pair_found_unsent(ipv6, false));
    CHECK(!pair_found_unsent(ipv6_b, false));
    CHECK(!pair_found_unsent(ipv6, true)); /* A's first copy in flight */
    /* Answered at 200: A waits for its second copy, due 10 s after the send. */
    pair_found_first_done(true, 0u + PAIR_FOUND_AGAIN_MS);
    CHECK(!pair_found_peek(&got));
    CHECK(!pair_found_unsent(ipv6, false));
    CHECK_EQ(pair_found_next(200), PAIR_FOUND_NEXT_NONE);
    CHECK_EQ(pair_found_next(PAIR_FOUND_AGAIN_MS - 1u), PAIR_FOUND_NEXT_NONE);

    /* B pairs at 9.5 s; at 10 s A's second copy is due, but B's first goes
     * first, and B's uplinks wait for it. */
    CHECK_EQ(pair_found_post(ipv6_b, key), PAIR_FOUND_QUEUED);
    CHECK(pair_found_unsent(ipv6_b, false));
    CHECK(!pair_found_unsent(ipv6, false));
    CHECK_EQ(pair_found_next(PAIR_FOUND_AGAIN_MS), PAIR_FOUND_NEXT_FIRST);
    CHECK(pair_found_peek(&got) && memcmp(got.ipv6, ipv6_b, 16) == 0);
    CHECK(!pair_found_unsent(ipv6_b, true)); /* sent at 10 s */
    pair_found_first_done(true, PAIR_FOUND_AGAIN_MS + PAIR_FOUND_AGAIN_MS);
    CHECK(!pair_found_unsent(ipv6_b, false));
    /* Then A's second copy, with its key; then B's once due. */
    CHECK_EQ(pair_found_next(PAIR_FOUND_AGAIN_MS + 300u), PAIR_FOUND_NEXT_SECOND);
    CHECK(pair_found_second_peek(&got) && memcmp(got.ipv6, ipv6, 16) == 0 && got.has_key);
    CHECK_MEM(got.key, key, 16);
    /* A third device pairs while A's second copy is in flight: held until
     * its own first copy went, which comes before B's second copy. */
    uint8_t c[16];
    memcpy(c, ipv6_b, 16);
    c[15] = 0x33;
    CHECK_EQ(pair_found_post(c, NULL), PAIR_FOUND_QUEUED);
    CHECK(pair_found_unsent(c, false));
    pair_found_second_done(); /* A answered: A is done */
    CHECK_EQ(pair_found_next(2u * PAIR_FOUND_AGAIN_MS), PAIR_FOUND_NEXT_FIRST);
    CHECK(pair_found_peek(&got) && got.ipv6[15] == 0x33 && !got.has_key);
    /* Refused: no second copy for it. */
    pair_found_first_done(false, 0);
    CHECK(!pair_found_unsent(c, false));
    CHECK_EQ(pair_found_next(2u * PAIR_FOUND_AGAIN_MS - 1u), PAIR_FOUND_NEXT_NONE);
    CHECK_EQ(pair_found_next(2u * PAIR_FOUND_AGAIN_MS), PAIR_FOUND_NEXT_SECOND);
    CHECK(pair_found_second_peek(&got) && memcmp(got.ipv6, ipv6_b, 16) == 0);
    pair_found_second_done();
    CHECK_EQ(pair_found_next(UINT32_MAX), PAIR_FOUND_NEXT_NONE);
    CHECK(!pair_found_second_peek(&got));

    /* The second copies full (8 waiting, far from due): a new report's
     * first copy waits until one of them has gone. */
    uint32_t t0 = UINT32_MAX - 1000u; /* due times across the clock's wrap */
    for (unsigned i = 0; i < PAIR_FOUND_SECONDS; i++) {
        c[15] = (uint8_t)(0x40 + i);
        CHECK_EQ(pair_found_post(c, key), PAIR_FOUND_QUEUED);
        CHECK_EQ(pair_found_next(t0), PAIR_FOUND_NEXT_FIRST);
        pair_found_first_done(true, t0 + PAIR_FOUND_AGAIN_MS + i);
    }
    c[15] = 0x50;
    CHECK_EQ(pair_found_post(c, key), PAIR_FOUND_QUEUED);
    CHECK_EQ(pair_found_next(t0), PAIR_FOUND_NEXT_NONE);
    CHECK(pair_found_unsent(c, false));
    CHECK_EQ(pair_found_next(t0 + PAIR_FOUND_AGAIN_MS), PAIR_FOUND_NEXT_SECOND);
    CHECK(pair_found_second_peek(&got) && got.ipv6[15] == 0x40);
    pair_found_second_done();
    CHECK_EQ(pair_found_next(t0 + PAIR_FOUND_AGAIN_MS), PAIR_FOUND_NEXT_FIRST);
    pair_found_first_done(true, t0 + 2u * PAIR_FOUND_AGAIN_MS);
    /* The rest in order: 0x41 ... 0x47, then 0x50. */
    for (unsigned i = 1; i < PAIR_FOUND_SECONDS; i++) {
        CHECK_EQ(pair_found_next(t0 + PAIR_FOUND_AGAIN_MS + i), PAIR_FOUND_NEXT_SECOND);
        CHECK(pair_found_second_peek(&got) && got.ipv6[15] == 0x40 + i);
        pair_found_second_done();
    }
    CHECK_EQ(pair_found_next(t0 + 2u * PAIR_FOUND_AGAIN_MS - 1u), PAIR_FOUND_NEXT_NONE);
    CHECK_EQ(pair_found_next(t0 + 2u * PAIR_FOUND_AGAIN_MS), PAIR_FOUND_NEXT_SECOND);
    CHECK(pair_found_second_peek(&got) && got.ipv6[15] == 0x50);
    pair_found_second_done();
    CHECK_EQ(pair_found_next(t0), PAIR_FOUND_NEXT_NONE);
    memset(&got, 0, sizeof got);
}

int main(void) {
    test_build();
    test_answer();
    test_retransmit();
    test_queue();
    test_order();
    return TEST_REPORT("test_pair_found");
}
