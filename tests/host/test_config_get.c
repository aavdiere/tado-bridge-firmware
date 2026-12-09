/* Host tests for GET d/<IB>/config (#59, owner decision 2026-12-09):
 * src/config_get.c (request bytes, Block2 transfer, TLV text) and its
 * scheduling among the own uplinks in src/report.c (order in the burst,
 * ETag per answer code, the 3600 s timer, retries, cut-offs).
 *
 * The bytes come from tanoclo's own code (ws-server/lib/coap.js serialize()
 * and encodeBlock2() for the requests; lib/handlers/coap-helpers.js
 * sendCoAPWithBlock2() and sendCoAPAck() for the answers, fed with those
 * requests; lib/tlv.js encodeFromFields() for the config, with the fields
 * lib/db-utils.js buildDeviceConfigTLV() gives a bridge plus 0x016a = 26)
 * for a made-up bridge serial IB1234567890, MID 0x1234, token a1 b2 c3 d4,
 * session token 01..08, a stored ETag 11 22 .. 88 and tanoclo's ETag
 * aa bb cc dd ee ff 00 11. tanoclo reads the request's ETag, Block2 (0, 0,
 * 3) and path d/IB1234567890/config back.
 *
 * LOG ONLY: test_config_isolation.sh checks that this module and
 * src/report.c call nothing but the CoAP codec and the C library; here,
 * that a config with 0x016a = 26 only yields text. */
#include "config_get.h"
#include "report.h"
#include "test.h"

#include <stdint.h>

#define SERIAL "IB1234567890"
static const uint8_t tok[4]     = {0xa1, 0xb2, 0xc3, 0xd4};
static const uint8_t session[8] = {1, 2, 3, 4, 5, 6, 7, 8};
static const uint8_t stored[8]  = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
static const uint8_t theirs[8]  = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00, 0x11};
static const uint8_t own[16]    = {
    0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x02, 0x1b, 0xc5, 0xff, 0xfe, 0x00, 0x00, 0x01};

/* Requests: block 0 with the stored ETag, block 0 without, block 1. */
static const char req0_etag_hex[] =
    "44011234a1b2c3d448112233445566778871640c49423132333435363738393006636f6e666967112ab103e806dc"
    "0102030405060708";
static const char req0_hex[] =
    "44011234a1b2c3d4b1640c49423132333435363738393006636f6e666967112ab103e806dc0102030405060708";
static const char req1_hex[] =
    "44011235a1b2c3d4b1640c49423132333435363738393006636f6e666967112ab113e806dc0102030405060708";
/* Answers: 2.03 to the stored ETag; 2.05 with the 55-byte config; the
 * 215-byte config in two blocks; 4.04, 5.04 and 2.03 as sendCoAPAck(). */
static const char valid_hex[] = "64431234a1b2c3d4481122334455667788d10603";
static const char small_hex[] =
    "64451234a1b2c3d448aabbccddeeff0011d10603ff01400100019e0170019d018001490a484f52495a4f4e5441"
    "4c02b2013c016a011a015802020001430100015c021092015d014702b30100";
static const char small_payload_hex[] =
    "01400100019e0170019d018001490a484f52495a4f4e54414c02b2013c016a011a0158020200014301000"
    "15c021092015d014702b30100";
static const char big0_hex[] =
    "64451234a1b2c3d448aabbccddeeff0011d1060bff01400100019e0170019d018001490a484f52495a4f4e5441"
    "4c02b2013c016a011a015802020001430100015c021092015d014702b30100015e0101015e0102015e0103015e"
    "0104015e0105015e0106015e0107015e0108015e0109015e010a015e010b015e010c015e010d015e010e015e01"
    "0f015e0110015e0111015e011201";
static const char big1_hex[] =
    "64451235a1b2c3d448aabbccddeeff0011d10613ff5e0113015e0114015e0115015e0116015e0117015e0118015e"
    "0119015e011a015e011b015e011c015e011d015e011e015e011f015e0120015e0121015e0122015e0123015e0124"
    "015e0125015e0126015e0127015e0128";
static const char nf_hex[]          = "64841234a1b2c3d4d10a03";
static const char gw_hex[]          = "64a41234a1b2c3d4d10a03";
static const char valid_noopt_hex[] = "64431234a1b2c3d4d10a03";

static size_t unhex(const char *h, uint8_t *out) {
    size_t n = 0;
    for (; h[0] && h[1]; h += 2) {
        unsigned v;
        CHECK_EQ(sscanf(h, "%2x", &v), 1);
        out[n++] = (uint8_t)v;
    }
    return n;
}

/* An answer from hex, kept in buf. */
static struct coap_msg msg_hex(const char *h, uint8_t *buf) {
    struct coap_msg m;
    size_t          n = unhex(h, buf);
    CHECK(coap_parse(buf, n, &m));
    return m;
}

