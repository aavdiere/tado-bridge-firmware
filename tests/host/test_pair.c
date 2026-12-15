/* Host tests for src/pair.c (#19, #62): the Beacon Request check and the
 * Enhanced Beacon against freedo's vectors, the d/pair message byte for
 * byte, and the window: any device or the named one, one exchange at a
 * time, several devices in one window, limits, expiry, d/pair timing and
 * the answers that end an exchange. */
#include "pair.h"

#include "mbedtls/sha256.h"

#include "test.h"

/* freedo tado/beacon_test.go:62 (request) and :90 (beacon); joinerEUI
 * tado/pair_window_test.go:13, BridgeEUI tado/fixture_install_test.go:12.
 * Synthetic identities. */
static const uint8_t joiner[8] = {0x0b, 0xb1, 0xce, 0xfa, 0x07, 0xc5, 0x1b, 0x00};
static const uint8_t bridge[8] = {0x09, 0xa1, 0xce, 0xfa, 0x07, 0xc5, 0x1b, 0x00};
static const uint8_t other[8]  = {0x0b, 0xb1, 0xce, 0xfa, 0x08, 0xc5, 0x1b, 0x00};
static const uint8_t third[8]  = {0x0b, 0xb1, 0xce, 0xfa, 0x09, 0xc5, 0x1b, 0x00};

static const uint8_t request[27] = {
    0x0b, 0xe8, 0x7b, 0xff, 0xff, 0xff, 0xff, 0x0b, 0xb1, 0xce, 0xfa, 0x07, 0xc5, 0x1b,
    0x00, 0x04, 0x58, 0x14, 0x63, 0xf9, 0x01, 0x47, 0xed, 0x74, 0xca, 0xf1, 0xbd,
};
static const uint8_t beacon[32] = {
    0x18, 0xec, 0x59, 0xcd, 0xab, 0x0b, 0xb1, 0xce, 0xfa, 0x07, 0xc5, 0x1b, 0x00, 0x09, 0xa1, 0xce,
    0x08, 0x5a, 0x08, 0x64, 0xb7, 0x71, 0x9c, 0x19, 0xe3, 0x42, 0x85, 0xc9, 0xcd, 0xed, 0x7e, 0xc2,
};

