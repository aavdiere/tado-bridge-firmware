/* Host tests for src/report.c: the bridge's own reports PUT neighbors,
 * act and err (#59, owner decision 4), as the stock bridge sends them
 * (P8.2 capture A sections 2, 3, 8; capture B, B1). The request bytes come
 * from tanoclo's own codec (ws-server/lib/coap.js buildRequest with
 * contentFormat 42, option 27 for neighbors and option 2048) for a made-up
 * bridge serial IB1234567890, MID 0x1234, token a1 b2 c3 d4, session token
 * 01..08, own address fe80::21b:c5ff:fe00:1 and a device at
 * fe80::21b:c500:102:304; tanoclo's lib/tlv.js decode() reads them back as
 * 0x01d0 / 0x01d1, 0x01fc = 01 and 0x01a3 = 00200002. The answers are
 * buildAckWithOptions() with Block1 echoed, as sendCoAPAck() sends them. */
#include "report.h"

#include "test.h"

#include <stdint.h>

static const uint8_t tok[4]     = {0xa1, 0xb2, 0xc3, 0xd4};
static const uint8_t session[8] = {1, 2, 3, 4, 5, 6, 7, 8};
static const uint8_t own[16]    = {
    0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x02, 0x1b, 0xc5, 0xff, 0xfe, 0x00, 0x00, 0x01};
static const uint8_t dev[16] = {
    0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x02, 0x1b, 0xc5, 0x00, 0x01, 0x02, 0x03, 0x04};
#define SERIAL "IB1234567890"

/* Header, token, Uri-Path d / IB1234567890. */
#define HEAD                                                                                  \
    0x44, 0x03, 0x12, 0x34, 0xa1, 0xb2, 0xc3, 0xd4, 0xb1, 0x64, 0x0c, 0x49, 0x42, 0x31, 0x32, \
        0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x30
#define SESSION 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08
static const uint8_t req_nbrs[] = {
    HEAD, 0x09, 0x6e, 0x65,    0x69, 0x67, 0x68, 0x62, 0x6f, 0x72, 0x73, /* neighbors */
    0x11, 0x2a,                                                          /* 12 = 42 */
    0xd1, 0x02, 0x02,                                                    /* Block1 0x02 */
    0xe8, 0x06, 0xd8, SESSION, 0xff, 0x01, 0xd0, 0x10, 0xfe, 0x80, 0,    0,
    0,    0,    0,    0,       0x02, 0x1b, 0xc5, 0xff, 0xfe, 0x00, 0x00, 0x01,
    0x01, 0xd1, 0x13, 0x01,    0xd2, 0x10, 0xfe, 0x80, 0,    0,    0,    0,
    0,    0,    0x02, 0x1b,    0xc5, 0x00, 0x01, 0x02, 0x03, 0x04};
static const uint8_t req_act[] = {HEAD,
                                  0x03,
                                  0x61,
                                  0x63,
                                  0x74,
                                  0x11,
                                  0x2a,
                                  0xe8,
                                  0x06,
                                  0xe7,
                                  SESSION,
                                  0xff,
                                  0x01,
                                  0xfc,
                                  0x01,
                                  0x01};
static const uint8_t req_err[] = {HEAD,
                                  0x03,
                                  0x65,
                                  0x72,
                                  0x72,
                                  0x11,
                                  0x2a,
                                  0xe8,
                                  0x06,
                                  0xe7,
                                  SESSION,
                                  0xff,
                                  0x01,
                                  0xa3,
                                  0x04,
                                  0x00,
                                  0x20,
                                  0x00,
                                  0x02};