/* --- Request bytes ------------------------------------------------------------- */
static void test_request(void) {
    uint8_t want[96], b[CONFIG_GET_COAP_MAX + 8];
    size_t  wn = unhex(req0_etag_hex, want);
    size_t  n  = config_get_build(b, sizeof b, 0x1234, tok, SERIAL, stored, 8, 0, 3, session);
    CHECK_EQ(n, wn);
    CHECK_EQ(n, 54);
    CHECK_MEM(b, want, wn);
    wn = unhex(req0_hex, want);
    n  = config_get_build(b, sizeof b, 0x1234, tok, SERIAL, NULL, 0, 0, 3, session);
    CHECK_EQ(n, wn);
    CHECK_MEM(b, want, wn);
    wn = unhex(req1_hex, want);
    n  = config_get_build(b, sizeof b, 0x1235, tok, SERIAL, NULL, 0, 1, 3, session);
    CHECK_EQ(n, wn);
    CHECK_MEM(b, want, wn);
    /* The largest: a 16-character serial, an 8-byte ETag, the last block of
     * the buffer at 16 bytes. */
    n = config_get_build(b,
                         sizeof b,
                         0xffff,
                         tok,
                         "XX12345678901234",
                         stored,
                         8,
                         CONFIG_GET_BODY_MAX / 16u - 1u,
                         0,
                         session);
    CHECK(n > 0u && n <= CONFIG_GET_COAP_MAX);
    CHECK_EQ(config_get_build(b,
                              n - 1u,
                              0xffff,
                              tok,
                              "XX12345678901234",
                              stored,
                              8,
                              CONFIG_GET_BODY_MAX / 16u - 1u,
                              0,
                              session),
             0);
    /* No ETag longer than 8 bytes. */
    uint8_t nine[9] = {0};
    CHECK_EQ(config_get_build(b, sizeof b, 1, tok, SERIAL, nine, 9, 0, 3, session), 0);
    /* Without a session token: no option 2048. */
    n = config_get_build(b, sizeof b, 0x1234, tok, SERIAL, NULL, 0, 0, 3, NULL);
    CHECK_EQ(n, 45u - 11u);
}

/* --- tanoclo's answers ----------------------------------------------------------- */
/* Every TLV line of a whole config. */
static unsigned lines(const struct config_get *g, char out[][96], unsigned max) {
    size_t   pos = 0;
    unsigned n   = 0;
    char     l[96];
    while (config_get_tlv_line(g, &pos, l, sizeof l)) {
        if (n < max) {
            memcpy(out[n], l, sizeof l);
        }
        n++;
    }
    return n;
}

static bool has_line(char ls[][96], unsigned n, const char *want) {
    for (unsigned i = 0; i < n; i++) {
        if (strcmp(ls[i], want) == 0) {
            return true;
        }
    }
    return false;
}

static void test_tanoclo(void) {
    static struct config_get g;
    uint8_t                  buf[256], want[256];
    struct coap_msg          m;

    config_get_begin(&g);
    m = msg_hex(valid_hex, buf);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_VALID);
    config_get_begin(&g);
    m = msg_hex(valid_noopt_hex, buf);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_VALID);

    /* One block. */
    config_get_begin(&g);
    m = msg_hex(small_hex, buf);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_CONTENT);
    size_t wn = unhex(small_payload_hex, want);
    CHECK_EQ(g.len, 55);
    CHECK_EQ(wn, 55);
    CHECK_MEM(g.body, want, wn);
    CHECK_EQ(g.etag_len, 8);
    CHECK_MEM(g.etag, theirs, 8);
    CHECK_EQ(g.blocks, 1);
    /* Its TLVs, as text only: 0x016a = 26 is logged, nothing else. */
    char     ls[16][96];
    unsigned n = lines(&g, ls, 16);
    CHECK_EQ(n, 11);
    CHECK(has_line(ls, n, "0x016a (1 B) = 26 (RF channel: logged only, never applied)"));
    CHECK(has_line(ls, n, "0x015c (2 B) = 4242 (home id)"));
    CHECK(has_line(ls, n, "0x0143 (1 B) = 0 (stock: feature flags)"));
    CHECK(has_line(ls, n, "0x0158 (2 B) = 512 (stock: stored only)"));
    CHECK(has_line(ls, n, "0x0149 (10 B)"));
    CHECK(has_line(ls, n, "0x02b3 (1 B)"));

    /* Two blocks: block 0 with M, then block 1 asked for and taken. */
    config_get_begin(&g);
    m = msg_hex(big0_hex, buf);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_NEXT);
    CHECK_EQ(g.num, 1);
    CHECK_EQ(g.szx, 3);
    CHECK_EQ(g.len, 128);
    m = msg_hex(big1_hex, buf);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_CONTENT);
    CHECK_EQ(g.len, 215);
    CHECK_EQ(g.blocks, 2);
    CHECK_EQ(g.etag_len, 8);
    CHECK_MEM(g.etag, theirs, 8);
    /* 40 bindings 0x015e, one of them split over the blocks, put together. */
    n = lines(&g, ls, 16);
    CHECK_EQ(n, 51);

    /* Refusals. */
    config_get_begin(&g);
    m = msg_hex(nf_hex, buf);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_CLEAR);
    m = msg_hex(gw_hex, buf);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_IGNORED);
}

/* --- Block2 edge cases --------------------------------------------------------- */
/* An ACK with code, an ETag (etag_len 0: none), Block2 (b2 < 0: none; else
 * its value) and a payload of plen bytes of fill. */