static const uint8_t net_key[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
static uint8_t       rnd[PAIR_RAND_LEN];

/* A Beacon Request from src with MAC command cmd, sealed under the pairing
 * key (freedo beacon_test.go beaconRequest). */
static void make_request(uint8_t out[27], const uint8_t src[8], uint8_t cmd) {
    static struct ccm_key k;
    ccm_set_key(&k, pair_static_key);
    uint8_t hdr[16] = {0x0b, 0xe8, 0x11, 0xff, 0xff, 0xff, 0xff};
    memcpy(hdr + 7, src, 8);
    hdr[15]         = 0x04;
    uint8_t body[5] = {16, 0, 0, 0, cmd};
    CHECK_EQ(mac_seal(&k, hdr, body, sizeof body, out, 27), 27);
}

static void test_key_and_vectors(void) {
    CHECK_MEM(pair_static_key, "tado pairing key", 16);
    pair_init();
    CHECK_EQ(pair_check_request(request, sizeof request, true, 0), PAIR_REQ_CLOSED);
    uint8_t out[PAIR_BEACON_LEN];
    CHECK_EQ(pair_build_beacon(out, MAC_PAN_TADO, 0x59, joiner, bridge, 13537), 0); /* closed */

    /* A window for any device (#62): no joiner until a beacon goes. */
    CHECK(pair_open(NULL, net_key, rnd, 1000, PAIR_WINDOW_MS));
    CHECK(pair_active(1000));
    CHECK(pair_key()->set);
    uint8_t j[8];
    CHECK(!pair_joiner(j));
    CHECK(!pair_is_joiner(joiner));
    CHECK_EQ(pair_check_request(request, sizeof request, true, 1500), PAIR_REQ_OK);
    CHECK_EQ(pair_build_beacon(out, MAC_PAN_TADO, 0x59, joiner, bridge, 13537), PAIR_BEACON_LEN);
    CHECK_MEM(out, beacon, sizeof beacon);
    CHECK_EQ(mac_classify(out, sizeof out), MAC_BEACON);
    CHECK(!pair_is_joiner(joiner)); /* not before the beacon is on the air */
    CHECK(pair_beacon_sent(joiner, 1500));
    CHECK(pair_is_joiner(joiner));
    CHECK(!pair_is_joiner(other));
    CHECK(pair_joiner(j));
    CHECK_MEM(j, joiner, 8);

    /* Another network's PAN (#43): in the clear header, and sealed with it
     * (the header is the AAD); no beacon without a usable PAN. */
    uint8_t other_pan[PAIR_BEACON_LEN], body[16];
    size_t  n = 0;
    CHECK_EQ(pair_build_beacon(other_pan, 0x4E43u, 0x59, joiner, bridge, 13537), PAIR_BEACON_LEN);
    CHECK_EQ(other_pan[3], 0x43);
    CHECK_EQ(other_pan[4], 0x4E);
    CHECK_MEM(other_pan, beacon, 3);
    CHECK_MEM(other_pan + 5, beacon + 5, MAC_HDR_LEN - 5);
    CHECK(memcmp(other_pan + MAC_HDR_LEN, beacon + MAC_HDR_LEN, PAIR_BEACON_LEN - MAC_HDR_LEN)
          != 0);
    CHECK_EQ(mac_open(pair_key(), other_pan, sizeof other_pan, body, sizeof body, &n), MAC_OPEN_OK);
    CHECK_EQ(pair_build_beacon(out, 0xFFFFu, 0x59, joiner, bridge, 13537), 0);
    CHECK_EQ(pair_build_beacon(out, 0xFFFEu, 0x59, joiner, bridge, 13537), 0);

    /* The key the window hands out, for the joiner report (#59): only
     * while it is open; closing wipes it. */
    uint8_t k[16];
    CHECK(pair_net_key(k));
    CHECK_MEM(k, net_key, 16);
    pair_close();
    memset(k, 0xee, sizeof k);
    CHECK(!pair_net_key(k));
    CHECK_EQ(k[0], 0xee);           /* untouched */
    CHECK(!pair_is_joiner(joiner)); /* closed */
    CHECK(pair_joiner(j));          /* remembered for late answers */

    /* A named window (channel-26 build): its device is the joiner from the
     * opening on. */
    CHECK(pair_open(joiner, net_key, rnd, 2000, PAIR_WINDOW_MS));
    CHECK(pair_is_joiner(joiner));
    CHECK(!pair_is_joiner(other));
    pair_close();
}

static void test_requests_refused(void) {
    uint8_t r[27];
    pair_init();
    /* Named window: the vector comes from joiner, not the named device;
     * not decrypted, whatever the room. */
    CHECK(pair_open(other, net_key, rnd, 0, PAIR_WINDOW_MS));
    CHECK_EQ(pair_check_request(request, sizeof request, true, 10), PAIR_REQ_NOT_TARGET);
    CHECK_EQ(pair_check_request(request, sizeof request, false, 10), PAIR_REQ_NOT_TARGET);
    CHECK(!pair_beacon_sent(joiner, 10)); /* never to another device */
    CHECK(!pair_engaged(10));

    CHECK(pair_open(NULL, net_key, rnd, 0, PAIR_WINDOW_MS));
    CHECK_EQ(pair_check_request(request, 26, true, 10), PAIR_REQ_MALFORMED);
    memcpy(r, request, 27);
    r[3] = 0xCD; /* PAN */
    CHECK_EQ(pair_check_request(r, 27, true, 10), PAIR_REQ_MALFORMED);
    memcpy(r, request, 27);
    r[15] = 0x05;
    CHECK_EQ(pair_check_request(r, 27, true, 10), PAIR_REQ_MALFORMED);
    memcpy(r, request, 27);
    r[0] = 0x49;
    CHECK_EQ(pair_check_request(r, 27, true, 10), PAIR_REQ_MALFORMED);
    /* Not a tado node address: refused before it is decrypted. */
    static const uint8_t not_tado[8] = {0x0b, 0xb1, 0xce, 0xfa, 0x07, 0xc5, 0x1b, 0x01};
    static const uint8_t zero5[8]    = {0, 0, 0, 0, 0, 0xc5, 0x1b, 0x00};
    make_request(r, not_tado, 0x07);
    CHECK_EQ(pair_check_request(r, 27, true, 10), PAIR_REQ_MALFORMED);
    make_request(r, zero5, 0x07);
    CHECK_EQ(pair_check_request(r, 27, true, 10), PAIR_REQ_MALFORMED);
    CHECK(!pair_beacon_sent(not_tado, 10));
    for (unsigned i = 16; i < 27; i++) { /* sealed part or MIC damaged */
        memcpy(r, request, 27);
        r[i] ^= 0x10;
        CHECK_EQ(pair_check_request(r, 27, true, 10), PAIR_REQ_MIC);
    }
    make_request(r, joiner, 0x04);
    CHECK_EQ(pair_check_request(r, 27, true, 10), PAIR_REQ_NOT_BEACON_REQ);
    make_request(r, joiner, 0x07);
    CHECK_EQ(pair_check_request(r, 27, true, 10), PAIR_REQ_OK);
    /* Sealed under another key (a network key): refused. */
    static struct ccm_key nk;
    ccm_set_key(&nk, net_key);
    uint8_t body[5] = {16, 0, 0, 0, 7};
    CHECK_EQ(mac_seal(&nk, request, body, sizeof body, r, 27), 27);
    CHECK_EQ(pair_check_request(r, 27, true, 10), PAIR_REQ_MIC);

    /* Any device, as stock (#62): another device's request is answered
     * too while no exchange goes on. */
    make_request(r, other, 0x07);
    CHECK_EQ(pair_check_request(r, 27, true, 10), PAIR_REQ_OK);
    /* The device list is full and does not hold it: no beacon (#62). */
    CHECK_EQ(pair_check_request(r, 27, false, 10), PAIR_REQ_FULL);
    CHECK_EQ(pair_stats()->req[PAIR_REQ_FULL], 1);

    /* An exchange with joiner: other's request is not answered (busy, not
     * decrypted: even a damaged one counts as busy). */
    CHECK(pair_beacon_sent(joiner, 20));
    CHECK_EQ(pair_check_request(r, 27, true, 20), PAIR_REQ_BUSY);
    r[20] ^= 1;
    CHECK_EQ(pair_check_request(r, 27, true, 20), PAIR_REQ_BUSY);
    CHECK(!pair_beacon_sent(other, 20)); /* never during another's exchange */
    /* At most PAIR_EX_BEACONS_MAX beacons per exchange: joiner's requests
     * stop being answered, so they stop counting as progress. */
    unsigned ok = 0;
    for (unsigned i = 0; i < 2 * PAIR_EX_BEACONS_MAX; i++) {
        if (pair_check_request(request, 27, true, 20 + i) == PAIR_REQ_OK) {
            ok++;
            pair_beacon_sent(joiner, 20 + i);
        }
    }
    CHECK_EQ(ok, PAIR_EX_BEACONS_MAX - 1u); /* one sent above */
    CHECK_EQ(pair_check_request(request, 27, true, 40), PAIR_REQ_LIMIT);
    /* The exchange ends without progress; then anyone, other first here. */
    CHECK(!pair_engaged(20 + 2 * PAIR_EX_BEACONS_MAX + PAIR_EXCHANGE_IDLE_MS));
    make_request(r, other, 0x07);
    uint32_t t = 100000u;
    CHECK_EQ(pair_check_request(r, 27, true, t), PAIR_REQ_OK);
    CHECK(pair_beacon_sent(other, t));
    CHECK(pair_is_joiner(other));
    CHECK(!pair_is_joiner(joiner));
    CHECK_EQ(pair_check_request(request, 27, true, t), PAIR_REQ_BUSY);
    /* A request of the joiner itself with the list full: it is listed
     * (devlist_room() true), so room is not the question here; a new
     * exchange's beacon count starts again. */
    CHECK_EQ(pair_check_request(r, 27, true, t), PAIR_REQ_OK);
    pair_close();
}

static void test_window(void) {
    pair_init();
    /* Not a node address. */
    uint8_t bad[8];
    memcpy(bad, joiner, 8);
    bad[7] = 0x01;
    CHECK(!pair_open(bad, net_key, rnd, 0, PAIR_WINDOW_MS));
    CHECK(!pair_active(0));
    static const uint8_t zero_head[8] = {0, 0, 0, 0, 0, 0xc5, 0x1b, 0x00};
    CHECK(!pair_open(zero_head, net_key, rnd, 0, PAIR_WINDOW_MS));

    /* Expiry wipes the pairing key; the clock may wrap. */
    uint32_t t0 = 0xFFFFF000u;
    CHECK(pair_open(NULL, net_key, rnd, t0, PAIR_WINDOW_MS));
    CHECK(pair_beacon_sent(joiner, t0));
    CHECK(pair_active(t0 + PAIR_WINDOW_MS - 1u));
    CHECK(pair_is_joiner(joiner));
    CHECK(!pair_active(t0 + PAIR_WINDOW_MS));
    CHECK(!pair_key()->set);
    CHECK(!pair_is_joiner(joiner));
    CHECK_EQ(pair_check_request(request, 27, true, t0 + PAIR_WINDOW_MS + 1u), PAIR_REQ_CLOSED);
    CHECK_EQ(pair_left_ms(t0 + PAIR_WINDOW_MS), 0);

    /* Window length (#40): the server's duration, capped at PAIR_WINDOW_MS;
     * 0 opens nothing. */
    CHECK(!pair_open(NULL, net_key, rnd, t0, 0));
    CHECK(!pair_active(t0));
    CHECK_EQ(pair_left_ms(t0), 0);
    CHECK(pair_open(NULL, net_key, rnd, t0, 100000u));
    CHECK_EQ(pair_left_ms(t0), 100000);
    CHECK_EQ(pair_left_ms(t0 + 0x2000u), 100000 - 0x2000); /* across the wrap */
    CHECK(pair_active(t0 + 99999u));
    CHECK_EQ(pair_left_ms(t0 + 99999u), 1);
    CHECK(!pair_active(t0 + 100000u));
    CHECK(!pair_key()->set);
    CHECK(pair_open(joiner, net_key, rnd, t0, 1u));
    CHECK(pair_active(t0));
    CHECK(!pair_active(t0 + 1u));
    CHECK(pair_open(NULL, net_key, rnd, t0, PAIR_WINDOW_MS + 1u));
    CHECK_EQ(pair_left_ms(t0), PAIR_WINDOW_MS);
    /* tanoclo's 300 s and the old 600 s: capped at 120 s (#62). */
    CHECK(pair_open(NULL, net_key, rnd, t0, 300000u));
    CHECK_EQ(pair_left_ms(t0), 120000);
    CHECK(pair_open(NULL, net_key, rnd, t0, 600000u));
    CHECK_EQ(pair_left_ms(t0), 120000);
    CHECK(pair_open(NULL, net_key, rnd, t0, UINT32_MAX));
    CHECK_EQ(pair_left_ms(t0), PAIR_WINDOW_MS);
    CHECK(pair_active(t0 + PAIR_WINDOW_MS - 1u));
    CHECK(!pair_active(t0 + PAIR_WINDOW_MS));

    /* Advertisement pairs: none at the window's opening (#75), then
     * PAIR_EX_RA_PAIRS_MAX per exchange, none between exchanges, none when
     * closed. */
    CHECK(!pair_take_ra_pair(0));
    CHECK(pair_open(NULL, net_key, rnd, 0, PAIR_WINDOW_MS));
    CHECK(!pair_ra_pair_wanted(1));
    CHECK(!pair_take_ra_pair(1));
    CHECK(!pair_take_ra_pair(2));
    for (unsigned ex = 0; ex < 3u; ex++) {
        uint32_t t = 1000u + ex * (PAIR_EXCHANGE_IDLE_MS + 5000u); /* in 120 s */
        CHECK(pair_beacon_sent(ex == 1u ? other : joiner, t));
        for (unsigned i = 0; i < PAIR_EX_RA_PAIRS_MAX; i++) {
            CHECK(pair_take_ra_pair(t + 1u));
        }
        CHECK(!pair_take_ra_pair(t + 2u));
        CHECK(!pair_engaged(t + PAIR_EXCHANGE_IDLE_MS + 10u));
        CHECK(!pair_take_ra_pair(t + PAIR_EXCHANGE_IDLE_MS + 10u));
    }
    pair_close();
    CHECK(!pair_key()->set);
}

/* freedo tado/build_resources_test.go:196-203. */
static void test_coap(void) {
    static const uint8_t session[8]          = {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7};
    uint8_t              want[PAIR_COAP_LEN] = {
        0x40,
        0x02,
        0x22,
        0x22,
        0xb1,
        'd',
        0x04,
        'p',
        'a',
        'i',
        'r',
        0x11,
        42,
        0xe8,
        0x06,
        0xe7,
    };
    memcpy(want + 16, session, 8);
    want[24] = 0xff;
    want[25] = 0x12;
    want[26] = 0x10;
    memcpy(want + 27, net_key, 16);
    uint8_t out[64];
    CHECK_EQ(pair_build_coap(out, sizeof out, 0x2222, session, net_key), PAIR_COAP_LEN);
    CHECK_MEM(out, want, PAIR_COAP_LEN);
    CHECK_EQ(pair_build_coap(out, PAIR_COAP_LEN - 1u, 0x2222, session, net_key), 0);
}

static size_t ack(uint8_t *c, uint16_t mid, uint8_t code) {
    c[0] = 0x60; /* version 1, ACK, no token */
    c[1] = code;
    c[2] = (uint8_t)(mid >> 8);
    c[3] = (uint8_t)mid;
    return 4;
}

/* The session value of the window's datagram n, as pair.h says it is
 * derived from the seed (rnd after the two MID bytes). */
static void want_session(uint32_t n, uint8_t out[8]) {
    static const char tag[] = "tado-bridge d/pair session";
    uint8_t           in[sizeof tag - 1u + PAIR_SEED_LEN + 4u], h[32];
    memcpy(in, tag, sizeof tag - 1u);
    memcpy(in + sizeof tag - 1u, rnd + 2, PAIR_SEED_LEN);
    for (unsigned i = 0; i < 4u; i++) {
        in[sizeof tag - 1u + PAIR_SEED_LEN + i] = (uint8_t)(n >> (8u * i));
    }
    CHECK_EQ(mbedtls_sha256(in, sizeof in, h, 0), 0);
    memcpy(out, h, 8);
}

static void test_dpair(void) {
    uint8_t c[64], sess[8];
    pair_init();
    for (unsigned i = 0; i < PAIR_RAND_LEN; i++) {
        rnd[i] = (uint8_t)(0x30 + i);
    }
    CHECK(pair_open(NULL, net_key, rnd, 0, PAIR_WINDOW_MS));
    CHECK_EQ(pair_dpair_due(c, sizeof c, 100000), 0); /* nobody heard */
    CHECK(!pair_note_joiner(100));                    /* no joiner yet: nothing to note */

    /* A request answered but its beacon not sent: nothing. */
    CHECK_EQ(pair_check_request(request, 27, true, 1000), PAIR_REQ_OK);
    CHECK(!pair_engaged(1000));
    CHECK_EQ(pair_dpair_due(c, sizeof c, 1000 + PAIR_DPAIR_FALLBACK_MS), 0);
    /* After the beacon only: the fallback delay. The beacon starts the
     * exchange (true: the link layer drops the joiner's anchor, #42). */
    CHECK(pair_beacon_sent(joiner, 1000));
    CHECK(pair_engaged(1000));
    CHECK_EQ(pair_dpair_due(c, sizeof c, 1000 + PAIR_DPAIR_FALLBACK_MS - 1u), 0);
    /* Its Router Solicitation brings it forward; the exchange goes on, it
     * does not start again. */
    CHECK(!pair_note_joiner(3000));
    CHECK(!pair_beacon_sent(joiner, 3000));
    CHECK_EQ(pair_dpair_due(c, sizeof c, 3000 + PAIR_DPAIR_DELAY_MS - 1u), 0);
    CHECK_EQ(pair_dpair_due(c, sizeof c, 3000 + PAIR_DPAIR_DELAY_MS), PAIR_COAP_LEN);
    uint16_t mid0 = (uint16_t)(c[2] << 8 | c[3]);
    CHECK(mid0 >= 0x4000 && mid0 < 0x6000);
    CHECK_EQ(mid0, 0x4000 + (0x3031 % 0x2000));
    want_session(0, sess);
    CHECK_MEM(c + 16, sess, 8);
    CHECK_MEM(c + 27, net_key, 16);
    /* One in flight at a time. */
    CHECK(!pair_note_joiner(7000));
    CHECK_EQ(pair_dpair_due(c, sizeof c, 20000), 0);

    /* A report for another device does not end it. Every attempt failed:
     * the next one waits for the joiner's next frame. */
    pair_dpair_done(other, false);
    CHECK_EQ(pair_dpair_due(c, sizeof c, 20000), 0);
    CHECK_EQ(pair_stats()->dpair_failed, 0);
    pair_dpair_done(joiner, false);
    CHECK_EQ(pair_dpair_due(c, sizeof c, 30000), 0);
    pair_note_joiner(31000);
    CHECK_EQ(pair_dpair_due(c, sizeof c, 31000 + PAIR_DPAIR_DELAY_MS), PAIR_COAP_LEN);
    CHECK_EQ((uint16_t)(c[2] << 8 | c[3]), (uint16_t)(mid0 + 1u));
    want_session(1, sess);
    CHECK_MEM(c + 16, sess, 8); /* a new session value */
    pair_dpair_done(joiner, true);
    pair_note_joiner(40000);
    CHECK_EQ(pair_dpair_due(c, sizeof c, 40000 + PAIR_DPAIR_DELAY_MS), PAIR_COAP_LEN);
    uint32_t failed = pair_stats()->ex_failed;
    pair_dpair_done(joiner, false);
    /* The exchange's last d/pair failed: the exchange has failed. */
    CHECK(!pair_engaged(43000));
    CHECK_EQ(pair_stats()->ex_failed, failed + 1u);
    /* A new exchange (the same device's frame) has its own d/pair. */
    CHECK(pair_note_joiner(50000));
    CHECK(pair_engaged(50000));
    CHECK_EQ(pair_dpair_due(c, sizeof c, 50000 + PAIR_DPAIR_DELAY_MS), PAIR_COAP_LEN);
    CHECK_EQ((uint16_t)(c[2] << 8 | c[3]), (uint16_t)(mid0 + 3u));
    want_session(3, sess);
    CHECK_MEM(c + 16, sess, 8);
    pair_dpair_done(joiner, true);
    CHECK_EQ(pair_stats()->dpair_delivered, 2);

    /* Answers. */
    uint8_t m[8];
    CHECK_EQ(pair_reply(joiner, m, ack(m, 0x7123, 0x44)), PAIR_REPLY_NONE); /* the server's */
    CHECK_EQ(pair_reply(other, m, ack(m, mid0, 0x44)), PAIR_REPLY_NONE);    /* not its d/pair */
    m[0] = 0x40; /* a CON request from the joiner */
    CHECK_EQ(pair_reply(joiner, m, 4), PAIR_REPLY_NONE);
    (void)ack(m, mid0, 0x44);
    CHECK_EQ(pair_reply(joiner, m, 3), PAIR_REPLY_NONE); /* too short */
    /* Answers to the last exchange's d/pair leave this one alone. */
    CHECK_EQ(pair_reply(joiner, m, ack(m, (uint16_t)(mid0 + 2u), 0x83)), PAIR_REPLY_OTHER);
    CHECK(pair_engaged(56000));
    uint32_t paired = pair_stats()->paired;
    CHECK_EQ(pair_reply(joiner, m, ack(m, (uint16_t)(mid0 + 1u), 0x44)), PAIR_REPLY_PAIRED);
    CHECK(pair_engaged(56000));
    CHECK(pair_key()->set);
    CHECK_EQ(pair_stats()->paired, paired + 1u);
    /* A copy for the same exchange counts once, also after the window. */
    CHECK_EQ(pair_reply(joiner, m, ack(m, mid0, 0x44)), PAIR_REPLY_PAIRED);
    CHECK_EQ(pair_stats()->paired, paired + 1u);
    pair_close();
    CHECK(!pair_key()->set);
    CHECK_EQ(pair_reply(joiner, m, ack(m, mid0, 0x44)), PAIR_REPLY_PAIRED);
    CHECK_EQ(pair_stats()->paired, paired + 1u);

    /* A new window forgets the old MIDs. */
    CHECK(pair_open(NULL, net_key, rnd, 70000, PAIR_WINDOW_MS));
    CHECK_EQ(pair_reply(joiner, m, ack(m, mid0, 0x44)), PAIR_REPLY_NONE);
    /* Closing the window stops d/pair. */
    pair_beacon_sent(joiner, 70000);
    pair_close();
    CHECK_EQ(pair_dpair_due(c, sizeof c, 90000), 0);

    /* The answers of the last PAIR_DPAIR_LOG datagrams are recognised; an
     * older one is not (relayed as any other message). */
    CHECK(pair_open(NULL, net_key, rnd, 100000, PAIR_WINDOW_MS));
    uint16_t first = 0;
    uint32_t t     = 100000;
    for (unsigned i = 0; i < PAIR_DPAIR_LOG + 1u; i++) {
        /* A new exchange each time (the last one ended paired), all in the
         * 120 s window. */
        t += 2u * PAIR_DPAIR_DELAY_MS;
        CHECK(pair_beacon_sent(joiner, t));
        (void)pair_note_joiner(t);
        CHECK_EQ(pair_dpair_due(c, sizeof c, t + PAIR_DPAIR_DELAY_MS), PAIR_COAP_LEN);
        uint16_t mid = (uint16_t)(c[2] << 8 | c[3]);
        if (i == 0) {
            first = mid;
        }
        pair_dpair_done(joiner, true);
        CHECK_EQ(pair_reply(joiner, m, ack(m, mid, 0x44)), PAIR_REPLY_PAIRED);
    }
    CHECK_EQ(pair_reply(joiner, m, ack(m, first, 0x44)), PAIR_REPLY_NONE);
    CHECK_EQ(pair_reply(joiner, m, ack(m, (uint16_t)(first + 1u), 0x44)), PAIR_REPLY_PAIRED);
    pair_close();
}

/* The 120 s window (#62; 10 minutes before) and its exchanges (owner spec 2026-11-17): a
 * pairing ends its exchange, not the window; the joiner may pair again;
 * an exchange without progress ends; a d/pair in flight holds it. */
static void test_exchange(void) {
    uint8_t c[64], m[8];
    CHECK_EQ(PAIR_WINDOW_MS, 120000u);
    pair_init();
    uint32_t t0 = 0xFFFF0000u; /* the millisecond clock wraps inside the window */
    CHECK(pair_open(NULL, net_key, rnd, t0, PAIR_WINDOW_MS));
    CHECK(!pair_engaged(t0));

    /* No advertisement pair at the window's opening (#75): only during an
     * exchange. */
    CHECK(!pair_ra_pair_wanted(t0 + 1000u));
    CHECK(!pair_take_ra_pair(t0 + 1000u));

    /* Exchange 1: a beacon sent, then no progress. */
    uint32_t t  = t0 + 2000u;
    uint32_t ex = pair_stats()->exchanges, idle = pair_stats()->ex_idle;
    CHECK_EQ(pair_check_request(request, 27, true, t), PAIR_REQ_OK);
    CHECK(pair_beacon_sent(joiner, t));
    CHECK(pair_engaged(t));
    CHECK_EQ(pair_stats()->exchanges, ex + 1u);
    CHECK(pair_ra_pair_wanted(t));
    CHECK(!pair_beacon_sent(joiner, t + 8000u)); /* another beacon: the same exchange */
    CHECK_EQ(pair_stats()->exchanges, ex + 1u);
    t += 8000u;
    CHECK(pair_engaged(t - 5u));      /* a clock read a little earlier: not idle */
    CHECK(!pair_note_joiner(t - 5u)); /* nor does it move the progress back */
    CHECK(pair_engaged(t + PAIR_EXCHANGE_IDLE_MS - 1u));
    CHECK(!pair_engaged(t + PAIR_EXCHANGE_IDLE_MS));
    CHECK_EQ(pair_stats()->ex_idle, idle + 1u);
    CHECK(pair_active(t + PAIR_EXCHANGE_IDLE_MS));
    /* Its fallback d/pair (due 12 s after the beacon) was not taken: gone. */
    CHECK_EQ(pair_dpair_due(c, sizeof c, t + PAIR_EXCHANGE_IDLE_MS + 1u), 0);

    /* Exchange 2: the joiner's frame; its d/pair in flight holds the
     * exchange however long it takes (longer than PAIR_EXCHANGE_IDLE_MS
     * here); delivered, then the 2.04. */
    t = t0 + 41000u;
    CHECK(pair_note_joiner(t)); /* after an idle end: a new exchange */
    CHECK(pair_engaged(t));
    CHECK_EQ(pair_stats()->exchanges, ex + 2u);
    t += PAIR_DPAIR_DELAY_MS;
    CHECK_EQ(pair_dpair_due(c, sizeof c, t), PAIR_COAP_LEN);
    uint16_t mid0 = (uint16_t)(c[2] << 8 | c[3]);
    t += PAIR_EXCHANGE_IDLE_MS + 5000u;
    CHECK(pair_engaged(t));
    pair_dpair_done(joiner, true);
    CHECK(pair_engaged(t + PAIR_EXCHANGE_IDLE_MS - 1u));
    t += PAIR_EXCHANGE_IDLE_MS - 1u;
    uint32_t paired = pair_stats()->paired;
    CHECK_EQ(pair_reply(joiner, m, ack(m, mid0, 0x44)), PAIR_REPLY_PAIRED);
    CHECK(!pair_engaged(t));
    CHECK(pair_active(t));
    CHECK(pair_key()->set);
    CHECK(pair_is_joiner(joiner));
    CHECK_EQ(pair_stats()->paired, paired + 1u);
    CHECK(!pair_ra_pair_wanted(t));

    /* Exchange 3: the same device pairs again in the window. */
    t = t0 + 110000u;
    CHECK_EQ(pair_check_request(request, 27, true, t), PAIR_REQ_OK);
    pair_beacon_sent(joiner, t);
    pair_note_joiner(t + 2000u);
    t += 2000u + PAIR_DPAIR_DELAY_MS;
    CHECK_EQ(pair_dpair_due(c, sizeof c, t), PAIR_COAP_LEN);
    CHECK_EQ((uint16_t)(c[2] << 8 | c[3]), (uint16_t)(mid0 + 1u));
    CHECK_MEM(c + 27, net_key, 16); /* the same network key */
    pair_dpair_done(joiner, true);
    /* A late copy of the 2.04 to exchange 2's d/pair: counted already,
     * and this exchange goes on. */
    CHECK_EQ(pair_reply(joiner, m, ack(m, mid0, 0x44)), PAIR_REPLY_PAIRED);
    CHECK(pair_engaged(t));
    CHECK_EQ(pair_stats()->paired, paired + 1u);
    CHECK_EQ(pair_reply(joiner, m, ack(m, (uint16_t)(mid0 + 1u), 0x44)), PAIR_REPLY_PAIRED);
    CHECK(!pair_engaged(t));
    CHECK_EQ(pair_stats()->paired, paired + 2u);

    /* The window ends 120 s after it opened, across the clock's wrap,
     * and wipes the keys; nothing is answered after it. */
    CHECK(pair_active(t0 + PAIR_WINDOW_MS - 1u));
    CHECK(pair_key()->set);
    CHECK(!pair_active(t0 + PAIR_WINDOW_MS));
    CHECK(!pair_key()->set);
    CHECK_EQ(pair_check_request(request, 27, true, t0 + PAIR_WINDOW_MS), PAIR_REQ_CLOSED);
    CHECK(!pair_note_joiner(t0 + PAIR_WINDOW_MS)); /* no window: no exchange, no anchor dropped */
    CHECK(!pair_beacon_sent(joiner, t0 + PAIR_WINDOW_MS));
    CHECK(!pair_engaged(t0 + PAIR_WINDOW_MS));

    /* Exchange 4, in the next window: answered with an error: failed. */
    uint32_t failed = pair_stats()->ex_failed;
    t               = t0 + PAIR_WINDOW_MS + 1000u;
    CHECK(pair_open(NULL, net_key, rnd, t, PAIR_WINDOW_MS));
    pair_note_joiner(t);
    CHECK(!pair_engaged(t)); /* a new window has no joiner yet */
    CHECK(pair_beacon_sent(joiner, t));
    t += PAIR_DPAIR_FALLBACK_MS;
    CHECK_EQ(pair_dpair_due(c, sizeof c, t), PAIR_COAP_LEN);
    uint16_t mid4 = (uint16_t)(c[2] << 8 | c[3]);
    pair_dpair_done(joiner, true);
    CHECK_EQ(pair_reply(joiner, m, ack(m, mid4, 0x80)), PAIR_REPLY_OTHER);
    CHECK(!pair_engaged(t));
    CHECK_EQ(pair_stats()->ex_failed, failed + 1u);
    CHECK_EQ(pair_stats()->paired, paired + 2u);

    /* Exchange 5: PAIR_EX_DPAIR_MAX datagrams, all failed; nothing more in
     * it, and it has failed. */
    t += 1000u;
    pair_note_joiner(t);
    for (unsigned i = 0; i < PAIR_EX_DPAIR_MAX; i++) {
        t += PAIR_DPAIR_DELAY_MS;
        CHECK_EQ(pair_dpair_due(c, sizeof c, t), PAIR_COAP_LEN);
        pair_dpair_done(joiner, false);
        if (i + 1u < PAIR_EX_DPAIR_MAX) {
            CHECK(pair_engaged(t));
            pair_note_joiner(t);
        }
    }
    CHECK(!pair_engaged(t));
    CHECK_EQ(pair_stats()->ex_failed, failed + 2u);
    CHECK_EQ(pair_dpair_due(c, sizeof c, t + PAIR_DPAIR_FALLBACK_MS), 0);
    pair_close();

    /* Closed during an exchange: the exchange ends with it. */
    CHECK(pair_open(joiner, net_key, rnd, 0, PAIR_WINDOW_MS));
    pair_note_joiner(10);
    CHECK(pair_engaged(10));
    pair_close();
    CHECK(!pair_engaged(10));
}

/* Several devices in one window (#62, owner decision 2026-12-10: as
 * stock, any number): one exchange at a time, each device with its own
 * d/pair, its own 2.04 and its own count; a late answer of the first
 * device during the second's exchange is still its pairing; a d/pair of
 * the first still in flight neither fails nor holds the second for ever. */
static void test_several_joiners(void) {
    uint8_t c[64], m[8], r[27], j[8];
    pair_init();
    uint32_t t = 5000;
    CHECK(pair_open(NULL, net_key, rnd, t, PAIR_WINDOW_MS));
    uint32_t paired = pair_stats()->paired, ex = pair_stats()->exchanges;

    /* A: beacon, Router Solicitation, d/pair. */
    CHECK_EQ(pair_check_request(request, 27, true, t), PAIR_REQ_OK);
    CHECK(pair_beacon_sent(joiner, t));
    /* B asks meanwhile: busy, it asks again 8 s later. */
    make_request(r, other, 0x07);
    CHECK_EQ(pair_check_request(r, 27, true, t + 1000u), PAIR_REQ_BUSY);
    pair_note_joiner(t + 2000u);
    t += 2000u + PAIR_DPAIR_DELAY_MS;
    CHECK_EQ(pair_dpair_due(c, sizeof c, t), PAIR_COAP_LEN);
    uint16_t mid_a = (uint16_t)(c[2] << 8 | c[3]);
    /* A's 2.04 comes before the coordinator's final report (its Enhanced
     * ACK was lost and the d/pair goes again): A has paired. */
    CHECK_EQ(pair_reply(joiner, m, ack(m, mid_a, 0x44)), PAIR_REPLY_PAIRED);
    CHECK(!pair_engaged(t));
    CHECK_EQ(pair_stats()->paired, paired + 1u);

    /* B's next request: answered, exchange 2 with B. */
    t += 3000u;
    CHECK_EQ(pair_check_request(r, 27, true, t), PAIR_REQ_OK);
    CHECK(pair_beacon_sent(other, t));
    CHECK_EQ(pair_stats()->exchanges, ex + 2u);
    CHECK(pair_joiner(j));
    CHECK_MEM(j, other, 8);
    CHECK(pair_is_joiner(other));
    CHECK(!pair_is_joiner(joiner)); /* A's frames are no longer tried under the pairing key */
    CHECK_EQ(pair_check_request(request, 27, true, t), PAIR_REQ_BUSY); /* A again: busy */
    pair_note_joiner(t + 2000u);
    /* A's d/pair is still in flight: B's, armed by B's frame, waits for
     * it ... */
    CHECK_EQ(pair_dpair_due(c, sizeof c, t + 2000u + PAIR_DPAIR_DELAY_MS), 0);
    /* ... and B's exchange does not end idle meanwhile. */
    CHECK(pair_engaged(t + 2000u + 2u * PAIR_EXCHANGE_IDLE_MS));
    t += 2000u + 2u * PAIR_EXCHANGE_IDLE_MS;
    /* A's final report, failed (its retries got no ACK): it does not fail
     * B's exchange, and B's d/pair goes at once. */
    uint32_t failed = pair_stats()->ex_failed;
    pair_dpair_done(other, false); /* not in flight: nothing */
    CHECK_EQ(pair_dpair_due(c, sizeof c, t), 0);
    pair_dpair_done(joiner, false);
    CHECK_EQ(pair_stats()->ex_failed, failed);
    CHECK(pair_engaged(t));
    CHECK_EQ(pair_dpair_due(c, sizeof c, t), PAIR_COAP_LEN);
    uint16_t mid_b = (uint16_t)(c[2] << 8 | c[3]);
    CHECK(mid_b != mid_a);
    CHECK_MEM(c + 27, net_key, 16);
    pair_dpair_done(other, true);
    /* A late copy of A's 2.04 during B's exchange: A's, counted already;
     * B's exchange goes on. B's own MID from A: not an answer. */
    CHECK_EQ(pair_reply(joiner, m, ack(m, mid_a, 0x44)), PAIR_REPLY_PAIRED);
    CHECK_EQ(pair_reply(joiner, m, ack(m, mid_b, 0x44)), PAIR_REPLY_NONE);
    CHECK(pair_engaged(t));
    CHECK_EQ(pair_stats()->paired, paired + 1u);
    CHECK_EQ(pair_reply(other, m, ack(m, mid_b, 0x44)), PAIR_REPLY_PAIRED);
    CHECK(!pair_engaged(t));
    CHECK_EQ(pair_stats()->paired, paired + 2u);

    /* C, a third device, in the same window. */
    t += 10000u;
    make_request(r, third, 0x07);
    CHECK_EQ(pair_check_request(r, 27, true, t), PAIR_REQ_OK);
    CHECK(pair_beacon_sent(third, t));
    t += PAIR_DPAIR_FALLBACK_MS;
    CHECK_EQ(pair_dpair_due(c, sizeof c, t), PAIR_COAP_LEN);
    uint16_t mid_c = (uint16_t)(c[2] << 8 | c[3]);
    pair_dpair_done(third, true);
    CHECK_EQ(pair_reply(third, m, ack(m, mid_c, 0x44)), PAIR_REPLY_PAIRED);
    CHECK_EQ(pair_stats()->paired, paired + 3u);
    CHECK_EQ(pair_stats()->exchanges, ex + 3u);
    CHECK(pair_active(t));
    /* A 65th device (the list full, room false) is not answered; a listed
     * one is. */
    CHECK_EQ(pair_check_request(request, 27, false, t), PAIR_REQ_FULL);
    CHECK_EQ(pair_check_request(request, 27, true, t), PAIR_REQ_OK);
    pair_close();
}

/* #88: d/pair is due and the exchange has sent neither an advertisement
 * pair nor a d/pair (the joiner sent no Router Solicitation): the link
 * layer sends the pair first. Not before d/pair is due, not once a pair
 * went (the joiner's solicitation asked for it), not after a d/pair, not
 * once skipped; a new exchange asks again. */
static void test_ra_before_dpair(void) {
    uint8_t c[64];
    pair_init();
    uint32_t t0 = 5000u;
    CHECK(!pair_dpair_wants_ra(t0));
    CHECK(pair_open(NULL, net_key, rnd, t0, PAIR_WINDOW_MS));
    CHECK(!pair_dpair_wants_ra(t0));
    CHECK(pair_beacon_sent(joiner, t0));
    CHECK(!pair_dpair_wants_ra(t0 + PAIR_DPAIR_FALLBACK_MS - 1u));
    CHECK(pair_dpair_wants_ra(t0 + PAIR_DPAIR_FALLBACK_MS));
    /* d/pair itself would be due: the caller asks first. */
    CHECK(pair_take_ra_pair(t0 + PAIR_DPAIR_FALLBACK_MS));
    CHECK(!pair_dpair_wants_ra(t0 + PAIR_DPAIR_FALLBACK_MS));
    CHECK_EQ(pair_dpair_due(c, sizeof c, t0 + PAIR_DPAIR_FALLBACK_MS + 2500u), PAIR_COAP_LEN);
    CHECK(!pair_dpair_wants_ra(t0 + PAIR_DPAIR_FALLBACK_MS + 2500u));
    pair_dpair_done(joiner, false);
    pair_note_joiner(t0 + 20000u); /* arms the next one: no pair before it (a d/pair went) */
    CHECK(!pair_dpair_wants_ra(t0 + 20000u + PAIR_DPAIR_DELAY_MS));
    pair_close();

    /* The joiner's solicitation came, but its pair could not be queued:
     * the pair goes before the d/pair it armed. Skipped: d/pair goes
     * without. */
    CHECK(pair_open(NULL, net_key, rnd, t0, PAIR_WINDOW_MS));
    CHECK(pair_beacon_sent(joiner, t0));
    CHECK(!pair_note_joiner(t0)); /* its solicitation: d/pair 3 s later */
    CHECK(pair_dpair_wants_ra(t0 + PAIR_DPAIR_DELAY_MS));
    pair_dpair_skip_ra();
    CHECK(!pair_dpair_wants_ra(t0 + PAIR_DPAIR_DELAY_MS));
    CHECK_EQ(pair_dpair_due(c, sizeof c, t0 + PAIR_DPAIR_DELAY_MS), PAIR_COAP_LEN);
    pair_dpair_done(joiner, true);
    /* A new exchange (the first ended idle) asks again. */
    uint32_t t = t0 + PAIR_DPAIR_DELAY_MS + PAIR_EXCHANGE_IDLE_MS + 10u;
    CHECK(!pair_engaged(t));
    CHECK(pair_note_joiner(t));
    CHECK(pair_dpair_wants_ra(t + PAIR_DPAIR_DELAY_MS));
    pair_close();
    CHECK(!pair_dpair_wants_ra(t + PAIR_DPAIR_DELAY_MS));
}

int main(void) {
    test_key_and_vectors();
    test_requests_refused();
    test_window();
    test_coap();
    test_dpair();
    test_exchange();
    test_several_joiners();
    test_ra_before_dpair();
    return TEST_REPORT("test_pair");
}