static void test_bytes(void) {
    uint8_t b[REPORT_COAP_MAX + 8];
    size_t  n = report_build(b,
                             sizeof b,
                             0x1234,
                             tok,
                             SERIAL,
                             "neighbors",
                             true,
                             0,
                             false,
                             session,
                             req_nbrs + sizeof req_nbrs - 41u,
                             41u);
    CHECK_EQ(n, sizeof req_nbrs);
    CHECK_EQ(n, 91);
    CHECK_MEM(b, req_nbrs, sizeof req_nbrs);
    static const uint8_t act1[] = {0x01, 0xfc, 0x01, 0x01};
    n = report_build(b, sizeof b, 0x1234, tok, SERIAL, "act", false, 0, false, session, act1, 4);
    CHECK_EQ(n, sizeof req_act);
    CHECK_MEM(b, req_act, sizeof req_act);
    static const uint8_t err[] = {0x01, 0xa3, 0x04, 0x00, 0x20, 0x00, 0x02};
    n = report_build(b, sizeof b, 0x1234, tok, SERIAL, "err", false, 0, false, session, err, 7);
    CHECK_EQ(n, sizeof req_err);
    CHECK_MEM(b, req_err, sizeof req_err);

    /* The neighbors payload from the table. */
    struct report r;
    report_init(&r, 0);
    report_heard(&r, dev, 0);
    uint8_t  p[REPORT_NBR_PAYLOAD_MAX];
    unsigned k;
    CHECK_EQ(report_neighbors_payload(&r, own, p, &k), 41);
    CHECK_EQ(k, 1);
    CHECK_MEM(p, req_nbrs + sizeof req_nbrs - 41u, 41);

    /* The largest request: a 16-character serial and a full block. */
    uint8_t full[REPORT_BLOCK] = {0};
    n                          = report_build(b,
                                              sizeof b,
                                              0xffff,
                                              tok,
                                              "XX12345678901234",
                                              "neighbors",
                                              true,
                                              5,
                                              true,
                                              session,
                                              full,
                                              sizeof full);
    CHECK(n > 0u && n <= REPORT_COAP_MAX);
    CHECK_EQ(report_build(b,
                          n - 1u,
                          0xffff,
                          tok,
                          "XX12345678901234",
                          "neighbors",
                          true,
                          5,
                          true,
                          session,
                          full,
                          sizeof full),
             0);
    /* The table full: every entry fits the payload. */
    for (unsigned i = 0; i < REPORT_NBR_MAX; i++) {
        uint8_t a[16];
        memcpy(a, dev, 16);
        a[15] = (uint8_t)(0x40u + i);
        report_heard(&r, a, 1);
    }
    CHECK_EQ(r.nbr_n, REPORT_NBR_MAX);
    CHECK_EQ(report_neighbors_payload(&r, own, p, &k), REPORT_NBR_PAYLOAD_MAX);
    CHECK_EQ(k, REPORT_NBR_MAX);
}

/* --- Scheduling ------------------------------------------------------------------- */
static uint16_t next_mid = 0x100;
static uint32_t rnd0(void) {
    return 0; /* token 00 00 00 00, first timeout 2 s */
}
static const struct report_ctx ctx = {
    .serial = SERIAL, .own = own, .session = session, .mid = &next_mid, .rnd = rnd0};

/* The request just built: its Uri-Path's last segment, its Block1 and the
 * payload. */
struct sent {
    char     name[16];
    bool     has_block;
    uint32_t num;
    bool     more;
    uint8_t  payload[REPORT_BLOCK];
    size_t   plen;
    uint16_t mid;
};

static void parse_sent(const struct report *r, struct sent *s) {
    struct coap_msg m;
    memset(s, 0, sizeof *s);
    CHECK(coap_parse(r->msg, r->msg_len, &m));
    CHECK_EQ(m.type, COAP_CON);
    CHECK_EQ(m.code, COAP_PUT);
    s->mid             = m.mid;
    size_t         pos = 0, vl;
    unsigned       num = 0, seg = 0;
    const uint8_t *v;
    while (coap_next_option(&m, &pos, &num, &v, &vl)) {
        if (num == COAP_OPT_URI_PATH) {
            if (seg == 0u) {
                CHECK(vl == 1u && v[0] == 'd');
            } else if (seg == 1u) {
                CHECK(vl == strlen(SERIAL) && memcmp(v, SERIAL, vl) == 0);
            } else if (vl < sizeof s->name) {
                memcpy(s->name, v, vl);
                s->name[vl] = '\0';
            }
            seg++;
        }
    }
    unsigned szx;
    s->has_block = coap_block1(&m, &s->num, &s->more, &szx);
    if (s->has_block) {
        CHECK_EQ(szx, REPORT_BLOCK_SZX);
    }
    CHECK(m.payload_len <= sizeof s->payload);
    memcpy(s->payload, m.payload, m.payload_len);
    s->plen = m.payload_len;
}

/* An ACK from the server to the request in flight. */
static bool answer(struct report *r, uint8_t code, uint32_t now, struct report_out *o) {
    uint8_t            b[32];
    struct coap_writer w;
    struct coap_msg    m;
    coap_begin(&w, b, sizeof b, COAP_ACK, code, r->tx.mid, r->token, REPORT_TOKEN_LEN);
    CHECK(coap_parse(b, w.len, &m));
    return report_answer(r, &m, now, o);
}

static uint32_t err_value(const struct sent *s) {
    CHECK_EQ(s->plen, 7);
    return (uint32_t)s->payload[3] << 24 | (uint32_t)s->payload[4] << 16
           | (uint32_t)s->payload[5] << 8 | s->payload[6];
}