static struct coap_msg ack(uint8_t       *buf,
                           size_t         cap,
                           uint8_t        type,
                           uint8_t        code,
                           const uint8_t *etag,
                           size_t         etag_len,
                           long           b2,
                           size_t         plen,
                           uint8_t        fill) {
    struct coap_writer w;
    struct coap_msg    m;
    coap_begin(&w, buf, cap, type, code, 0x1234, tok, 4);
    if (etag_len) {
        coap_option(&w, COAP_OPT_ETAG, etag, etag_len);
    }
    if (b2 >= 0) {
        uint8_t v[4];
        size_t  vl = 0;
        if (b2 > 0xffffff) {
            v[0] = (uint8_t)(b2 >> 24);
            v[1] = (uint8_t)(b2 >> 16);
            v[2] = (uint8_t)(b2 >> 8);
            v[3] = (uint8_t)b2;
            vl   = 4;
        } else {
            vl = coap_block1_put((uint32_t)b2 >> 4, (b2 & 8) != 0, (unsigned)b2 & 7u, v);
            if ((b2 & 7) == 7) {
                v[0] = (uint8_t)b2;
                vl   = 1;
            }
        }
        coap_option(&w, COAP_OPT_BLOCK2, v, vl);
    }
    static uint8_t p[1024];
    memset(p, fill, plen);
    coap_payload(&w, p, plen);
    CHECK(!w.overflow);
    CHECK(coap_parse(buf, w.len, &m));
    return m;
}
#define B2(num, more, szx) ((long)((num) << 4 | ((more) ? 8 : 0) | (szx)))

static void test_blocks(void) {
    static struct config_get g;
    static uint8_t           buf[1200];
    struct coap_msg          m;
#define ACK(code, et, el, b2, plen) ack(buf, sizeof buf, COAP_ACK, code, et, el, b2, plen, 0x5a)

    /* A NUM other than the one asked for. */
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, theirs, 8, B2(1, 0, 3), 10);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_BAD);
    CHECK(strstr(g.why, "number") != NULL);
    /* Block 0 with M but short. */
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, theirs, 8, B2(0, 1, 3), 100);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_BAD);
    /* Larger blocks than asked. */
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, theirs, 8, B2(0, 1, 4), 256);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_BAD);
    /* A block longer than its size. */
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, theirs, 8, B2(0, 0, 3), 129);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_BAD);
    /* Malformed Block2: SZX 7, four bytes. */
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, theirs, 8, 0x07, 10);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_BAD);
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, theirs, 8, 0x01000003L, 10);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_BAD);

    /* Smaller blocks than asked: block 0's size is kept. */
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, theirs, 8, B2(0, 1, 2), 64);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_NEXT);
    CHECK_EQ(g.num, 1);
    CHECK_EQ(g.szx, 2);
    /* ... and a size change after block 0 is refused. */
    m = ACK(COAP_CONTENT, theirs, 8, B2(1, 0, 1), 10);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_BAD);
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, theirs, 8, B2(0, 1, 2), 64);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_NEXT);
    m = ACK(COAP_CONTENT, NULL, 0, B2(1, 0, 2), 10); /* no ETag on a later block: taken */
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_CONTENT);
    CHECK_EQ(g.len, 74);
    CHECK_EQ(g.etag_len, 8); /* block 0's */

    /* The ETag changes between blocks: the transfer failed. */
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, theirs, 8, B2(0, 1, 3), 128);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_NEXT);
    m = ACK(COAP_CONTENT, stored, 8, B2(1, 0, 3), 10);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_BAD);
    CHECK(strstr(g.why, "ETag") != NULL);
    /* A shorter one too. */
    config_get_begin(&g);
    struct coap_msg m0 = ACK(COAP_CONTENT, theirs, 8, B2(0, 1, 3), 128);
    CHECK_EQ(config_get_answer(&g, &m0), CONFIG_GET_NEXT);
    m = ACK(COAP_CONTENT, theirs, 4, B2(1, 0, 3), 10);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_BAD);

    /* No Block2 to block 0: the whole config; to a later block: failed. */
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, theirs, 8, -1, 300);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_CONTENT);
    CHECK_EQ(g.len, 300);
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, theirs, 8, -1, CONFIG_GET_BODY_MAX + 1u);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_BAD);
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, theirs, 8, B2(0, 1, 3), 128);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_NEXT);
    m = ACK(COAP_CONTENT, theirs, 8, -1, 10);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_BAD);

    /* The buffer's limit: four full blocks with the last M 0 fit; a fifth
     * block is refused. */
    config_get_begin(&g);
    for (uint32_t i = 0; i < 4u; i++) {
        m = ACK(COAP_CONTENT, theirs, 8, B2(i, i < 3u, 3), 128);
        CHECK_EQ(config_get_answer(&g, &m), i < 3u ? CONFIG_GET_NEXT : CONFIG_GET_CONTENT);
    }
    CHECK_EQ(g.len, CONFIG_GET_BODY_MAX);
    config_get_begin(&g);
    for (uint32_t i = 0; i < 4u; i++) {
        m = ACK(COAP_CONTENT, theirs, 8, B2(i, 1, 3), 128);
        CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_NEXT);
    }
    m = ACK(COAP_CONTENT, theirs, 8, B2(4, 0, 3), 1);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_BAD);
    CHECK(strstr(g.why, "larger") != NULL);
    CHECK_EQ(g.len, CONFIG_GET_BODY_MAX);

    /* ETags of 0 and 9 bytes: none. */
    uint8_t nine[9] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, nine, 9, B2(0, 0, 3), 5);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_CONTENT);
    CHECK_EQ(g.etag_len, 0);
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, NULL, 0, B2(0, 0, 3), 5);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_CONTENT);
    CHECK_EQ(g.etag_len, 0);
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, theirs, 1, B2(0, 0, 3), 0);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_CONTENT);
    CHECK_EQ(g.etag_len, 1);
    CHECK_EQ(g.len, 0);

    /* Codes and types. */
    static const struct {
        uint8_t            code;
        enum config_get_rc rc;
    } codes[] = {
        {COAP_UNAUTH, CONFIG_GET_IGNORED},
        {COAP_BAD_REQUEST, CONFIG_GET_CLEAR},
        {COAP_FORBIDDEN, CONFIG_GET_CLEAR},
        {COAP_NOT_FOUND, CONFIG_GET_CLEAR},
        {COAP_INCOMPLETE, CONFIG_GET_CLEAR},
        {COAP_INTERNAL, CONFIG_GET_IGNORED},
        {COAP_UNAVAILABLE, CONFIG_GET_IGNORED},
        {COAP_CODE(5, 4), CONFIG_GET_IGNORED},
        {COAP_CHANGED, CONFIG_GET_BAD},
        {COAP_CONTINUE, CONFIG_GET_BAD},
        {0, CONFIG_GET_BAD}, /* an empty ACK */
    };
    for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++) {
        config_get_begin(&g);
        m = ACK(codes[i].code, NULL, 0, -1, 0);
        CHECK_EQ(config_get_answer(&g, &m), codes[i].rc);
    }
    config_get_begin(&g);
    m = ack(buf, sizeof buf, COAP_RST, 0, NULL, 0, -1, 0, 0);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_BAD);
    config_get_begin(&g);
    m = ack(buf, sizeof buf, COAP_CON, COAP_CONTENT, NULL, 0, B2(0, 0, 3), 4, 0);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_BAD);
    /* 2.03 to a later block. */
    config_get_begin(&g);
    m = ACK(COAP_CONTENT, theirs, 8, B2(0, 1, 3), 128);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_NEXT);
    m = ACK(COAP_VALID, theirs, 8, B2(1, 0, 3), 0);
    CHECK_EQ(config_get_answer(&g, &m), CONFIG_GET_BAD);
