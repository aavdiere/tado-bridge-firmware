/* Host tests for the bridge's own requests (#15, #59, src/session_req.c):
 * the stock login's POST auth/token (options 11 auth, 11 token, 12 = 42, no
 * 2048; TLV 0x0260 then TLV 0x0007, as the stock bridge's, docs/server-api.md
 * "Stock bridge behaviour (P8.2 capture, [V])"), the login without a
 * credential (auth/key and auth/token with TLV 0x0260 only), GET time with
 * option 2048, and the limits. Byte for byte, and read back with the
 * firmware's own parser. Serials and credentials are made up, not a real
 * bridge's. */
#include "session_req.h"

#include "coap.h"

#include "test.h"

#include <stdint.h>

static const uint8_t tok[SESSION_REQ_TOKEN_LEN]    = {0xA1, 0xA2, 0xA3, 0xA4};
static const uint8_t sess[SESSION_REQ_SESSION_LEN] = {
    0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58};

/* src/store.c is linked for store_id_valid(); no flash here. */
bool store_port_read(uint32_t addr, uint8_t *dst, size_t n) {
    (void)addr;
    (void)dst;
    (void)n;
    return false;
}
bool store_port_program(uint32_t addr, const uint8_t *src, size_t n) {
    (void)addr;
    (void)src;
    (void)n;
    return false;
}
bool store_port_erase(uint32_t addr) {
    (void)addr;
    return false;
}

/* Test values only. */
static struct store_id make_id(bool cred) {
    struct store_id id = {.eui64 = {0x00, 0x1B, 0xC5, 0x07, 0x00, 0x00, 0x00, 0x2A}};
    strcpy(id.serial, "IB1234567890");
    if (cred) {
        for (unsigned i = 0; i < STORE_ID_CRED_LEN; i++) {
            id.cred[i] = (uint8_t)(0xC1u + i);
        }
        id.has_cred = true;
    }
    return id;
}

/* The stock login: POST auth/token, serial and credential. */
static void test_stock_auth_token(void) {
    struct store_id      id = make_id(true);
    uint8_t              p[SESSION_AUTH_PAYLOAD_MAX];
    size_t               pn       = session_auth_payload(&id, p);
    static const uint8_t want_p[] = {0x02, 0x60, 0x0C, 'I',  'B',  '1',  '2',  '3',  '4',
                                     '5',  '6',  '7',  '8',  '9',  '0',  0x00, 0x07, 0x10,
                                     0xC1, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9,
                                     0xCA, 0xCB, 0xCC, 0xCD, 0xCE, 0xCF, 0xD0};
    CHECK_EQ(pn, sizeof want_p);
    CHECK_MEM(p, want_p, sizeof want_p);

    uint8_t buf[128];
    size_t  n =
        session_req_build(buf, sizeof buf, COAP_POST, "auth/token", 0x1234, tok, NULL, p, pn);
    /* CON, TKL 4, POST, MID; Uri-Path "auth" (delta 11), "token" (delta 0),
     * Content-Format 42 (delta 1); no option 2048; the payload. */
    static const uint8_t want_h[] = {0x44, 0x02, 0x12, 0x34, 0xA1, 0xA2, 0xA3, 0xA4,
                                     0xB4, 'a',  'u',  't',  'h',  0x05, 't',  'o',
                                     'k',  'e',  'n',  0x11, 0x2A, 0xFF};
    CHECK_EQ(n, sizeof want_h + sizeof want_p);
    CHECK_MEM(buf, want_h, sizeof want_h);
    CHECK_MEM(buf + sizeof want_h, want_p, sizeof want_p);

    /* The same through the firmware's parser, as tanoclo reads it. */
    struct coap_msg m;
    CHECK(coap_parse(buf, n, &m));
    CHECK_EQ(m.type, COAP_CON);
    CHECK_EQ(m.code, COAP_POST);
    CHECK_EQ(m.mid, 0x1234);
    CHECK_EQ(m.tkl, SESSION_REQ_TOKEN_LEN);
    CHECK(coap_path_is(&m, "auth/token"));
    size_t         pos = 0;
    unsigned       num = 0, count = 0;
    const uint8_t *v;
    size_t         vl;
    bool           cf = false;
    while (coap_next_option(&m, &pos, &num, &v, &vl)) {
        count++;
        CHECK(num != COAP_OPT_SESSION);
        if (num == COAP_OPT_CONTENT_FORMAT) {
            cf = vl == 1u && v[0] == COAP_CF_OCTET_STREAM;
        }
    }
    CHECK_EQ(count, 3u);
    CHECK(cf);
    CHECK(tlv_find(m.payload, m.payload_len, SESSION_FID_SERIAL, &v, &vl));
    CHECK_EQ(vl, 12u);
    CHECK_MEM(v, "IB1234567890", 12);
    CHECK(tlv_find(m.payload, m.payload_len, SESSION_FID_CRED, &v, &vl));
    CHECK_EQ(vl, STORE_ID_CRED_LEN);
    CHECK_MEM(v, id.cred, STORE_ID_CRED_LEN);
}

