/* Host tests for src/cloud_guard.c: what the bridge refuses from tado's
 * cloud in tado mode (#46): firmware paths as tanoclo's proxy filters them
 * (ws-server/lib/proxy-manager.js:274-306), the devices of our network, and
 * the certificate expiry test. Paths and addresses are made up; the
 * reference times are calendar.timegm() values. */
#include "cloud_guard.h"

#include "test.h"

#include <stdint.h>

/* A CON request with the given Uri-Path segments (joined by '/'; "" for
 * none) and an option before and after them, as tado's requests carry. */
static struct coap_msg msg(uint8_t *b, size_t cap, uint8_t code, const char *path) {
    static const uint8_t tok[4] = {1, 2, 3, 4};
    struct coap_writer   w;
    struct coap_msg      m;
    coap_begin(&w, b, cap, COAP_CON, code, 0x1234, tok, sizeof tok);
    coap_option(&w, COAP_OPT_ETAG, "\x01\x02", 2);
    for (const char *s = path; *s;) {
        const char *e = strchr(s, '/');
        size_t      n = e ? (size_t)(e - s) : strlen(s);
        coap_option(&w, COAP_OPT_URI_PATH, s, n);
        s += n + (e ? 1u : 0u);
    }
    coap_option(&w, COAP_OPT_CONTENT_FORMAT, "\x2a", 1);
    coap_payload(&w, "\x01\x02\x03", 3);
    memset(&m, 0, sizeof m);
    CHECK(!w.overflow && coap_parse(b, w.len, &m));
    return m;
}

static bool fw(const char *path) {
    uint8_t         b[512];
    struct coap_msg m = msg(b, sizeof b, COAP_POST, path);
    return cloud_guard_fw_path(&m);
}

static void test_fw_path(void) {
    /* The proxy's rules, each. */
    CHECK(fw("d/fw"));
    CHECK(fw("b/fw"));                  /* ends with /fw: our own update path */
    CHECK(fw("d/IB0000FT01234567/fw")); /* ends with /fw */
    CHECK(fw("d/fw/rq"));               /* contains /fw/ */
    CHECK(fw("d/IB0000FT01234567/fw/blk"));
    CHECK(fw("fw/rq")); /* starts with fw/, contains fw/rq */
    CHECK(fw("x/xfw/rq"));
    CHECK(fw("fw/x"));
    /* Ours on top: the lone path "fw". */
    CHECK(fw("fw"));
    /* Not firmware: fw/state anywhere (the bridge's own PUT d/<IB>/fw/state
     * and the proxy's exception), and what only looks alike. */
    CHECK(!fw("d/IB0000FT01234567/fw/state"));
    CHECK(!fw("fw/state"));
    CHECK(!fw("d/fw/state"));
    CHECK(!fw("d/fwx"));
    CHECK(!fw("firmware"));
    CHECK(!fw("d/ffw"));
    CHECK(!fw("d/IB0000FT01234567/config"));
    CHECK(!fw("d/I/IB0000FT01234567/pair"));
    CHECK(!fw("d/rfkey"));
    CHECK(!fw("auth/token"));
    CHECK(!fw("time"));
    CHECK(!fw("neighbors"));
    /* No Uri-Path: an answer, never one. */
    CHECK(!fw(""));

    /* A NUL inside a segment does not hide what follows it. */
    {
        uint8_t            b[64];
        struct coap_writer w;
        struct coap_msg    m;
        coap_begin(&w, b, sizeof b, COAP_CON, COAP_POST, 1, (const uint8_t *)"\x01", 1);
        coap_option(&w, COAP_OPT_URI_PATH, "d\0x", 3);
        coap_option(&w, COAP_OPT_URI_PATH, "fw", 2);
        CHECK(coap_parse(b, w.len, &m));
        CHECK(cloud_guard_fw_path(&m));
    }

    /* Length: 127 joined bytes are checked, 128 are refused unchecked. */
    {
        char p[200];
        memset(p, 'a', sizeof p);
        p[1]   = '/'; /* "a/" + 125 more: 127 */
        p[127] = '\0';
        CHECK(!fw(p));
        p[127] = 'a';
        p[128] = '\0';
        CHECK(fw(p));
        /* Many short segments that together are too long. */
        char   q[200];
        size_t n = 0;
        while (n + 2u < 140u) {
            q[n++] = 'a';
            q[n++] = '/';
        }
        q[n++] = 'a';
        q[n]   = '\0';
        CHECK(fw(q));
    }
}