#undef ACK
}

/* --- TLV text --------------------------------------------------------------------- */
static void test_lines(void) {
    static struct config_get g;
    char                     l[96];
    size_t                   pos;
    config_get_begin(&g);
    /* 0x016a of 2 bytes, 0x021b u16, an unknown TLV, then one that runs past
     * the end. */
    static const uint8_t body[] = {0x01,
                                   0x6a,
                                   0x02,
                                   0x00,
                                   0x1a,
                                   0x02,
                                   0x1b,
                                   0x02,
                                   0x01,
                                   0x02,
                                   0x12,
                                   0x34,
                                   0x00,
                                   0x01,
                                   0x02,
                                   0x00,
                                   0x05,
                                   0x01};
    memcpy(g.body, body, sizeof body);
    g.len = sizeof body;
    pos   = 0;
    CHECK(config_get_tlv_line(&g, &pos, l, sizeof l));
    CHECK_EQ(strcmp(l, "0x016a (2 B) = 26 (RF channel: logged only, never applied)"), 0);
    CHECK(config_get_tlv_line(&g, &pos, l, sizeof l));
    CHECK_EQ(strcmp(l, "0x021b (2 B) = 258 (stock: u16)"), 0);
    CHECK(config_get_tlv_line(&g, &pos, l, sizeof l));
    CHECK_EQ(strcmp(l, "0x1234 (0 B)"), 0);
    CHECK(config_get_tlv_line(&g, &pos, l, sizeof l));
    CHECK_EQ(strcmp(l, "0x0102 (0 B)"), 0);
    CHECK(config_get_tlv_line(&g, &pos, l, sizeof l));
    CHECK_EQ(strcmp(l, "2 byte(s) left at byte 16, not a TLV"), 0);
    CHECK(!config_get_tlv_line(&g, &pos, l, sizeof l));
    /* A TLV longer than what is left. */
    config_get_begin(&g);
    static const uint8_t cut[] = {0x01, 0x43, 0x01, 0x07, 0x02, 0x21, 0x05, 0x01};
    memcpy(g.body, cut, sizeof cut);
    g.len = sizeof cut;
    pos   = 0;
    CHECK(config_get_tlv_line(&g, &pos, l, sizeof l));
    CHECK_EQ(strcmp(l, "0x0143 (1 B) = 7 (stock: feature flags)"), 0);
    CHECK(config_get_tlv_line(&g, &pos, l, sizeof l));
    CHECK_EQ(strcmp(l, "0x0221 (5 B) runs past the end at byte 4"), 0);
    CHECK(!config_get_tlv_line(&g, &pos, l, sizeof l));
    /* Two stray bytes. */
    static const uint8_t stray[] = {0x01, 0x43, 0x01, 0x07, 0x02, 0x21};
    memcpy(g.body, stray, sizeof stray);
    g.len = sizeof stray;
    pos   = 0;
    CHECK(config_get_tlv_line(&g, &pos, l, sizeof l));
    CHECK(config_get_tlv_line(&g, &pos, l, sizeof l));
    CHECK_EQ(strcmp(l, "2 byte(s) left at byte 4, not a TLV"), 0);
    CHECK(!config_get_tlv_line(&g, &pos, l, sizeof l));
    /* A short buffer cuts the text, never more. */
    pos = 0;
    char s[8];
    memset(s, 'x', sizeof s);
    CHECK(config_get_tlv_line(&g, &pos, s, 6));
    CHECK_EQ(strlen(s), 5);
    CHECK_EQ(s[7], 'x');
    /* Empty config: no line. */
    g.len = 0;
    pos   = 0;
    CHECK(!config_get_tlv_line(&g, &pos, l, sizeof l));
}

