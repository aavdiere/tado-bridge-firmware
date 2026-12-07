/* Host tests for src/coap.c: the bridge's answer to tanoclo's PUT d/config
 * (refs #19), with option 12 = 42 as stock answers (#59). The request and
 * answer bytes come from tanoclo's own codec
 * (ws-server/lib/coap.js buildRequest and buildAck, with the options and TLV
 * entries of lib/commands/device.js:801-822 and a VA serial). */
#include "coap.h"

#include "test.h"

/* coap.buildRequest({code: PUT, path: 'd/config', token: a1b2, mid: 0x7123,
 * type: CON, payload: tlv.encode(...), extraOptions: [{7, ffff}, {12, 2a}]}) */
static const uint8_t push[] = {0x42, 0x03, 0x71, 0x23, 0xA1, 0xB2, 0x72, 0xFF, 0xFF, 0x41, 0x64,
                               0x06, 0x63, 0x6F, 0x6E, 0x66, 0x69, 0x67, 0x11, 0x2A, 0xFF, 0x00,
                               0x01, 0x0C, 0x56, 0x41, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
                               0x38, 0x39, 0x30, 0x00, 0x36, 0x01, 0x03, 0x00, 0x3A, 0x02, 0xD7,
                               0x02, 0x40, 0x00, 0x02, 0x00, 0x01, 0x40, 0x20, 0x01, 0x05};
/* coap.buildAckWithOptions(coap.parse(push), CODE_CHANGED, [{12, 2a}]):
 * what tanoclo answers a PUT (buildAck(), without options), with option
 * 12 = 42 as the stock bridge puts on every answer (P8.2 capture A, #54
 * section 7). */
static const uint8_t push_ack[] = {0x62, 0x44, 0x71, 0x23, 0xA1, 0xB2, 0xC1, 0x2A};

static void test_push(void) {
    struct coap_msg m;
    CHECK(coap_parse(push, sizeof push, &m));
    CHECK_EQ(m.type, COAP_CON);
    CHECK_EQ(m.code, COAP_PUT);
    CHECK_EQ(m.mid, 0x7123);
    CHECK(coap_path_is(&m, "d/config"));
    CHECK(!coap_path_is(&m, "d"));
    CHECK(!coap_path_is(&m, "d/config/x"));
    CHECK(!coap_path_is(&m, "d/confi"));
    CHECK(!coap_path_is(&m, "config"));
    CHECK(!coap_path_is(&m, ""));

    const uint8_t *v;
    size_t         vl;
    CHECK(tlv_find(m.payload, m.payload_len, 0x0001u, &v, &vl));
    CHECK_EQ(vl, 12);
    CHECK_MEM(v, "VA1234567890", 12);

    uint8_t out[16];
    size_t  n = coap_reply(&m, COAP_CHANGED, out, sizeof out);
    CHECK_EQ(n, sizeof push_ack);
    CHECK_MEM(out, push_ack, sizeof push_ack);
    /* Exactly fits, one byte short. */
    CHECK_EQ(coap_reply(&m, COAP_CHANGED, out, sizeof push_ack), sizeof push_ack);
    CHECK_EQ(coap_reply(&m, COAP_CHANGED, out, sizeof push_ack - 1u), 0);

    /* The answer parses back as an empty-bodied ACK that matches the push. */
    struct coap_msg a;
    CHECK(coap_parse(out, n, &a));
    CHECK_EQ(a.type, COAP_ACK);
    CHECK_EQ(a.code, COAP_CHANGED);
    CHECK_EQ(a.mid, m.mid);
    CHECK_EQ(a.tkl, m.tkl);
    CHECK_MEM(a.token, m.token, m.tkl);
    size_t         pos = 0, ol;
    unsigned       num = 0;
    const uint8_t *ov;
    CHECK(coap_next_option(&a, &pos, &num, &ov, &ol));
    CHECK_EQ(num, COAP_OPT_CONTENT_FORMAT);
    CHECK_EQ(ol, 1);
    CHECK_EQ(ov[0], COAP_CF_OCTET_STREAM);
    CHECK(!coap_next_option(&a, &pos, &num, &ov, &ol));
    CHECK_EQ(a.payload_len, 0);
}

/* The stock bridge's own answer, byte for byte (P8.2 capture A, #54
 * section 7, step (a); CoAP only, the frame header left out): tanoclo's
 * PUT d/identify with options 7 = ffff, Uri-Path d / identify, 12 = 2a,
 * and the stock ACK 2.04 echoing the token, with 12 = 2a. tanoclo's
 * coap.buildAckWithOptions(req, CODE_CHANGED, [{12, 2a}]) gives the same
 * bytes. */
