/* Host tests for src/coap.c: the bridge's answer to tanoclo's PUT d/config
 * (refs #19), with option 12 = 42 as stock answers (#59). The request and
 * answer bytes come from tanoclo's own codec
 * (ws-server/lib/coap.js buildRequest and buildAck, with the options and TLV
 * entries of lib/commands/device.js:801-822 and a VA serial). */
#include "coap.h"

#include "bridge_cmd.h"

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

/* The control requests (#59, src/bridge_cmd.h), as tanoclo sent them to
 * the stock bridge in P8.2 capture A (#54 section 7, steps (b2), (b3), (c),
 * (d); CoAP only, the frame header left out), and the stock bridge's
 * answers byte for byte. (a), d/identify, is test_stock_answer() above. */
static const uint8_t stock_info[] = {0x44, 0x01, 0x5d, 0xae, 0xa9, 0x3a, 0x31, 0x4f, 0xb1,
                                     0x64, 0x04, 0x69, 0x6e, 0x66, 0x6f, 0x61, 0x2a};
static const uint8_t stock_info_ack[] = {
    0x64, 0x84, 0x5d, 0xae, 0xa9, 0x3a, 0x31, 0x4f, 0xc1, 0x2a};
static const uint8_t stock_info7[] = {0x44, 0x01, 0x45, 0x7e, 0xac, 0x65, 0xa3, 0x38, 0x72, 0xff,
                                      0xff, 0x41, 0x64, 0x04, 0x69, 0x6e, 0x66, 0x6f, 0x11, 0x2a};
static const uint8_t stock_info7_ack[] = {
    0x64, 0x84, 0x45, 0x7e, 0xac, 0x65, 0xa3, 0x38, 0xc1, 0x2a};
static const uint8_t stock_reboot[] = {0x44, 0x02, 0x7b, 0xeb, 0xca, 0x98, 0x30, 0xa9,
                                       0x72, 0xff, 0xff, 0x41, 0x64, 0x06, 0x72, 0x65,
                                       0x62, 0x6f, 0x6f, 0x74, 0x11, 0x2a};
static const uint8_t stock_reboot_ack[] = {
    0x64, 0x44, 0x7b, 0xeb, 0xca, 0x98, 0x30, 0xa9, 0xc1, 0x2a};
static const uint8_t stock_rfkey[] = {0x48, 0x01, 0x7b, 0xea, 0x0e, 0xb4, 0xf1, 0x4e, 0x48,
                                      0x58, 0x4a, 0x2f, 0x72, 0xff, 0xff, 0x41, 0x64, 0x05,
                                      0x72, 0x66, 0x6b, 0x65, 0x79, 0x11, 0x2a};

static void check_cmd(const uint8_t *req, size_t n, enum bridge_cmd want, const uint8_t *ack,
                      size_t ack_len) {
    struct coap_msg m;
    CHECK(coap_parse(req, n, &m));
    CHECK_EQ(m.type, COAP_CON);
    enum bridge_cmd c = bridge_cmd_of(&m);
    CHECK_EQ(c, want);
    if (ack == NULL) {
        CHECK_EQ(bridge_cmd_code(c), 0); /* no answer */
        return;
    }
    uint8_t out[COAP_REPLY_MAX];
    size_t  l = coap_reply(&m, bridge_cmd_code(c), out, sizeof out);
    CHECK_EQ(l, ack_len);
    CHECK_MEM(out, ack, ack_len);
}