/* --- Scheduling (src/report.c) ---------------------------------------------------- */
static uint16_t next_mid = 0x100;
static uint32_t rnd0(void) {
    return 0; /* token 00 00 00 00, first timeout 2 s */
}
/* The stored ETag as src/etag.h gives it: not known until etag_known. */
static bool    etag_known;
static uint8_t etag_now[8];
static uint8_t etag_now_len;
static int     etag_calls;
static bool    get_etag(uint8_t tag[CONFIG_GET_ETAG_MAX], uint8_t *len) {
    etag_calls++;
    if (!etag_known) {
        return false;
    }
    memcpy(tag, etag_now, sizeof etag_now);
    *len = etag_now_len;
    return true;
}
static const struct report_ctx ctx = {.serial  = SERIAL,
                                      .own     = own,
                                      .session = session,
                                      .mid     = &next_mid,
                                      .rnd     = rnd0,
                                      .etag    = get_etag};

/* The request in flight: GET or PUT, its last path segment, its ETag and
 * Block2. */
struct sent {
    uint8_t  code;
    char     name[16];
    uint8_t  etag[8];
    size_t   etag_len;
    bool     has_b2;
    uint32_t num;
    unsigned szx;
    uint16_t mid;
};
static void parse_sent(const struct report *r, struct sent *s) {
    struct coap_msg m;
    memset(s, 0, sizeof *s);
    CHECK(coap_parse(r->msg, r->msg_len, &m));
    CHECK_EQ(m.type, COAP_CON);
    s->code            = m.code;
    s->mid             = m.mid;
    size_t         pos = 0, vl;
    unsigned       num = 0;
    const uint8_t *v;
    while (coap_next_option(&m, &pos, &num, &v, &vl)) {
        if (num == COAP_OPT_URI_PATH && vl < sizeof s->name) {
            memcpy(s->name, v, vl);
            s->name[vl] = '\0';
        } else if (num == COAP_OPT_ETAG && vl <= 8u) {
            memcpy(s->etag, v, vl);
            s->etag_len = vl;
        }
    }
    bool more;
    s->has_b2 = coap_block(&m, COAP_OPT_BLOCK2, &s->num, &more, &s->szx) == COAP_BLOCK_OK;
    if (m.code == COAP_GET) {
        CHECK(s->has_b2);
        CHECK(!more);
        CHECK_EQ(m.payload_len, 0);
        CHECK_EQ(strcmp(s->name, "config"), 0);
    }
}

/* An answer to the request in flight: code, ETag, Block2 (b2 < 0: none),
 * payload of plen bytes. */
static bool answer(struct report     *r,
                   uint8_t            code,
                   const uint8_t     *etag,
                   size_t             el,
                   long               b2,
                   size_t             plen,
                   uint32_t           now,
                   struct report_out *o) {
    static uint8_t     b[400];
    struct coap_writer w;
    struct coap_msg    m;
    coap_begin(&w, b, sizeof b, COAP_ACK, code, r->tx.mid, r->token, REPORT_TOKEN_LEN);
    if (el) {
        coap_option(&w, COAP_OPT_ETAG, etag, el);
    }
    if (b2 >= 0) {
        uint8_t v[3];
        size_t  vl = coap_block1_put((uint32_t)b2 >> 4, (b2 & 8) != 0, (unsigned)b2 & 7u, v);
        coap_option(&w, COAP_OPT_BLOCK2, v, vl);
    }
    static uint8_t p[256];
    memset(p, 0, sizeof p);
    coap_payload(&w, p, plen);
    CHECK(coap_parse(b, w.len, &m));
    return report_answer(r, &m, now, o);
}

/* Polls every 10 ms from *now to until; every PUT answered 2.04 at once,
 * the GET config by the given answer; records the order of the requests
 * and the GETs' times and ETags. */