static const uint8_t stock_identify[] = {0x43, 0x03, 0x7b, 0xe9, 0x42, 0xa9, 0xbb, 0x72,
                                         0xff, 0xff, 0x41, 0x64, 0x08, 0x69, 0x64, 0x65,
                                         0x6e, 0x74, 0x69, 0x66, 0x79, 0x11, 0x2a};
static const uint8_t stock_identify_ack[] = {0x63, 0x44, 0x7b, 0xe9, 0x42, 0xa9, 0xbb, 0xc1, 0x2a};

static void test_stock_answer(void) {
    struct coap_msg m;
    CHECK(coap_parse(stock_identify, sizeof stock_identify, &m));
    CHECK(coap_path_is(&m, "d/identify"));
    uint8_t out[COAP_REPLY_MAX];
    size_t  n = coap_reply(&m, COAP_CHANGED, out, sizeof out);
    CHECK_EQ(n, sizeof stock_identify_ack);
    CHECK_MEM(out, stock_identify_ack, sizeof stock_identify_ack);
}

/* Paths the bridge must not take for d/config. */
static void test_paths(void) {
    uint8_t              b[64];
    struct coap_writer   w;
    struct coap_msg      m;
    static const uint8_t tok[8] = {1, 2, 3, 4, 5, 6, 7, 8};

    /* One segment "d/config" (a '/' inside the option) is not the path d/config. */
    coap_begin(&w, b, sizeof b, COAP_CON, COAP_PUT, 1, tok, 8);
    coap_option(&w, COAP_OPT_URI_PATH, "d/config", 8);
    CHECK(!w.overflow && coap_parse(b, w.len, &m));
    CHECK(!coap_path_is(&m, "d/config"));

    /* A device's config (d/<serial>/config) is not the bridge's. */
    coap_begin(&w, b, sizeof b, COAP_CON, COAP_PUT, 2, tok, 8);
    coap_option(&w, COAP_OPT_URI_PATH, "d", 1);
    coap_option(&w, COAP_OPT_URI_PATH, "VA1234567890", 12);
    coap_option(&w, COAP_OPT_URI_PATH, "config", 6);
    CHECK(!w.overflow && coap_parse(b, w.len, &m));
    CHECK(!coap_path_is(&m, "d/config"));

    /* d/rfkey, d/pair: not d/config. */
    coap_begin(&w, b, sizeof b, COAP_CON, COAP_GET, 3, tok, 8);
    coap_option(&w, COAP_OPT_URI_PATH, "d", 1);
    coap_option(&w, COAP_OPT_URI_PATH, "rfkey", 5);
    CHECK(!w.overflow && coap_parse(b, w.len, &m));
    CHECK(!coap_path_is(&m, "d/config"));
    CHECK(coap_path_is(&m, "d/rfkey"));

    /* No Uri-Path at all (the time broadcast). */
    coap_begin(&w, b, sizeof b, COAP_NON, COAP_CONTENT, 4, tok, 0);
    coap_payload(&w, "\x0d\x01\x02\x03\x04", 5);
    CHECK(!w.overflow && coap_parse(b, w.len, &m));
    CHECK(!coap_path_is(&m, "d/config"));
    CHECK(coap_path_is(&m, ""));

    /* 8-byte token echoed in full; no token gives a 4-byte answer. */
    coap_begin(&w, b, sizeof b, COAP_CON, COAP_PUT, 0xBEEF, tok, 8);
    coap_option(&w, COAP_OPT_URI_PATH, "d", 1);
    coap_option(&w, COAP_OPT_URI_PATH, "config", 6);
    coap_option(&w, COAP_OPT_SESSION, tok, 8);
    CHECK(!w.overflow && coap_parse(b, w.len, &m));
    CHECK(coap_path_is(&m, "d/config"));
    uint8_t out[COAP_REPLY_MAX];
    CHECK_EQ(coap_reply(&m, COAP_CHANGED, out, sizeof out), COAP_REPLY_MAX);
    static const uint8_t want8[] = {0x68, 0x44, 0xBE, 0xEF, 1, 2, 3, 4, 5, 6, 7, 8, 0xC1, 0x2A};
    CHECK_MEM(out, want8, sizeof want8);

    coap_begin(&w, b, sizeof b, COAP_CON, COAP_PUT, 0x0102, tok, 0);
    CHECK(!w.overflow && coap_parse(b, w.len, &m));
    CHECK_EQ(coap_reply(&m, COAP_CHANGED, out, sizeof out), 6);
    static const uint8_t want0[] = {0x60, 0x44, 0x01, 0x02, 0xC1, 0x2A};
    CHECK_MEM(out, want0, sizeof want0);
}