/* Polls every 10 ms from *now to until, answering every request at once
 * with 2.04 (2.31 for a block with more); counts the reports of each kind
 * finished and records the last request of each. */
struct tally {
    unsigned    nbrs, act, err;
    struct sent last_nbrs, last_act, last_err;
    uint32_t    nbrs_at[32];
};

static void run(struct report *r, uint32_t *now, uint32_t until, struct tally *t) {
    for (; (int32_t)(*now - until) < 0; *now += 10u) {
        struct report_out o;
        enum report_do    d = report_poll(r, &ctx, *now, &o);
        if (d != REPORT_SEND) {
            continue;
        }
        struct sent s;
        parse_sent(r, &s);
        CHECK_EQ(s.mid, o.mid);
        bool more = s.has_block && s.more;
        CHECK(answer(r, more ? COAP_CONTINUE : COAP_CHANGED, *now, &o));
        if (!o.done) {
            continue;
        }
        if (o.kind == REPORT_NEIGHBORS) {
            if (t->nbrs < 32u) {
                t->nbrs_at[t->nbrs] = *now;
            }
            t->nbrs++;
            t->last_nbrs = s;
        } else if (o.kind == REPORT_ACT) {
            t->act++;
            t->last_act = s;
        } else {
            t->err++;
            t->last_err = s;
        }
    }
}

static void test_login_run(void) {
    struct report r;
    struct tally  t   = {0};
    uint32_t      now = 500;
    report_init(&r, 0);
    /* Nothing before the login. */
    run(&r, &now, 1000, &t);
    CHECK_EQ(t.nbrs + t.act + t.err, 0);
    report_session(&r, true, now);
    uint32_t t0 = now;
    /* The run: 0, 10, ..., 80, 120 s; err 0 once at the login; no act. */
    run(&r, &now, t0 + 170000u, &t);
    CHECK_EQ(t.nbrs, REPORT_RUN_LEN);
    for (unsigned i = 0; i < REPORT_RUN_LEN; i++) {
        CHECK_EQ(t.nbrs_at[i] - t0, report_run_s[i] * 1000u);
    }
    CHECK(t.last_nbrs.has_block && t.last_nbrs.num == 0u && !t.last_nbrs.more);
    CHECK_EQ(t.last_nbrs.plen, 19); /* 0x01d0 only: no device */
    CHECK_MEM(t.last_nbrs.payload + 3, own, 16);
    CHECK_EQ(t.act, 0);
    CHECK_EQ(t.err, 1);
    CHECK_EQ(err_value(&t.last_err), 0);
    CHECK(!t.last_err.has_block);
    /* Three minutes after the boot with no device: err 2 (bit 1). */
    run(&r, &now, 179990u, &t);
    CHECK_EQ(t.err, 1);
    run(&r, &now, 181000u, &t);
    CHECK_EQ(t.err, 2);
    CHECK_EQ(err_value(&t.last_err), REPORT_ERR_NO_DEVICE);
    /* Quiet: nothing more. */
    unsigned before = t.nbrs + t.act + t.err;
    run(&r, &now, 1000000u, &t);
    CHECK_EQ(t.nbrs + t.act + t.err, before);

    /* A device joins: a run 10 s later listing it; err back to 0. */
    report_heard(&r, dev, now);
    uint32_t tj = now;
    run(&r, &now, tj + 9990u, &t);
    CHECK_EQ(t.nbrs, REPORT_RUN_LEN);
    CHECK_EQ(t.err, 3);
    CHECK_EQ(err_value(&t.last_err), 0);
    run(&r, &now, tj + 10010u, &t);
    CHECK_EQ(t.nbrs, REPORT_RUN_LEN + 1u);
    CHECK_EQ(t.last_nbrs.plen, 41);
    CHECK_MEM(t.last_nbrs.payload + 25, dev, 16);
    run(&r, &now, tj + 200000u, &t);
    CHECK_EQ(t.nbrs, 2u * REPORT_RUN_LEN - 1u); /* slots 10 ... 120 s */
    /* Heard again: no change, no run. */
    before         = t.nbrs;
    uint32_t heard = now;
    report_heard(&r, dev, now);
    run(&r, &now, now + 200000u, &t);
    CHECK_EQ(t.nbrs, before);

    /* Not heard for an hour: gone, a run without it, and err 2 three
     * minutes later. */
    run(&r, &now, heard + REPORT_NBR_EXPIRE_MS + 20000u, &t);
    CHECK_EQ(r.nbr_n, 0);
    CHECK_EQ(t.last_nbrs.plen, 19);
    CHECK_EQ(err_value(&t.last_err), 0);
    run(&r, &now, heard + REPORT_NBR_EXPIRE_MS + REPORT_ERR_GRACE_MS + 1000u, &t);
    CHECK_EQ(err_value(&t.last_err), REPORT_ERR_NO_DEVICE);
}