struct tally {
    char              order[16][16];
    unsigned          n, gets;
    uint32_t          get_at[64];
    struct sent       last_get;
    struct report_out last_out;
};
enum srv {
    SRV_VALID,
    SRV_CONTENT,
    SRV_CONTENT_NO_ETAG,
    SRV_404,
    SRV_401,
    SRV_503,
    SRV_NONE,
    SRV_TWO_BLOCKS
};
static void run(struct report *r, uint32_t *now, uint32_t until, enum srv srv, struct tally *t) {
    for (; (int32_t)(*now - until) < 0; *now += 10u) {
        struct report_out o;
        if (report_poll(r, &ctx, *now, &o) != REPORT_SEND) {
            continue;
        }
        struct sent s;
        parse_sent(r, &s);
        if (t->n < 16u) {
            snprintf(t->order[t->n], 16, "%s", s.code == COAP_GET ? "config" : s.name);
        }
        t->n++;
        if (s.code != COAP_GET) {
            CHECK(answer(r, COAP_CHANGED, NULL, 0, -1, 0, *now, &o));
            continue;
        }
        if (s.num == 0u) {
            if (t->gets < 64u) {
                t->get_at[t->gets] = *now;
            }
            t->gets++;
            t->last_get = s;
        } else {
            CHECK_EQ(s.etag_len, 0); /* the ETag with block 0 only */
        }
        switch (srv) {
            case SRV_VALID:
                CHECK(answer(r, COAP_VALID, theirs, 8, B2(0, 0, 3), 0, *now, &o));
                break;
            case SRV_CONTENT:
                CHECK(answer(r, COAP_CONTENT, theirs, 8, B2(0, 0, 3), 20, *now, &o));
                break;
            case SRV_CONTENT_NO_ETAG:
                CHECK(answer(r, COAP_CONTENT, NULL, 0, B2(0, 0, 3), 20, *now, &o));
                break;
            case SRV_TWO_BLOCKS:
                CHECK(answer(r,
                             COAP_CONTENT,
                             theirs,
                             8,
                             B2(s.num, s.num == 0u, 3),
                             s.num == 0u ? 128u : 7u,
                             *now,
                             &o));
                break;
            case SRV_404:
                CHECK(answer(r, COAP_NOT_FOUND, NULL, 0, B2(0, 0, 3), 0, *now, &o));
                break;
            case SRV_401:
                CHECK(answer(r, COAP_UNAUTH, NULL, 0, -1, 0, *now, &o));
                break;
            case SRV_503:
                CHECK(answer(r, COAP_UNAVAILABLE, NULL, 0, -1, 0, *now, &o));
                break;
            case SRV_NONE:
                break;
        }
        if (srv != SRV_NONE && o.done) {
            t->last_out = o;
        }
    }
}

static struct report_fw fw_known(void) {
    struct report_fw f = {.known = true, .run_ver = 0xfa00, .run_st = 14, .reset = 4};
    memcpy(f.build, "abc1234", 7);
    return f;
}

static void test_order_and_etag(void) {
    static struct report r;
    struct tally         t   = {0};
    uint32_t             now = 1000;
    report_init(&r, 0);
    struct report_fw f = fw_known();
    report_fw(&r, &f);
    /* Not before the ETag is known: the rest of the burst goes on. */
    etag_known = false;
    report_session(&r, true, now);
    run(&r, &now, now + 1000u, SRV_VALID, &t);
    CHECK_EQ(t.gets, 0);
    CHECK(etag_calls > 0);
    CHECK_EQ(t.n, 4);
    CHECK_EQ(strcmp(t.order[0], "neighbors"), 0);
    CHECK_EQ(strcmp(t.order[1], "state"), 0);
    CHECK_EQ(strcmp(t.order[2], "sen"), 0);
    CHECK_EQ(strcmp(t.order[3], "err"), 0);
    etag_known   = true;
    etag_now_len = 8;
    memcpy(etag_now, stored, 8);
    run(&r, &now, now + 1000u, SRV_VALID, &t);
    CHECK_EQ(t.gets, 1);
    CHECK_EQ(t.last_get.etag_len, 8);
    CHECK_MEM(t.last_get.etag, stored, 8);
    CHECK_EQ(t.last_get.num, 0);
    CHECK_EQ(t.last_get.szx, 3);
    CHECK_EQ(t.last_out.kind, REPORT_CONFIG);
    CHECK_EQ(t.last_out.cfg, CONFIG_GET_VALID);
    CHECK_EQ(t.last_out.etag_do, REPORT_ETAG_KEEP); /* 2.03: nothing changes */
    CHECK_EQ(t.last_out.etag_sent, 8);

    /* Stock's order when the ETag is known at the login: neighbors,
     * fw/state, GET config, sen, err. */
    report_init(&r, 0);
    report_fw(&r, &f);
    memset(&t, 0, sizeof t);
    now = 5000;
    report_session(&r, true, now);
    run(&r, &now, now + 1000u, SRV_CONTENT, &t);
    CHECK_EQ(t.n, 5);
    CHECK_EQ(strcmp(t.order[0], "neighbors"), 0);
    CHECK_EQ(strcmp(t.order[1], "state"), 0);
    CHECK_EQ(strcmp(t.order[2], "config"), 0);
    CHECK_EQ(strcmp(t.order[3], "sen"), 0);
    CHECK_EQ(strcmp(t.order[4], "err"), 0);
    /* 2.05 with an ETag: stored. */
    CHECK_EQ(t.last_out.cfg, CONFIG_GET_CONTENT);
    CHECK_EQ(t.last_out.etag_do, REPORT_ETAG_SET);
    CHECK_EQ(t.last_out.etag_len, 8);
    CHECK_MEM(t.last_out.etag, theirs, 8);
    CHECK_EQ(t.last_out.cfg_len, 20);

    /* No stored ETag: no option. */
    report_init(&r, 0);
    memset(&t, 0, sizeof t);
    etag_now_len = 0;
    report_session(&r, true, now);
    run(&r, &now, now + 1000u, SRV_CONTENT, &t);
    CHECK_EQ(t.gets, 1);
    CHECK_EQ(t.last_get.etag_len, 0);
    etag_now_len = 8;

    /* Per answer code: what happens to the stored ETag. */
    static const struct {
        enum srv         srv;
        enum report_etag e;
        bool             ok;
    } cases[] = {
        {SRV_VALID, REPORT_ETAG_KEEP, true},
        {SRV_CONTENT, REPORT_ETAG_SET, true},
        {SRV_CONTENT_NO_ETAG, REPORT_ETAG_KEEP, true},
        {SRV_404, REPORT_ETAG_CLEAR, false},
        {SRV_401, REPORT_ETAG_KEEP, false},
        {SRV_503, REPORT_ETAG_KEEP, false},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        report_init(&r, 0);
        memset(&t, 0, sizeof t);
        report_session(&r, true, now);
        run(&r, &now, now + 1000u, cases[i].srv, &t);
        CHECK_EQ(t.gets, 1);
        CHECK_EQ(t.last_out.etag_do, cases[i].e);
        CHECK_EQ(t.last_out.retry_s, cases[i].ok ? 0u : REPORT_CFG_RETRY_MIN_S);
        CHECK_EQ(r.cfg_ok, cases[i].ok);
        CHECK_EQ(r.cfg_failed, !cases[i].ok);
    }

    /* Two blocks through the scheduler: block 1 asked for with a new
     * Message ID, the same token, no ETag; the ETag stored at the end. */
    report_init(&r, 0);
    memset(&t, 0, sizeof t);
    report_session(&r, true, now);
    run(&r, &now, now + 1000u, SRV_TWO_BLOCKS, &t);
    CHECK_EQ(t.gets, 1);
    CHECK_EQ(t.last_out.cfg, CONFIG_GET_CONTENT);
    CHECK_EQ(t.last_out.cfg_len, 135);
    CHECK_EQ(t.last_out.blocks, 2);
    CHECK_EQ(t.last_out.etag_do, REPORT_ETAG_SET);
}

