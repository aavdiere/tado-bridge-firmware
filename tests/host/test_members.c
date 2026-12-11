/* Host tests for src/members.c: the devices of our network and the check
 * every downlink for a device passes, in both server modes (owner decision
 * 2026-12-10, relay filter). The Makefile builds this file twice:
 * test_members as the tanoclo (default) build compiles src/members.c
 * (SERVER_MODE_TADO=0), test_members_tado as the tado build does
 * (SERVER_MODE_TADO=1, with src/cloud_guard.c). Addresses and paths are
 * made up. */
#include "members.h"

#include "server_mode.h"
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

static void addr(uint8_t a[16], uint8_t last) {
    static const uint8_t base[16] = {
        0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0x02, 0x1b, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00};
    memcpy(a, base, 16);
    a[15] = last;
}

static void test_members(void) {
    struct members s;
    uint8_t        a[16], b[16], g[16];
    members_init(&s);
    addr(a, 1);
    addr(b, 2);
    CHECK(!members_has(&s, a));
    members_heard(&s, a, 1000u);
    CHECK(members_has(&s, a));
    CHECK(!members_has(&s, b));

    /* Only link-local addresses: a global one is ignored and never found,
     * even with the identifier of a member. */
    memcpy(g, a, 16);
    g[0] = 0x20;
    g[1] = 0x01;
    CHECK(!members_has(&s, g));
    addr(g, 3);
    g[7] = 1; /* fe80:0:0:1::/64 is not fe80::/64 */
    members_heard(&s, g, 1000u);
    CHECK(!members_has(&s, g));
    g[7] = 0;
    CHECK(!members_has(&s, g));

    /* Full: one device more than MEMBERS_MAX takes the place of the one
     * heard longest ago; hearing a member again keeps it. The clock wraps
     * on the way. */
    members_init(&s);
    uint32_t t0 = 0xFFFFFF00u;
    for (uint8_t i = 0; i < MEMBERS_MAX; i++) {
        addr(a, (uint8_t)(10u + i));
        members_heard(&s, a, t0 + i * 10u); /* 10 oldest, 10 + MEMBERS_MAX - 1 newest */
    }
    addr(a, 10);
    members_heard(&s, a, t0 + 5000u); /* 10 heard again: 11 is the oldest now */
    addr(b, 99);
    /* members_heard_left() names the one that left (#65 review nit 2): a
     * member heard again, or a new one with room, pushes nobody out. */
    uint8_t left[8] = {0};
    addr(a, 12);
    CHECK(!members_heard_left(&s, a, t0 + 5500u, left));
    CHECK(members_heard_left(&s, b, t0 + 6000u, left));
    addr(a, 11);
    CHECK_MEM(left, a + 8, 8);
    CHECK(!members_heard_left(&s, b, t0 + 6001u, left));
    CHECK(members_has(&s, b));
    addr(a, 10);
    CHECK(members_has(&s, a));
    addr(a, 11);
    CHECK(!members_has(&s, a));
    struct members e;
    members_init(&e);
    CHECK(!members_heard_left(&e, a, 1u, left));
    g[7] = 1;
    CHECK(!members_heard_left(&e, g, 1u, left)); /* not link-local: ignored */
    g[7] = 0;
    for (uint8_t i = 2; i < MEMBERS_MAX; i++) {
        addr(a, (uint8_t)(10u + i));
        CHECK(members_has(&s, a));
    }

    /* The zeroed static of src/session.c is the empty set, as after
     * members_init(). */
    static struct members z;
    addr(a, 0);
    CHECK(!members_has(&z, a));
    memset(a + 8, 0, 8); /* fe80:: with identifier 0: no used entry matches */
    CHECK(!members_has(&z, a));
}

/* The check of every downlink for a device (src/session.c on_message()). */
static void test_downlink(void) {
    struct members s;
    uint8_t        buf[256], ours[16], other[16];
    members_init(&s);
    addr(ours, 1);
    addr(other, 2);

    /* A boot: no device is ours before its first uplink or pairing. */
    struct coap_msg m = msg(buf, sizeof buf, COAP_PUT, "c/setpoint");
    CHECK_EQ(members_downlink(&s, ours, &m), MEMBERS_DOWN_NOT_OURS);
    members_heard(&s, ours, 0);

    m = msg(buf, sizeof buf, COAP_PUT, "c/setpoint");
    CHECK_EQ(members_downlink(&s, ours, &m), MEMBERS_DOWN_RELAY);
    CHECK_EQ(members_downlink(&s, other, &m), MEMBERS_DOWN_NOT_OURS);
    m = msg(buf, sizeof buf, COAP_PUT, "");
    CHECK_EQ(members_downlink(&s, ours, &m), MEMBERS_DOWN_RELAY); /* an answer */
    CHECK_EQ(members_downlink(&s, other, &m), MEMBERS_DOWN_NOT_OURS);
    m = msg(buf, sizeof buf, COAP_PUT, "d/IB0000FT01234567/fw/state"); /* never firmware */
    CHECK_EQ(members_downlink(&s, ours, &m), MEMBERS_DOWN_RELAY);
    CHECK_EQ(members_downlink(&s, other, &m), MEMBERS_DOWN_NOT_OURS);

    /* Firmware: tado mode refuses it for every device, ours too, before
     * membership; tanoclo mode has no firmware rule (tanoclo's proxy
     * filters firmware), so only membership counts. */
    static const char *const fw[] = {"d/fw", "fw/rq", "d/IB0000FT01234567/fw", "fw"};
    for (size_t i = 0; i < sizeof fw / sizeof fw[0]; i++) {
        m = msg(buf, sizeof buf, COAP_POST, fw[i]);
#if SERVER_MODE_TADO
        CHECK_EQ(members_downlink(&s, ours, &m), MEMBERS_DOWN_FIRMWARE);
        CHECK_EQ(members_downlink(&s, other, &m), MEMBERS_DOWN_FIRMWARE);
#else
        CHECK_EQ(members_downlink(&s, ours, &m), MEMBERS_DOWN_RELAY);
        CHECK_EQ(members_downlink(&s, other, &m), MEMBERS_DOWN_NOT_OURS);
#endif
    }

    /* A device that left the full set is refused again. */
    for (uint8_t i = 0; i < MEMBERS_MAX; i++) {
        addr(other, (uint8_t)(100u + i));
        members_heard(&s, other, 1000u + i);
    }
    m = msg(buf, sizeof buf, COAP_PUT, "c/setpoint");
    CHECK_EQ(members_downlink(&s, ours, &m), MEMBERS_DOWN_NOT_OURS);
    addr(other, 100);
    CHECK_EQ(members_downlink(&s, other, &m), MEMBERS_DOWN_RELAY);
}

int main(void) {
    printf("%s: server mode %s\n", TEST_NAME, SERVER_MODE_TADO ? "tado" : "tanoclo");
    test_members();
    test_downlink();
    return TEST_REPORT(TEST_NAME);
}