static void addr(uint8_t a[16], uint8_t last) {
    static const uint8_t base[16] = {
        0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0x02, 0x1b, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00};
    memcpy(a, base, 16);
    a[15] = last;
}

static void test_members(void) {
    struct cloud_members s;
    uint8_t              a[16], b[16], g[16];
    cloud_members_init(&s);
    addr(a, 1);
    addr(b, 2);
    CHECK(!cloud_members_has(&s, a));
    cloud_members_heard(&s, a, 1000u);
    CHECK(cloud_members_has(&s, a));
    CHECK(!cloud_members_has(&s, b));

    /* Only link-local addresses: a global one is ignored and never found,
     * even with the identifier of a member. */
    memcpy(g, a, 16);
    g[0] = 0x20;
    g[1] = 0x01;
    CHECK(!cloud_members_has(&s, g));
    addr(g, 3);
    g[7] = 1; /* fe80:0:0:1::/64 is not fe80::/64 */
    cloud_members_heard(&s, g, 1000u);
    CHECK(!cloud_members_has(&s, g));
    g[7] = 0;
    CHECK(!cloud_members_has(&s, g));

    /* Full: the 17th device takes the place of the one heard longest ago;
     * hearing a member again keeps it. The clock wraps on the way. */
    cloud_members_init(&s);
    uint32_t t0 = 0xFFFFFF00u;
    for (uint8_t i = 0; i < CLOUD_GUARD_MEMBERS; i++) {
        addr(a, (uint8_t)(10u + i));
        cloud_members_heard(&s, a, t0 + i * 100u); /* 10 oldest, 25 newest */
    }
    addr(a, 10);
    cloud_members_heard(&s, a, t0 + 5000u); /* 10 heard again: 11 is the oldest now */
    addr(b, 99);
    cloud_members_heard(&s, b, t0 + 6000u);
    CHECK(cloud_members_has(&s, b));
    addr(a, 10);
    CHECK(cloud_members_has(&s, a));
    addr(a, 11);
    CHECK(!cloud_members_has(&s, a));
    for (uint8_t i = 2; i < CLOUD_GUARD_MEMBERS; i++) {
        addr(a, (uint8_t)(10u + i));
        CHECK(cloud_members_has(&s, a));
    }
}

static void test_downlink(void) {
    struct cloud_members s;
    uint8_t              buf[256], ours[16], other[16];
    cloud_members_init(&s);
    addr(ours, 1);
    addr(other, 2);
    cloud_members_heard(&s, ours, 0);

    struct coap_msg m = msg(buf, sizeof buf, COAP_PUT, "c/setpoint");
    CHECK_EQ(cloud_guard_downlink(&s, ours, &m), CLOUD_DOWN_RELAY);
    CHECK_EQ(cloud_guard_downlink(&s, other, &m), CLOUD_DOWN_NOT_OURS);
    m = msg(buf, sizeof buf, COAP_PUT, "");
    CHECK_EQ(cloud_guard_downlink(&s, ours, &m), CLOUD_DOWN_RELAY); /* an answer */
    CHECK_EQ(cloud_guard_downlink(&s, other, &m), CLOUD_DOWN_NOT_OURS);
    /* Firmware is refused for every device, ours too. */
    m = msg(buf, sizeof buf, COAP_POST, "d/fw");
    CHECK_EQ(cloud_guard_downlink(&s, ours, &m), CLOUD_DOWN_FIRMWARE);
    CHECK_EQ(cloud_guard_downlink(&s, other, &m), CLOUD_DOWN_FIRMWARE);
    m = msg(buf, sizeof buf, COAP_GET, "fw/rq");
    CHECK_EQ(cloud_guard_downlink(&s, ours, &m), CLOUD_DOWN_FIRMWARE);
}