static void test_timer(void) {
    static struct report r;
    struct tally         t   = {0};
    uint32_t             now = 1000;
    etag_known               = true;
    etag_now_len             = 8;
    report_init(&r, 0);
    report_session(&r, true, now);
    run(&r, &now, now + 4u * 3600000u + 1000u, SRV_VALID, &t);
    /* At the login, then every 3600 s exactly. */
    CHECK_EQ(t.gets, 5);
    for (unsigned i = 1; i < 5u; i++) {
        CHECK_EQ(t.get_at[i] - t.get_at[i - 1u], REPORT_CFG_EVERY_S * 1000u);
    }
    /* A reconnect alone sends none (a config came, the last one good). */
    unsigned before = t.gets;
    report_session(&r, false, now);
    report_session(&r, true, now);
    run(&r, &now, now + 1000u, SRV_VALID, &t);
    CHECK_EQ(t.gets, before);
    /* Due while no session is up: sent at the next login. */
    report_session(&r, false, now);
    run(&r, &now, t.get_at[4] + 3600000u + 5000u, SRV_VALID, &t);
    CHECK_EQ(t.gets, before);
    report_session(&r, true, now);
    run(&r, &now, now + 1000u, SRV_VALID, &t);
    CHECK_EQ(t.gets, before + 1u);

    /* Failures: again after 60, 120, 240, ... s, at most 3600 s; a good
     * answer goes back to 60 s and the hourly check. */
    report_init(&r, 0);
    memset(&t, 0, sizeof t);
    now = 1000;
    report_session(&r, true, now);
    run(&r, &now, now + 8u * 3600000u, SRV_503, &t);
    static const uint32_t gaps[] = {60, 120, 240, 480, 960, 1920, 3600, 3600, 3600};
    CHECK(t.gets >= 10u);
    for (unsigned i = 1; i < 10u; i++) {
        CHECK_EQ(t.get_at[i] - t.get_at[i - 1u], gaps[i - 1u] * 1000u);
    }
    memset(&t, 0, sizeof t);
    uint32_t t0 = now;
    run(&r, &now, now + 3600000u + 1000u, SRV_VALID, &t);
    CHECK_EQ(t.gets, 1); /* the retry, still on the failure's timer */
    CHECK(t.get_at[0] - t0 <= 3600000u);
    run(&r, &now, now + 2u * 3600000u, SRV_VALID, &t);
    CHECK_EQ(t.get_at[1] - t.get_at[0], 3600000u);
    CHECK_EQ(r.cfg_retry_s, REPORT_CFG_RETRY_MIN_S);

    /* A session start after a failure sends at once: the first since the
     * boot, and an hourly one after a good one. */
    report_init(&r, 0);
    memset(&t, 0, sizeof t);
    now = 1000;
    report_session(&r, true, now);
    run(&r, &now, now + 1000u, SRV_404, &t);
    CHECK_EQ(t.gets, 1);
    report_session(&r, false, now);
    report_session(&r, true, now);
    run(&r, &now, now + 1000u, SRV_VALID, &t);
    CHECK_EQ(t.gets, 2);
    run(&r, &now, t.get_at[1] + 3600000u + 1000u, SRV_503, &t);
    CHECK_EQ(t.gets, 3);
    CHECK(r.cfg_ok && r.cfg_failed);
    report_session(&r, false, now);
    report_session(&r, true, now);
    run(&r, &now, now + 1000u, SRV_VALID, &t);
    CHECK_EQ(t.gets, 4);

    /* No answer at all: given up after 5 sends, a failure. */
    report_init(&r, 0);
    memset(&t, 0, sizeof t);
    now = 1000;
    report_session(&r, true, now);
    struct report_out o;
    enum report_do    d;
    unsigned          sends = 0, gave_up = 0;
    for (uint32_t end = now + 120000u; (int32_t)(now - end) < 0; now += 10u) {
        d = report_poll(&r, &ctx, now, &o);
        if (d == REPORT_SEND || d == REPORT_RESEND) {
            struct sent s;
            parse_sent(&r, &s);
            if (s.code != COAP_GET) {
                CHECK(answer(&r, COAP_CHANGED, NULL, 0, -1, 0, now, &o));
            } else {
                sends++;
            }
        } else if (d == REPORT_GIVE_UP && o.kind == REPORT_CONFIG) {
            gave_up++;
            CHECK_EQ(o.cfg, CONFIG_GET_BAD);
            CHECK_EQ(o.retry_s, REPORT_CFG_RETRY_MIN_S);
            break;
        }
    }
    CHECK_EQ(sends, 5);
    CHECK_EQ(gave_up, 1);
    CHECK(r.cfg_failed);
    CHECK(!r.cfg_ok);
}