/* Block1 (#24, b/fw): values from tanoclo's codec, encodeBlock2() in
 * ws-server/lib/coap.js:448-451 (the same uint layout as Block1), and a
 * POST b/fw from its buildRequest() with that option. */
static void test_block1(void) {
    static const struct {
        uint32_t num;
        bool     more;
        unsigned szx;
        uint8_t  len, v[3];
    } vec[] = {
        {0, true, 6, 1, {0x0E}},
        {5, true, 6, 1, {0x5E}},
        {448, false, 6, 2, {0x1C, 0x06}},
        {0, false, 0, 0, {0}},
        {15, true, 2, 1, {0xFA}},
        {4095, false, 6, 2, {0xFF, 0xF6}},
        {4096, true, 6, 3, {0x01, 0x00, 0x0E}},
    };
    for (unsigned i = 0; i < sizeof vec / sizeof vec[0]; i++) {
        uint8_t out[3] = {0};
        CHECK_EQ(coap_block1_put(vec[i].num, vec[i].more, vec[i].szx, out), vec[i].len);
        CHECK_MEM(out, vec[i].v, vec[i].len);
        /* Round trip through a message. */
        uint8_t            b[32];
        struct coap_writer w;
        struct coap_msg    m;
        coap_begin(&w, b, sizeof b, COAP_CON, COAP_POST, 1, (const uint8_t *)"", 0);
        coap_option(&w, COAP_OPT_URI_PATH, "b", 1);
        coap_option(&w, COAP_OPT_BLOCK1, out, vec[i].len);
        CHECK(!w.overflow && coap_parse(b, w.len, &m));
        uint32_t num  = 99;
        bool     more = !vec[i].more;
        unsigned szx  = 9;
        CHECK(coap_block1(&m, &num, &more, &szx));
        CHECK_EQ(num, vec[i].num);
        CHECK_EQ(more, vec[i].more);
        CHECK_EQ(szx, vec[i].szx);
    }

    /* coap.buildRequest({code: POST, path: 'b/fw', token: a1b2c3d4, mid:
     * 0x1234, type: CON, payload: 010203, extraOptions: [{27,
     * encodeBlock2(5, 1, 6)}]}) */
    static const uint8_t post[] = {0x44, 0x02, 0x12, 0x34, 0xA1, 0xB2, 0xC3, 0xD4, 0xB1, 0x62,
                                   0x02, 0x66, 0x77, 0xD1, 0x03, 0x5E, 0xFF, 0x01, 0x02, 0x03};
    struct coap_msg      m;
    uint32_t             num  = 0;
    bool                 more = false;
    unsigned             szx  = 0;
    CHECK(coap_parse(post, sizeof post, &m));
    CHECK(coap_path_is(&m, "b/fw"));
    CHECK(coap_block1(&m, &num, &more, &szx));
    CHECK_EQ(num, 5);
    CHECK(more);
    CHECK_EQ(szx, 6);
    CHECK_EQ(m.payload_len, 3);

    /* No Block1, a 4-byte one, SZX 7: refused. */
    CHECK(coap_parse(push, sizeof push, &m));
    CHECK(!coap_block1(&m, &num, &more, &szx));
    uint8_t            b[32];
    struct coap_writer w;
    coap_begin(&w, b, sizeof b, COAP_CON, COAP_POST, 1, (const uint8_t *)"", 0);
    coap_option(&w, COAP_OPT_BLOCK1, "\x01\x02\x03\x0E", 4);
    CHECK(coap_parse(b, w.len, &m));
    CHECK(!coap_block1(&m, &num, &more, &szx));
    coap_begin(&w, b, sizeof b, COAP_CON, COAP_POST, 1, (const uint8_t *)"", 0);
    coap_option(&w, COAP_OPT_BLOCK1, "\x5F", 1);
    CHECK(coap_parse(b, w.len, &m));
    CHECK(!coap_block1(&m, &num, &more, &szx));
}

int main(void) {
    test_push();
    test_stock_answer();
    test_paths();
    test_block1();
    return TEST_REPORT("test_coap");
}
