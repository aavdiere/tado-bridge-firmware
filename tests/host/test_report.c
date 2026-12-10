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

#include "fwupd.h"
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

    /* The last block of 64 devices' report (#61): NUM 22, a two-byte
     * Block1 value 01 62. Bytes from tanoclo's buildRequest() with
     * extraOptions Block1 = encodeBlock2(22, 0, 2) and option 2048; its
     * decodeBlock() reads {num 22, more 0, szx 2}. The payload is the
     * last 19 bytes of the 1427: 0x01d2 of the 64th device,
     * fe80::21b:c500:102:33f. */
    static const uint8_t req_last[] = {
        HEAD, 0x09, 0x6e, 0x65,    0x69, 0x67, 0x68, 0x62, 0x6f, 0x72, 0x73, /* neighbors */
        0x11, 0x2a,                                                          /* 12 = 42 */
        0xd2, 0x02, 0x01, 0x62,                                              /* Block1 0x0162 */
        0xe8, 0x06, 0xd8, SESSION, 0xff, 0x01, 0xd2, 0x10, 0xfe, 0x80, 0,    0,
        0,    0,    0,    0,       0x02, 0x1b, 0xc5, 0x00, 0x01, 0x02, 0x03, 0x3f};
    n = report_build(b,
                     sizeof b,
                     0x1234,
                     tok,
                     SERIAL,
                     "neighbors",
                     true,
                     22,
                     false,
                     session,
                     req_last + sizeof req_last - 19u,
                     19);
    CHECK_EQ(n, sizeof req_last);
    CHECK_MEM(b, req_last, sizeof req_last);

    /* The largest request: a 16-character serial and a full block with a
     * two-byte Block1 (the highest NUM of 64 devices, more set). */
    uint8_t  full[REPORT_BLOCK] = {0};
    uint32_t last_num           = (REPORT_NBR_PAYLOAD_MAX + REPORT_BLOCK - 1u) / REPORT_BLOCK - 1u;
    CHECK_EQ(last_num, 22);
    n = report_build(b,
                     sizeof b,
                     0xffff,
                     tok,
                     "XX12345678901234",
                     "neighbors",
                     true,
                     last_num,
                     true,
                     session,
                     full,
                     sizeof full);
    CHECK(n > 0u && n <= REPORT_COAP_MAX);
    CHECK_EQ(n, REPORT_COAP_MAX); /* exactly: REPORT_COAP_MAX counts the two-byte Block1 */
    CHECK_EQ(report_build(b,
                          n - 1u,
                          0xffff,
                          tok,
                          "XX12345678901234",
                          "neighbors",
                          true,
                          last_num,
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
    unsigned    nbrs, act, err, fw, sen;
    struct sent last_nbrs, last_act, last_err, last_fw;
    uint32_t    nbrs_at[32], sen_at[32];
    char        order[16][16]; /* the first reports' names, in order */
    unsigned    n;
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
        if (t->n < 16u) {
            memcpy(t->order[t->n], s.name, sizeof s.name);
        }
        t->n++;
        if (o.kind == REPORT_FW) {
            CHECK_EQ(strcmp(s.name, "state"), 0);
            t->fw++;
            t->last_fw = s;
        } else if (o.kind == REPORT_SEN) {
            CHECK_EQ(strcmp(s.name, "sen"), 0);
            CHECK_EQ(s.plen, 4);
            CHECK(s.payload[0] == 0x01 && s.payload[1] == 0x60 && s.payload[2] == 1
                  && s.payload[3] == 2);
            if (t->sen < 32u) {
                t->sen_at[t->sen] = *now;
            }
            t->sen++;
        } else if (o.kind == REPORT_NEIGHBORS) {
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

/* 64 devices (#61, owner decision 2026-12-10): 1427 bytes in 23 blocks,
 * NUM 0-22, two-byte Block1 values from NUM 16 on; the blocks put
 * together are the payload, as tanoclo reassembles them by address and
 * token (ws-server/lib/message-router/index.js:576-631). */
static void test_blocks_64(void) {
    struct report r;
    report_init(&r, 0);
    for (unsigned i = 0; i < REPORT_NBR_MAX; i++) {
        uint8_t a[16];
        memcpy(a, dev, 16);
        a[15] = (uint8_t)i;
        report_heard(&r, a, 0);
    }
    CHECK_EQ(r.nbr_n, 64);
    uint8_t  want[REPORT_NBR_PAYLOAD_MAX], got[REPORT_NBR_PAYLOAD_MAX];
    unsigned k;
    size_t   wl = report_neighbors_payload(&r, own, want, &k), gl = 0;
    CHECK_EQ(wl, 1427);
    CHECK_EQ(k, 64);
    report_session(&r, true, 100);
    uint32_t          now = 100;
    struct report_out o;
    struct sent       s;
    uint8_t           token[4];
    for (uint32_t num = 0; num < 23u; num++, now += 20u) {
        CHECK_EQ(report_poll(&r, &ctx, now, &o), REPORT_SEND);
        CHECK_EQ(o.kind, REPORT_NEIGHBORS);
        CHECK_EQ(o.blocks, 23);
        CHECK(r.msg_len <= REPORT_COAP_MAX);
        parse_sent(&r, &s);
        CHECK(s.has_block && s.num == num && s.more == (num < 22u));
        CHECK_EQ(strcmp(s.name, "neighbors"), 0);
        if (num == 0u) {
            memcpy(token, r.token, 4);
        }
        CHECK_MEM(r.token, token, 4); /* one transfer, one token */
        /* The Block1 option's value: one byte up to NUM 15, two after. */
        struct coap_msg m;
        size_t          pos = 0, vl = 0;
        unsigned        opt = 0;
        const uint8_t  *v;
        CHECK(coap_parse(r.msg, r.msg_len, &m));
        while (coap_next_option(&m, &pos, &opt, &v, &vl) && opt != COAP_OPT_BLOCK1) {
        }
        CHECK_EQ(opt, COAP_OPT_BLOCK1);
        CHECK_EQ(vl, num < 16u ? 1u : 2u);
        CHECK(gl + s.plen <= sizeof got);
        memcpy(got + gl, s.payload, s.plen);
        gl += s.plen;
        CHECK(answer(&r, num < 22u ? COAP_CONTINUE : COAP_CHANGED, now + 10u, &o));
        CHECK_EQ(o.done, num == 22u);
    }
    CHECK_EQ(gl, wl);
    CHECK_MEM(got, want, wl);
    CHECK(o.kind == REPORT_NEIGHBORS && o.done && o.block == 22u);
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
    CHECK_EQ(o.kind, REPORT_SEN);
    CHECK(answer(&r, COAP_CHANGED, 10, &o));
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

/* --- fw/state and sen (#59, owner decisions 2026-12-09) ------------------------- */
static size_t unhex(const char *h, uint8_t *out) {
    size_t n = 0;
    for (; h[0] && h[1]; h += 2) {
        unsigned v;
        CHECK_EQ(sscanf(h, "%2x", &v), 1);
        out[n++] = (uint8_t)v;
    }
    return n;
}

/* Made-up values: running 256.0 confirmed, no candidate, previous 256.5
 * confirmed, build abc1234, reset 4, first report since the boot. Bytes
 * from tanoclo's buildRequest() (contentFormat 42, option 2048); its
 * tlv.decode() reads the ten fields back. */
static const char fw_req_hex[] =
    "44031234a1b2c3d4b1640c494231323334353637383930026677057374617465112ae806e7"
    "0102030405060708ff01a00108003a024000003b010e0035020000003902400500360100003c010a"
    "0210076162633132333401800104014c0101";
static const char sen_req_hex[] =
    "44031234a1b2c3d4b1640c4942313233343536373839300373656e112ae806e70102030405060708ff"
    "01600102";

static struct report_fw fw_example(void) {
    struct report_fw f = {.known    = true,
                          .run_ver  = 0x4000,
                          .run_st   = 14,
                          .prev_ver = 0x4005,
                          .prev_st  = 10,
                          .reset    = 4};
    memcpy(f.build, "abc1234", 7);
    return f;
}

static void test_fw_bytes(void) {
    uint8_t want[128], b[REPORT_COAP_MAX], p[REPORT_FW_PAYLOAD_MAX];
    size_t  wn = unhex(fw_req_hex, want);
    CHECK_EQ(wn, 95);
    struct report_fw f = fw_example();
    CHECK_EQ(report_fw_payload(&f, true, p), REPORT_FW_PAYLOAD_MAX);
    CHECK_MEM(p, want + wn - REPORT_FW_PAYLOAD_MAX, REPORT_FW_PAYLOAD_MAX);
    size_t n =
        report_build(b, sizeof b, 0x1234, tok, SERIAL, "fw/state", false, 0, false, session, p, 49);
    CHECK_EQ(n, wn);
    CHECK_MEM(b, want, wn);
    /* Without 0x014c: the last TLV dropped. */
    CHECK_EQ(report_fw_payload(&f, false, p), REPORT_FW_PAYLOAD_MAX - 4u);
    CHECK_MEM(p, want + wn - REPORT_FW_PAYLOAD_MAX, REPORT_FW_PAYLOAD_MAX - 4u);
    /* The largest: a 16-character serial. */
    CHECK(report_build(b,
                       sizeof b,
                       0x1234,
                       tok,
                       "XX12345678901234",
                       "fw/state",
                       false,
                       0,
                       false,
                       session,
                       want + wn - 49u,
                       49)
          > 0u);
    static const uint8_t sen[] = {0x01, 0x60, 0x01, 0x02};
    wn                         = unhex(sen_req_hex, want);
    n = report_build(b, sizeof b, 0x1234, tok, SERIAL, "sen", false, 0, false, session, sen, 4);
    CHECK_EQ(n, wn);
    CHECK_MEM(b, want, wn);

    /* Versions: major 256, FW_VERSION the rest; saturated at 0x7fff (positive
     * as an int16) above 16383. */
    CHECK_EQ(report_fw_version(0), 0x4000);
    CHECK_EQ(report_fw_version(63), 0x403f);
    CHECK_EQ(report_fw_version(64), 0x4040); /* 257.0 */
    CHECK_EQ(report_fw_version(16383), 0x7fff);
    CHECK_EQ(report_fw_version(16384), 0x7fff);
    CHECK_EQ(report_fw_version(0xffffffffu), 0x7fff);
}

/* The status bits from the update task's status. */
static void test_fw_from(void) {
    static const uint8_t ida[16] = {0xa1}, idb[16] = {0xb2}, idc[16] = {0xc3};
    struct fwupd_info    in;
    struct report_fw     f;
    memset(&in, 0, sizeof in);
    memcpy(in.run_id, ida, 16);
    in.run_fw = 3;
    /* Not known until both the boot state and the slots are read. */
    report_fw_from(&f, &in, "abc1234", 4);
    CHECK(!f.known);
    in.boot_read = true;
    report_fw_from(&f, &in, "abc1234", 4);
    CHECK(!f.known);
    in.slots_read = true;
    /* Flashed over SWD: no boot state, both slots empty. */
    report_fw_from(&f, &in, "abc1234", 4);
    CHECK(f.known);
    CHECK_EQ(f.run_ver, 0x4003);
    CHECK_EQ(f.run_st, 14);
    CHECK(f.cand_ver == 0 && f.cand_st == 0 && f.prev_ver == 0 && f.prev_st == 0);
    CHECK_MEM(f.build, "abc1234", 7);
    CHECK_EQ(f.reset, 4);
    /* A under test after an update from B: candidate A (image only), A
     * runs unconfirmed (6), previous B confirmed (10). */
    in.testing    = true;
    in.boot.state = FWIMG_BOOT_TESTING;
    memcpy(in.boot.cand_id, ida, 16);
    memcpy(in.boot.prev_id, idb, 16);
    in.slot[FWUPD_SLOT_CAND] = (struct fwupd_slot){.valid = true, .fw_version = 3};
    memcpy(in.slot[FWUPD_SLOT_CAND].id, ida, 16);
    in.slot[FWUPD_SLOT_PREV] = (struct fwupd_slot){.valid = true, .fw_version = 2};
    memcpy(in.slot[FWUPD_SLOT_PREV].id, idb, 16);
    report_fw_from(&f, &in, "abc1234", 2);
    CHECK_EQ(f.run_st, 6);
    CHECK_EQ(f.cand_ver, 0x4003);
    CHECK_EQ(f.cand_st, 2);
    CHECK_EQ(f.prev_ver, 0x4002);
    CHECK_EQ(f.prev_st, 10);
    CHECK_EQ(f.reset, 2);
    /* Confirmed: 14, 10, 10. */
    in.testing    = false;
    in.boot.state = FWIMG_BOOT_CONFIRMED;
    report_fw_from(&f, &in, "abc1234", 0);
    CHECK(f.run_st == 14 && f.cand_st == 10 && f.prev_st == 10);
    /* C written (PENDING): candidate C pending, not confirmed (3); the
     * previous slot holds A, the running image (10). */
    in.boot.state = FWIMG_BOOT_PENDING;
    memcpy(in.boot.cand_id, idc, 16);
    memcpy(in.boot.prev_id, ida, 16);
    memcpy(in.slot[FWUPD_SLOT_CAND].id, idc, 16);
    memcpy(in.slot[FWUPD_SLOT_PREV].id, ida, 16);
    report_fw_from(&f, &in, "abc1234", 0);
    CHECK(f.run_st == 14 && f.cand_st == 3 && f.prev_st == 10);
    /* Rolled back to A: the failed C is an image only. */
    in.boot.state = FWIMG_BOOT_ROLLED_BACK;
    report_fw_from(&f, &in, "abc1234", 0);
    CHECK(f.run_st == 14 && f.cand_st == 2 && f.prev_st == 10);
    /* A slot without a valid header: 0 and 0. */
    in.slot[FWUPD_SLOT_CAND].valid = false;
    report_fw_from(&f, &in, "abc1234", 0);
    CHECK(f.cand_ver == 0 && f.cand_st == 0);
}

/* The fw/state payload of the request just built. */
static bool fw_first_of(const struct sent *s) {
    CHECK(s->plen == REPORT_FW_PAYLOAD_MAX || s->plen == REPORT_FW_PAYLOAD_MAX - 4u);
    return s->plen == REPORT_FW_PAYLOAD_MAX;
}

static void test_fw_timing(void) {
    struct report    r;
    struct tally     t   = {0};
    uint32_t         now = 1000;
    struct report_fw f   = fw_example();
    report_init(&r, 0);
    /* Not known: none, the rest as before. */
    struct report_fw unknown = f;
    unknown.known            = false;
    report_fw(&r, &unknown);
    report_session(&r, true, now);
    run(&r, &now, now + 5000u, &t);
    CHECK_EQ(t.fw, 0);
    CHECK_EQ(t.sen, 1);
    /* Known in the same session: sent then, with 0x014c. */
    report_fw(&r, &f);
    run(&r, &now, now + 5000u, &t);
    CHECK_EQ(t.fw, 1);
    CHECK(fw_first_of(&t.last_fw));
    /* Acknowledged (2.04 from run()): a reconnect sends none. */
    report_session(&r, false, now);
    report_session(&r, true, now);
    run(&r, &now, now + 5000u, &t);
    CHECK_EQ(t.fw, 1);
    /* A field changes: one more, without 0x014c; the same again: none. */
    f.cand_ver = 0x4007;
    f.cand_st  = 10;
    report_fw(&r, &f);
    run(&r, &now, now + 5000u, &t);
    CHECK_EQ(t.fw, 2);
    CHECK(!fw_first_of(&t.last_fw));
    CHECK_EQ(t.last_fw.payload[16], 0x40); /* 0x0035 */
    CHECK_EQ(t.last_fw.payload[17], 0x07);
    report_fw(&r, &f);
    run(&r, &now, now + 5000u, &t);
    CHECK_EQ(t.fw, 2);

    /* A new boot, the login burst in stock's order. */
    report_init(&r, 0);
    memset(&t, 0, sizeof t);
    now = 1000;
    report_fw(&r, &f);
    report_session(&r, true, now);
    run(&r, &now, now + 1000u, &t);
    CHECK_EQ(t.n, 4);
    CHECK_EQ(strcmp(t.order[0], "neighbors"), 0);
    CHECK_EQ(strcmp(t.order[1], "state"), 0);
    CHECK_EQ(strcmp(t.order[2], "sen"), 0);
    CHECK_EQ(strcmp(t.order[3], "err"), 0);
    CHECK(fw_first_of(&t.last_fw));

    /* Refused (4.04): not acknowledged, so the next session start sends it
     * again, still with 0x014c; a field change before that sends it too. */
    report_init(&r, 0);
    struct report_out o;
    report_fw(&r, &f);
    report_session(&r, true, 0);
    CHECK_EQ(report_poll(&r, &ctx, 0, &o), REPORT_SEND); /* neighbors */
    CHECK(answer(&r, COAP_CHANGED, 0, &o));
    CHECK_EQ(report_poll(&r, &ctx, 0, &o), REPORT_SEND);
    CHECK_EQ(o.kind, REPORT_FW);
    CHECK(answer(&r, COAP_NOT_FOUND, 0, &o));
    CHECK(o.done && o.fw_first);
    CHECK_EQ(report_poll(&r, &ctx, 0, &o), REPORT_SEND);
    CHECK_EQ(o.kind, REPORT_SEN);
    CHECK(answer(&r, COAP_CHANGED, 0, &o));
    CHECK_EQ(report_poll(&r, &ctx, 0, &o), REPORT_SEND);
    CHECK_EQ(o.kind, REPORT_ERR);
    CHECK(answer(&r, COAP_CHANGED, 0, &o));
    CHECK_EQ(report_poll(&r, &ctx, 10, &o), REPORT_IDLE);
    f.reset = 0;
    report_fw(&r, &f);
    CHECK_EQ(report_poll(&r, &ctx, 20, &o), REPORT_SEND);
    CHECK_EQ(o.kind, REPORT_FW);
    CHECK(o.fw_first && o.fw.reset == 0);
    /* The session ends with it in flight: the next session sends it. */
    report_session(&r, false, 30);
    report_session(&r, true, 40);
    CHECK_EQ(report_poll(&r, &ctx, 40, &o), REPORT_SEND);
    CHECK_EQ(o.kind, REPORT_NEIGHBORS);
    CHECK(answer(&r, COAP_CHANGED, 40, &o));
    CHECK_EQ(report_poll(&r, &ctx, 40, &o), REPORT_SEND);
    CHECK_EQ(o.kind, REPORT_FW);
    CHECK(o.fw_first);
    /* Unanswered 5 times: given up, sent again at the next session start. */
    uint32_t       tt = 40;
    enum report_do d;
    while ((d = report_poll(&r, &ctx, tt, &o)) != REPORT_GIVE_UP) {
        tt += 100u;
    }
    CHECK_EQ(o.kind, REPORT_FW);
    report_session(&r, false, tt);
    report_session(&r, true, tt);
    memset(&t, 0, sizeof t);
    run(&r, &tt, tt + 1000u, &t);
    CHECK_EQ(t.fw, 1);
    CHECK(fw_first_of(&t.last_fw));
    /* Now acknowledged: the next session sends none. */
    report_session(&r, false, tt);
    report_session(&r, true, tt);
    run(&r, &tt, tt + 1000u, &t);
    CHECK_EQ(t.fw, 1);
}

static void test_sen(void) {
    struct report r;
    struct tally  t = {0};
    report_init(&r, 0);
    /* No session for 47 s: sen at the login, then (900 + 47 mod 300) s
     * later, then (900 + 994 mod 300) s = 994 + 994 s later. */
    uint32_t now = 47000;
    report_session(&r, true, now);
    run(&r, &now, 47000u + 3000000u, &t);
    CHECK(t.sen >= 3u);
    CHECK_EQ(t.sen_at[0], 47000u + 10u); /* after the first neighbors */
    uint32_t up1 = t.sen_at[0] / 1000u;
    CHECK_EQ(t.sen_at[1] - t.sen_at[0], (REPORT_SEN_BASE_S + up1 % 300u) * 1000u);
    uint32_t up2 = t.sen_at[1] / 1000u;
    CHECK_EQ(t.sen_at[2] - t.sen_at[1], (REPORT_SEN_BASE_S + up2 % 300u) * 1000u);
    for (unsigned i = 1; i < t.sen && i < 32u; i++) {
        uint32_t gap = t.sen_at[i] - t.sen_at[i - 1u];
        CHECK(gap >= 900000u && gap < 1200000u); /* 15 to 20 min */
    }
    /* Due while no session is up: sent at the next one, right after its
     * neighbors; a reconnect alone sends none. */
    uint32_t due =
        t.sen_at[t.sen - 1u] + (REPORT_SEN_BASE_S + (t.sen_at[t.sen - 1u] / 1000u) % 300u) * 1000u;
    report_session(&r, false, now);
    unsigned before = t.sen;
    run(&r, &now, due + 60000u, &t);
    CHECK_EQ(t.sen, before);
    report_session(&r, true, now);
    uint32_t back = now;
    run(&r, &now, now + 1000u, &t);
    CHECK_EQ(t.sen, before + 1u);
    CHECK_EQ(t.sen_at[before < 32u ? before : 31u] - back, 10u);
    report_session(&r, false, now);
    report_session(&r, true, now);
    run(&r, &now, now + 1000u, &t);
    CHECK_EQ(t.sen, before + 1u);
    /* Cut off by the session's end: sent in the next one. */
    report_init(&r, 0);
    struct report_out o;
    report_session(&r, true, 0);
    CHECK_EQ(report_poll(&r, &ctx, 0, &o), REPORT_SEND);
    CHECK(answer(&r, COAP_CHANGED, 0, &o));
    CHECK_EQ(report_poll(&r, &ctx, 0, &o), REPORT_SEND);
    CHECK_EQ(o.kind, REPORT_SEN);
    report_session(&r, false, 10);
    report_session(&r, true, 20);
    CHECK_EQ(report_poll(&r, &ctx, 20, &o), REPORT_SEND);
    CHECK(answer(&r, COAP_CHANGED, 20, &o));
    CHECK_EQ(report_poll(&r, &ctx, 20, &o), REPORT_SEND);
    CHECK_EQ(o.kind, REPORT_SEN);
    CHECK_EQ(o.value, 2);
}

int main(void) {
    test_bytes();
    test_login_run();
    test_act_and_reconnect();
    test_blocks();
    test_blocks_64();
    test_retransmit();
    test_full();
    test_fw_bytes();
    test_fw_from();
    test_fw_timing();
    test_sen();
    return TEST_REPORT("test_report");
}