static void test_cut_and_stale(void) {
    static struct report r;
    struct report_out    o;
    uint32_t             now = 0;
    etag_known               = true;
    etag_now_len             = 8;
    memcpy(etag_now, stored, 8);
    report_init(&r, 0);
    report_session(&r, true, 0);
    /* neighbors and sen out of the way: answer the PUTs until the GET. */
    struct sent s;
    for (;;) {
        CHECK_EQ(report_poll(&r, &ctx, now, &o), REPORT_SEND);
        parse_sent(&r, &s);
        if (s.code == COAP_GET) {
            break;
        }
        CHECK(answer(&r, COAP_CHANGED, NULL, 0, -1, 0, now, &o));
    }
    uint16_t mid0 = s.mid;
    CHECK_EQ(s.etag_len, 8);
    CHECK(answer(&r, COAP_CONTENT, theirs, 8, B2(0, 1, 3), 128, now, &o));
    CHECK(!o.done);
    CHECK_EQ(report_poll(&r, &ctx, now, &o), REPORT_SEND);
    parse_sent(&r, &s);
    CHECK_EQ(s.code, COAP_GET);
    CHECK_EQ(s.num, 1);
    CHECK_EQ(s.etag_len, 0);
    CHECK(s.mid != mid0);
    /* A late copy of block 0's answer (its old Message ID): not taken. */
    {
        uint8_t            b[64];
        struct coap_writer w;
        struct coap_msg    m;
        coap_begin(&w, b, sizeof b, COAP_ACK, COAP_CONTENT, mid0, r.token, 4);
        CHECK(coap_parse(b, w.len, &m));
        CHECK(!report_answer(&r, &m, now, &o));
    }
    /* The session ends before block 1's answer: again from block 0, with
     * the ETag, in the next session; nothing stored. */
    report_session(&r, false, now + 10u);
    CHECK_EQ(report_poll(&r, &ctx, now + 20u, &o), REPORT_IDLE);
    report_session(&r, true, now + 30u);
    now += 30u;
    for (;;) {
        CHECK_EQ(report_poll(&r, &ctx, now, &o), REPORT_SEND);
        parse_sent(&r, &s);
        if (s.code == COAP_GET) {
            break;
        }
        CHECK(answer(&r, COAP_CHANGED, NULL, 0, -1, 0, now, &o));
    }
    CHECK_EQ(s.num, 0);
    CHECK_EQ(s.etag_len, 8);
    CHECK(answer(&r, COAP_VALID, theirs, 8, B2(0, 0, 3), 0, now, &o));
    CHECK(o.done);
    CHECK_EQ(o.etag_do, REPORT_ETAG_KEEP);

    /* The hourly check cut off by a session's end (a config came before):
     * sent again in the next session. */
    report_init(&r, 0);
    struct tally t = {0};
    now            = 0;
    report_session(&r, true, now);
    run(&r, &now, now + 1000u, SRV_VALID, &t);
    CHECK_EQ(t.gets, 1);
    run(&r, &now, t.get_at[0] + 3600000u + 10u, SRV_NONE, &t);
    CHECK_EQ(t.gets, 2);
    CHECK_EQ(r.kind, REPORT_CONFIG);
    report_session(&r, false, now);
    report_session(&r, true, now);
    run(&r, &now, now + 1000u, SRV_VALID, &t);
    CHECK_EQ(t.gets, 3);

    /* Without the callback (the earlier reports' tests): no GET config. */
    static const struct report_ctx none = {
        .serial = SERIAL, .own = own, .session = session, .mid = &next_mid, .rnd = rnd0};
    report_init(&r, 0);
    report_session(&r, true, 0);
    for (uint32_t i = 0; i < 100u; i++) {
        if (report_poll(&r, &none, i * 10u, &o) == REPORT_SEND) {
            parse_sent(&r, &s);
            CHECK(s.code != COAP_GET);
            CHECK(answer(&r, COAP_CHANGED, NULL, 0, -1, 0, i * 10u, &o));
        }
    }
}

int main(void) {
    test_request();
    test_tanoclo();
    test_blocks();
    test_lines();
    test_order_and_etag();
    test_timer();
    test_cut_and_stale();
    return TEST_REPORT("test_config_get");
}