static void test_act_and_reconnect(void) {
    struct report r;
    struct tally  t   = {0};
    uint32_t      now = 0;
    report_init(&r, 0);
    report_heard(&r, dev, 0);
    report_session(&r, true, now);
    run(&r, &now, 200000u, &t);
    CHECK_EQ(t.err, 1);
    CHECK_EQ(err_value(&t.last_err), 0);
    /* The window opens, then closes: act 1, act 0. */
    report_pairing(&r, true);
    report_pairing(&r, true);
    run(&r, &now, now + 1000u, &t);
    CHECK_EQ(t.act, 1);
    CHECK_EQ(t.last_act.plen, 4);
    CHECK_EQ(t.last_act.payload[3], 1);
    report_pairing(&r, false);
    run(&r, &now, now + 1000u, &t);
    CHECK_EQ(t.act, 2);
    CHECK_EQ(t.last_act.payload[3], 0);

    /* The window opens while the session is down: act 1 in the next one;
     * that session is a reconnect: err with bit 21, 5 s later without. */
    report_session(&r, false, now);
    report_pairing(&r, true);
    run(&r, &now, now + 5000u, &t);
    CHECK_EQ(t.act, 2);
    report_session(&r, true, now);
    uint32_t t1 = now;
    run(&r, &now, t1 + 4000u, &t);
    CHECK_EQ(t.act, 3);
    CHECK_EQ(t.last_act.payload[3], 1);
    CHECK_EQ(t.err, 2);
    CHECK_EQ(err_value(&t.last_err), REPORT_ERR_RECONNECT);
    run(&r, &now, t1 + 6000u, &t);
    CHECK_EQ(t.err, 3);
    CHECK_EQ(err_value(&t.last_err), 0);
    run(&r, &now, t1 + 200000u, &t);
    CHECK_EQ(t.err, 3);
}

/* Three or more neighbours: more than one 64-byte block. */
static void test_blocks(void) {
    struct report r;
    report_init(&r, 0);
    for (unsigned i = 0; i < 3u; i++) {
        uint8_t a[16];
        memcpy(a, dev, 16);
        a[15] = (uint8_t)i;
        report_heard(&r, a, 0);
    }
    report_session(&r, true, 100);
    struct report_out o;
    struct sent       s;
    CHECK_EQ(report_poll(&r, &ctx, 100, &o), REPORT_SEND);
    CHECK_EQ(o.kind, REPORT_NEIGHBORS);
    CHECK_EQ(o.nbrs, 3);
    CHECK_EQ(o.blocks, 2); /* 19 + 3 x 22 = 85 bytes */
    parse_sent(&r, &s);
    CHECK(s.has_block && s.num == 0u && s.more);
    CHECK_EQ(s.plen, 64);
    uint8_t first_token[4];
    memcpy(first_token, r.token, 4);
    uint16_t m0 = s.mid;
    /* A duplicate 2.04 for another MID is not taken; nothing more until
     * the 2.31. */
    CHECK_EQ(report_poll(&r, &ctx, 200, &o), REPORT_IDLE);
    CHECK(answer(&r, COAP_CONTINUE, 210, &o));
    CHECK(!o.done);
    CHECK_EQ(report_poll(&r, &ctx, 220, &o), REPORT_SEND);
    parse_sent(&r, &s);
    CHECK(s.has_block && s.num == 1u && !s.more);
    CHECK_EQ(s.plen, 21);
    CHECK(s.mid != m0);
    CHECK_MEM(r.token, first_token, 4); /* one transfer, one token */
    CHECK(answer(&r, COAP_CHANGED, 230, &o));
    CHECK(o.done);
    CHECK_EQ(o.block, 1);
    /* A 2.04 to a block with more ends the transfer too. */
    report_session(&r, false, 300);
    report_session(&r, true, 400);
    CHECK_EQ(report_poll(&r, &ctx, 400, &o), REPORT_SEND);
    CHECK(answer(&r, COAP_CHANGED, 410, &o));
    CHECK(o.done);
}