static void test_cmds(void) {
    check_cmd(stock_identify,
              sizeof stock_identify,
              BRIDGE_CMD_IDENTIFY,
              stock_identify_ack,
              sizeof stock_identify_ack);
    check_cmd(stock_info, sizeof stock_info, BRIDGE_CMD_INFO, stock_info_ack, sizeof stock_info_ack);
    check_cmd(
        stock_info7, sizeof stock_info7, BRIDGE_CMD_INFO, stock_info7_ack, sizeof stock_info7_ack);
    check_cmd(stock_reboot,
              sizeof stock_reboot,
              BRIDGE_CMD_REBOOT,
              stock_reboot_ack,
              sizeof stock_reboot_ack);
    /* d/rfkey (owner decision 2, 2026-12-08): answered as stock, test_rfkey(). */

    /* Other methods, other paths. */
    static const struct {
        uint8_t         code;
        const char     *path;
        enum bridge_cmd want;
    } v[] = {
        {COAP_GET, "d/identify", BRIDGE_CMD_METHOD},
        {COAP_POST, "d/identify", BRIDGE_CMD_METHOD},
        {COAP_GET, "d/reboot", BRIDGE_CMD_METHOD},
        {COAP_PUT, "d/reboot", BRIDGE_CMD_METHOD},
        {COAP_POST, "d/info", BRIDGE_CMD_INFO},
        {COAP_PUT, "d/rfkey", BRIDGE_CMD_METHOD},
        {COAP_POST, "d/rfkey", BRIDGE_CMD_METHOD},
        {COAP_GET, "d/rfkey", BRIDGE_CMD_RFKEY},
        {COAP_GET, "d/rfkey/x", BRIDGE_CMD_NONE},
        {COAP_PUT, "d/config", BRIDGE_CMD_NONE},
        {COAP_PUT, "identify", BRIDGE_CMD_NONE},
        {COAP_PUT, "d/identify/x", BRIDGE_CMD_NONE},
        {COAP_POST, "d/VA1234567890/reboot", BRIDGE_CMD_NONE},
        {COAP_POST, "d/I/IB0000FT01001234567890/pair", BRIDGE_CMD_NONE},
        {COAP_GET, "", BRIDGE_CMD_NONE},
    };
    static const uint8_t tok[2] = {0x12, 0x34};
    for (unsigned i = 0; i < sizeof v / sizeof v[0]; i++) {
        uint8_t            b[64];
        struct coap_writer w;
        struct coap_msg    m;
        coap_begin(&w, b, sizeof b, COAP_CON, v[i].code, (uint16_t)i, tok, sizeof tok);
        for (const char *s = v[i].path; *s;) {
            const char *e = strchr(s, '/');
            size_t      n = e ? (size_t)(e - s) : strlen(s);
            coap_option(&w, COAP_OPT_URI_PATH, s, n);
            s += n + (e ? 1u : 0u);
        }
        CHECK(!w.overflow && coap_parse(b, w.len, &m));
        CHECK_EQ(bridge_cmd_of(&m), v[i].want);
    }
    CHECK_EQ(bridge_cmd_code(BRIDGE_CMD_METHOD), COAP_CODE(4, 5));
    CHECK_EQ(bridge_cmd_code(BRIDGE_CMD_INFO), COAP_NOT_FOUND);
    CHECK_EQ(bridge_cmd_code(BRIDGE_CMD_NONE), 0);
}

/* GET d/rfkey as the stock bridge answers it, step (c): 68 45 <MID>
 * <token> c1 2a ff 00 03 10 <16-byte key>, 34 bytes (the stock key's bytes
 * are not recorded; a made-up key here). */