/* No credential (record version 1 or 2): auth/key and auth/token carry
 * TLV 0x0260 only, never 0x0007. */
static void test_fallback(void) {
    struct store_id      id = make_id(false);
    uint8_t              p[SESSION_AUTH_PAYLOAD_MAX];
    size_t               pn       = session_auth_payload(&id, p);
    static const uint8_t want_p[] = {
        0x02, 0x60, 0x0C, 'I', 'B', '1', '2', '3', '4', '5', '6', '7', '8', '9', '0'};
    CHECK_EQ(pn, sizeof want_p);
    CHECK_MEM(p, want_p, sizeof want_p);
    const uint8_t *v;
    size_t         vl;
    CHECK(!tlv_find(p, pn, SESSION_FID_CRED, &v, &vl));

    uint8_t buf[128];
    size_t  n = session_req_build(buf, sizeof buf, COAP_POST, "auth/key", 0x0001, tok, NULL, p, pn);
    static const uint8_t want_h[] = {0x44, 0x02, 0x00, 0x01, 0xA1, 0xA2, 0xA3, 0xA4, 0xB4, 'a',
                                     'u',  't',  'h',  0x03, 'k',  'e',  'y',  0x11, 0x2A, 0xFF};
    CHECK_EQ(n, sizeof want_h + sizeof want_p);
    CHECK_MEM(buf, want_h, sizeof want_h);
    CHECK_MEM(buf + sizeof want_h, want_p, sizeof want_p);
}

/* GET time after auth/token: option 12 = 42, then 2048 (delta 2036:
 * nibble 14, 2036 - 269 = 0x06E7) with the session token; no payload. */
static void test_time(void) {
    uint8_t buf[64];
    size_t  n = session_req_build(buf, sizeof buf, COAP_GET, "time", 0xBEEF, tok, sess, NULL, 0);
    static const uint8_t want[] = {0x44, 0x01, 0xBE, 0xEF, 0xA1, 0xA2, 0xA3, 0xA4, 0xB4,
                                   't',  'i',  'm',  'e',  0x11, 0x2A, 0xE8, 0x06, 0xE7,
                                   0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58};
    CHECK_EQ(n, sizeof want);
    CHECK_MEM(buf, want, sizeof want);
    struct coap_msg m;
    CHECK(coap_parse(buf, n, &m));
    CHECK(coap_path_is(&m, "time"));
    CHECK_EQ(m.payload_len, 0u);
}

/* Limits: every serial length the identity record allows fits; the
 * longest login is SESSION_AUTH_PAYLOAD_MAX; an invalid identity gives
 * nothing; a buffer too small gives 0. */
static void test_limits(void) {
    static const char *const serials[] = {"IBX", "IB1234567890", "VA1234567890ABCD"};
    for (unsigned c = 0; c < 2; c++) {
        for (unsigned i = 0; i < sizeof serials / sizeof serials[0]; i++) {
            struct store_id id = make_id(c != 0u);
            memset(id.serial, 0, sizeof id.serial);
            strcpy(id.serial, serials[i]);
            uint8_t p[SESSION_AUTH_PAYLOAD_MAX];
            size_t  pn   = session_auth_payload(&id, p);
            size_t  want = 3u + strlen(serials[i]) + (c ? 3u + STORE_ID_CRED_LEN : 0u);
            CHECK_EQ(pn, want);
            uint8_t buf[256];
            size_t  n =
                session_req_build(buf, sizeof buf, COAP_POST, "auth/token", 7, tok, NULL, p, pn);
            CHECK(n > 0u);
            /* One byte short: nothing. */
            CHECK_EQ(session_req_build(buf, n - 1u, COAP_POST, "auth/token", 7, tok, NULL, p, pn),
                     0u);
        }
    }
    struct store_id id = make_id(true);
    memset(id.serial, 0, sizeof id.serial);
    strcpy(id.serial, "VA1234567890ABCD");
    uint8_t p[SESSION_AUTH_PAYLOAD_MAX];
    CHECK_EQ(session_auth_payload(&id, p), (size_t)SESSION_AUTH_PAYLOAD_MAX);

    /* Invalid identities: a blank credential, a credential without
     * has_cred, a bad serial. Nothing, and the buffer zeroed. */
    id = make_id(true);
    memset(id.cred, 0xFF, sizeof id.cred);
    memset(p, 0xAA, sizeof p);
    CHECK_EQ(session_auth_payload(&id, p), 0u);
    CHECK_EQ(p[0], 0);
    id          = make_id(true);
    id.has_cred = false;
    CHECK_EQ(session_auth_payload(&id, p), 0u);
    id           = make_id(false);
    id.serial[0] = 'i';
    CHECK_EQ(session_auth_payload(&id, p), 0u);
}

int main(void) {
    test_stock_auth_token();
    test_fallback();
    test_time();
    test_limits();
    return TEST_REPORT("test_session_req");
}