static void test_retransmit(void) {
    struct report r;
    report_init(&r, 0);
    report_heard(&r, dev, 0);
    report_session(&r, true, 0);
    struct report_out o;
    /* neighbors, answered; then err 0 with no answer: 4 resends, given
     * up after 62 s (T = 2 s); told anyway, so it is not sent again. */
    CHECK_EQ(report_poll(&r, &ctx, 0, &o), REPORT_SEND);
    CHECK(answer(&r, COAP_CHANGED, 5, &o));
    CHECK_EQ(report_poll(&r, &ctx, 10, &o), REPORT_SEND);
    CHECK_EQ(o.kind, REPORT_ERR);
    uint8_t  first[REPORT_COAP_MAX];
    size_t   fl = r.msg_len;
    uint16_t m  = o.mid;
    memcpy(first, r.msg, fl);
    unsigned resends = 0;
    uint32_t now     = 10;
    for (; now < 70000u; now += 10u) {
        enum report_do d = report_poll(&r, &ctx, now, &o);
        if (d == REPORT_RESEND) {
            resends++;
            CHECK_EQ(o.mid, m);
            CHECK_EQ(r.msg_len, fl);
            CHECK_MEM(r.msg, first, fl); /* the same bytes */
        } else if (d == REPORT_GIVE_UP) {
            break;
        } else {
            CHECK(d == REPORT_IDLE);
        }
    }
    CHECK_EQ(resends, 4);
    CHECK_EQ(now, 10u + 31u * 2000u);
    CHECK_EQ(o.kind, REPORT_ERR);
    CHECK(o.done);
    /* A late answer to it: not ours any more. */
    CHECK(!answer(&r, COAP_CHANGED, now + 5u, &o));
    /* The run's slots that passed meanwhile are skipped: the rest of the
     * run, and err is not sent again. */
    struct tally t = {0};
    now += 10u;
    run(&r, &now, now + 130000u, &t);
    CHECK_EQ(t.err, 0);
    CHECK_EQ(t.nbrs, 4); /* 70, 80, 120 s, and the slot due at once (60 s) */
    CHECK_EQ(report_poll(&r, &ctx, now, &o), REPORT_IDLE);

    /* A refusal ends a report and is not resent. */
    report_pairing(&r, true);
    CHECK_EQ(report_poll(&r, &ctx, now + 10u, &o), REPORT_SEND);
    CHECK_EQ(o.kind, REPORT_ACT);
    CHECK(answer(&r, COAP_CODE(4, 1), now + 20u, &o));
    CHECK(o.done);
    CHECK_EQ(o.code, COAP_CODE(4, 1));
    CHECK_EQ(report_poll(&r, &ctx, now + 10000u, &o), REPORT_IDLE);

    /* The session ends with a report in flight: dropped, sent again in
     * the next session. */
    report_pairing(&r, false);
    CHECK_EQ(report_poll(&r, &ctx, now + 10010u, &o), REPORT_SEND);
    CHECK_EQ(o.kind, REPORT_ACT);
    report_session(&r, false, now + 10020u);
    CHECK_EQ(report_poll(&r, &ctx, now + 20000u, &o), REPORT_IDLE);
    report_session(&r, true, now + 30000u);
    CHECK_EQ(report_poll(&r, &ctx, now + 30000u, &o), REPORT_SEND);
    CHECK_EQ(o.kind, REPORT_NEIGHBORS); /* the login's run first */
    CHECK(answer(&r, COAP_CHANGED, now + 30010u, &o));
    CHECK_EQ(report_poll(&r, &ctx, now + 30020u, &o), REPORT_SEND);
    CHECK_EQ(o.kind, REPORT_ACT);
    CHECK_EQ(o.value, 0);
}

/* A full table: the device heard longest ago makes room. */
static void test_full(void) {
    struct report r;
    report_init(&r, 0);
    uint8_t a[16];
    memcpy(a, dev, 16);
    for (unsigned i = 0; i < REPORT_NBR_MAX; i++) {
        a[15] = (uint8_t)i;
        report_heard(&r, a, 1000u + i);
    }
    a[15] = 0;
    report_heard(&r, a, 5000); /* the first, heard again */
    a[15] = 0x99;
    report_heard(&r, a, 6000);
    CHECK_EQ(r.nbr_n, REPORT_NBR_MAX);
    bool has1 = false, has99 = false, has0 = false;
    for (unsigned i = 0; i < REPORT_NBR_MAX; i++) {
        has0 |= r.nbr[i].ipv6[15] == 0u;
        has1 |= r.nbr[i].ipv6[15] == 1u;
        has99 |= r.nbr[i].ipv6[15] == 0x99u;
    }
    CHECK(has0 && has99 && !has1);
}

int main(void) {
    test_bytes();
    test_login_run();
    test_act_and_reconnect();
    test_blocks();
    test_retransmit();
    test_full();
    return TEST_REPORT("test_report");
}