static void test_expired(void) {
    /* The cloud's leaf, notAfter 2027-03-05 (stage 0); 23:59:59 for the test. */
    const uint32_t leaf_end = 1804291199u;
    CHECK(!cloud_guard_expired(2027, 3, 5, 23, 59, 59, leaf_end - 86400u));
    CHECK(!cloud_guard_expired(2027, 3, 5, 23, 59, 59, leaf_end)); /* valid up to and including */
    CHECK(cloud_guard_expired(2027, 3, 5, 23, 59, 59, leaf_end + 1u));
    /* Each field counts. */
    CHECK(cloud_guard_expired(2027, 3, 5, 23, 59, 58, leaf_end));
    CHECK(cloud_guard_expired(2027, 3, 5, 23, 58, 59, leaf_end));
    CHECK(cloud_guard_expired(2027, 3, 5, 22, 59, 59, leaf_end));
    CHECK(cloud_guard_expired(2027, 3, 4, 23, 59, 59, leaf_end));
    CHECK(cloud_guard_expired(2027, 2, 5, 23, 59, 59, leaf_end));
    CHECK(cloud_guard_expired(2026, 3, 5, 23, 59, 59, leaf_end));
    CHECK(!cloud_guard_expired(2027, 3, 6, 0, 0, 0, leaf_end));
    /* Month and leap-day boundaries against timegm(). */
    CHECK(!cloud_guard_expired(2000, 3, 1, 0, 0, 0, 951868800u));
    CHECK(cloud_guard_expired(2000, 3, 1, 0, 0, 0, 951868801u));
    CHECK(!cloud_guard_expired(2024, 2, 29, 12, 0, 0, 1709208000u));
    CHECK(cloud_guard_expired(2024, 2, 29, 12, 0, 0, 1709208001u));
    /* The root, notAfter 2039 (stage 0), today. */
    CHECK(!cloud_guard_expired(2039, 12, 31, 23, 59, 59, 2208988799u));
    CHECK(!cloud_guard_expired(2039, 12, 31, 23, 59, 59, 1796860800u));
    /* Beyond the 32-bit clock: never expired. */
    CHECK(!cloud_guard_expired(2106, 2, 7, 6, 28, 15, 0xFFFFFFFFu));
    CHECK(!cloud_guard_expired(9999, 12, 31, 23, 59, 59, 0xFFFFFFFFu));
    /* The epoch. */
    CHECK(!cloud_guard_expired(1970, 1, 1, 0, 0, 0, 0u));
    CHECK(cloud_guard_expired(1970, 1, 1, 0, 0, 0, 1u));
    /* Dates mbedTLS would not have parsed: expired. */
    CHECK(cloud_guard_expired(1969, 12, 31, 23, 59, 59, 0u));
    CHECK(cloud_guard_expired(10000, 1, 1, 0, 0, 0, 0u));
    CHECK(cloud_guard_expired(2030, 0, 1, 0, 0, 0, 0u));
    CHECK(cloud_guard_expired(2030, 13, 1, 0, 0, 0, 0u));
    CHECK(cloud_guard_expired(2030, 4, 31, 0, 0, 0, 0u));
    CHECK(cloud_guard_expired(2030, 1, 0, 0, 0, 0, 0u));
    CHECK(cloud_guard_expired(2030, 1, 1, 24, 0, 0, 0u));
    CHECK(cloud_guard_expired(2030, 1, 1, 0, 60, 0, 0u));
    CHECK(cloud_guard_expired(2030, 1, 1, 0, 0, 60, 0u));
    CHECK(cloud_guard_expired(2030, 1, 1, -1, 0, 0, 0u));
}

int main(void) {
    test_fw_path();
    test_members();
    test_downlink();
    test_expired();
    return TEST_REPORT(TEST_NAME);
}