static void test_rfkey(void) {
    static const uint8_t key[16] = {0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87,
                                    0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f};
    static const uint8_t want[]  = {0x68, 0x45, 0x7b, 0xea, 0x0e, 0xb4, 0xf1, 0x4e, 0x48,
                                    0x58, 0x4a, 0x2f, 0xc1, 0x2a, 0xff, 0x00, 0x03, 0x10,
                                    0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87, 0x98,
                                    0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f};
    /* No network: 4.04, option 12, no payload. */
    static const uint8_t want_404[] = {
        0x68, 0x84, 0x7b, 0xea, 0x0e, 0xb4, 0xf1, 0x4e, 0x48, 0x58, 0x4a, 0x2f, 0xc1, 0x2a};
    struct coap_msg m;
    CHECK(coap_parse(stock_rfkey, sizeof stock_rfkey, &m));
    CHECK_EQ(bridge_cmd_of(&m), BRIDGE_CMD_RFKEY);
    CHECK_EQ(bridge_cmd_code(BRIDGE_CMD_RFKEY), COAP_CONTENT);
    uint8_t out[BRIDGE_CMD_RFKEY_REPLY_MAX];
    CHECK_EQ(sizeof want, 34);
    CHECK_EQ(sizeof want, BRIDGE_CMD_RFKEY_REPLY_MAX); /* an 8-byte token: the largest */
    size_t n = bridge_cmd_rfkey_reply(&m, key, out, sizeof out);
    CHECK_EQ(n, sizeof want);
    CHECK_MEM(out, want, sizeof want);
    /* Read back as tanoclo would: 2.05, one TLV 0x0003 of 16 bytes. */
    struct coap_msg a;
    const uint8_t  *v;
    size_t          vl;
    CHECK(coap_parse(out, n, &a));
    CHECK_EQ(a.type, COAP_ACK);
    CHECK_EQ(a.code, COAP_CONTENT);
    CHECK_EQ(a.mid, m.mid);
    CHECK(tlv_find(a.payload, a.payload_len, BRIDGE_CMD_FID_RFKEY, &v, &vl));
    CHECK_EQ(vl, 16);
    CHECK_MEM(v, key, 16);
    /* Too small a buffer: nothing, and the buffer holds no key bytes. */
    memset(out, 0xee, sizeof out);
    CHECK_EQ(bridge_cmd_rfkey_reply(&m, key, out, sizeof out - 1u), 0);
    for (size_t i = 0; i < sizeof out - 1u; i++) {
        CHECK_EQ(out[i], 0);
    }
    /* No active network. */
    n = bridge_cmd_rfkey_reply(&m, NULL, out, sizeof out);
    CHECK_EQ(n, sizeof want_404);
    CHECK_MEM(out, want_404, sizeof want_404);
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
    CHECK_EQ(coap_block(&m, COAP_OPT_BLOCK1, &num, &more, &szx), COAP_BLOCK_BAD);
    CHECK_EQ(coap_block(&m, COAP_OPT_BLOCK2, &num, &more, &szx), COAP_BLOCK_NONE);

    /* Block2 (#59, GET config): the same reader, option 23. tanoclo's 2.05
     * with ETag and Block2 encodeBlock2(1, 1, 3) after it. */
    coap_begin(&w, b, sizeof b, COAP_ACK, COAP_CONTENT, 1, (const uint8_t *)"", 0);
    coap_option(&w, COAP_OPT_ETAG, "\xaa", 1);
    coap_option(&w, COAP_OPT_BLOCK2, "\x1b", 1);
    CHECK(coap_parse(b, w.len, &m));
    CHECK_EQ(coap_block(&m, COAP_OPT_BLOCK2, &num, &more, &szx), COAP_BLOCK_OK);
    CHECK_EQ(num, 1);
    CHECK(more);
    CHECK_EQ(szx, 3);
    CHECK_EQ(coap_block(&m, COAP_OPT_BLOCK1, &num, &more, &szx), COAP_BLOCK_NONE);
    CHECK(!coap_block1(&m, &num, &more, &szx));
    /* An empty Block2 is NUM 0, M 0, SZX 0; 4 bytes or SZX 7 malformed. */
    coap_begin(&w, b, sizeof b, COAP_ACK, COAP_CONTENT, 1, (const uint8_t *)"", 0);
    coap_option(&w, COAP_OPT_BLOCK2, "", 0);
    CHECK(coap_parse(b, w.len, &m));
    CHECK_EQ(coap_block(&m, COAP_OPT_BLOCK2, &num, &more, &szx), COAP_BLOCK_OK);
    CHECK(num == 0u && !more && szx == 0u);
    coap_begin(&w, b, sizeof b, COAP_ACK, COAP_CONTENT, 1, (const uint8_t *)"", 0);
    coap_option(&w, COAP_OPT_BLOCK2, "\x01\x02\x03\x0E", 4);
    CHECK(coap_parse(b, w.len, &m));
    CHECK_EQ(coap_block(&m, COAP_OPT_BLOCK2, &num, &more, &szx), COAP_BLOCK_BAD);
    coap_begin(&w, b, sizeof b, COAP_ACK, COAP_CONTENT, 1, (const uint8_t *)"", 0);
    coap_option(&w, COAP_OPT_BLOCK2, "\x0F", 1);
    CHECK(coap_parse(b, w.len, &m));
    CHECK_EQ(coap_block(&m, COAP_OPT_BLOCK2, &num, &more, &szx), COAP_BLOCK_BAD);
}

int main(void) {
    test_push();
    test_stock_answer();
    test_cmds();
    test_rfkey();
    test_paths();
    test_block1();
    return TEST_REPORT("test_coap");
}
