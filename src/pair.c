/* Pairing (#19). See pair.h.
 *
 * Ported from freedo: the Beacon Request check and the Enhanced Beacon of
 * tado/beacon.go and firmware/cc1101_bridge/cc1101_bridge.ino:923-974
 * (pairAnswer), the d/pair message of tado/build_resources.go:453-485
 * (BuildPairCoAP), and the window of tado/pair_window.go.
 * Copyright 2026 The freedo contributors. Licensed under the Apache License,
 * Version 2.0; see https://www.apache.org/licenses/LICENSE-2.0.
 *
 * Changes for this project:
 * - C, no allocation; the CCM* is src/ccm.c through src/mac.c.
 * - Any tado device may join, one exchange at a time (#62, owner decision
 *   2026-12-10); a channel-26 build's window names its one device and
 *   answers no other (#19, docs/bench-radio.md). freedo records every
 *   joiner and lets the operator pick one.
 * - The bridge is on its own: d/pair is sent by the window itself, a few
 *   seconds after the joiner has taken the beacon, not on an operator's
 *   request, and always under the pairing key.
 * - Each exchange counts what it sends (beacons, advertisement pairs,
 *   d/pair datagrams) and stops at fixed limits (pair.h).
 * - The window lasts 120 s (owner decision 2026-12-10, #62; 10 minutes
 *   before) and holds any number of exchanges; a 2.04 ends an exchange,
 *   not the window (owner spec 2026-11-17).
 * - d/pair's session values are derived from a random seed per window
 *   (SHA-256), not drawn one by one.
 * - The beacon carries the network record's PAN (#43), not freedo's
 *   constant cd ab.
 * - No advertisement pair when the window opens (#75): the joiner's
 *   solicitation asks for one, or the d/pair sends one first (#88). */
#include "pair.h"

#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"

#include <string.h>

const uint8_t pair_static_key[CCM_KEY_LEN] = {
    't',
    'a',
    'd',
    'o',
    ' ',
    'p',
    'a',
    'i',
    'r',
    'i',
    'n',
    'g',
    ' ',
    'k',
    'e',
    'y',
};

#define SEC_CTRL            0x04u /* freedo tado/beacon.go:24 (bcastSecCtrl) */
#define MAC_CMD_BEACON_REQ  0x07u
#define REQ_BODY_LEN        5u /* counter(4) command(1), without the FCS */
#define COAP_ACK            2u
#define COAP_CHANGED        0x44u /* 2.04 */
#define COAP_SESSION_OPTION 2048u
#define MID_FIRST           0x4000u
#define MID_SPAN            0x2000u

static struct {
    bool           open, named, have_joiner;
    uint32_t       opened_ms, window_ms;
    uint8_t        joiner[MAC_EUI_LEN]; /* the named device, or the current or last exchange's */
    uint8_t        net_key[CCM_KEY_LEN];
    struct ccm_key key; /* the pairing key's schedule */
    uint8_t        seed[PAIR_SEED_LEN];
    uint16_t       mid_off;

    /* The exchange (pair.h): going on, its number in this window (from 1),
     * the time of its last progress, and what it sent. */
    bool     engaged;
    unsigned exchange;
    uint32_t progress_ms;
    unsigned ex_beacons, ex_ra_pairs, ex_dpairs;
    bool     ra_skip; /* no advertisement pair before this exchange's d/pair (#88) */
    /* d/pair: due at due_ms once armed; one datagram in flight at most, to
     * flight_dst, of exchange flight_ex. dpair_n: datagrams of the window
     * (their MIDs and session values). */
    bool     armed, in_flight;
    uint32_t due_ms;
    uint8_t  flight_dst[MAC_EUI_LEN];
    unsigned flight_ex;
    uint32_t dpair_n;
    /* The last PAIR_DPAIR_LOG datagrams, for their answers. */
    struct {
        bool     used, paired;
        uint16_t mid;
        unsigned ex;
        uint8_t  dst[MAC_EUI_LEN];
    } log[PAIR_DPAIR_LOG];
} w;

static struct pair_stats stats;

void pair_init(void) {
    pair_close();
    w.named       = false;
    w.have_joiner = false;
    w.dpair_n     = 0;
    w.in_flight   = false;
    w.exchange    = 0;
    memset(w.log, 0, sizeof w.log);
}

static bool node_address(const uint8_t wire[MAC_EUI_LEN]) {
    static const uint8_t zero[5];
    return memcmp(wire + 5, mac_eui_suffix, 3) == 0 && memcmp(wire, zero, 5) != 0;
}

bool pair_open(const uint8_t *only,
               const uint8_t  net_key[CCM_KEY_LEN],
               const uint8_t  rnd[PAIR_RAND_LEN],
               uint32_t       now_ms,
               uint32_t       window_ms) {
    pair_init();
    if ((only && !node_address(only)) || window_ms == 0) {
        return false;
    }
    ccm_set_key(&w.key, pair_static_key);
    if (!w.key.set) {
        pair_close();
        return false;
    }
    if (only) {
        memcpy(w.joiner, only, MAC_EUI_LEN);
        w.named       = true;
        w.have_joiner = true;
    }
    memcpy(w.net_key, net_key, CCM_KEY_LEN);
    memcpy(w.seed, rnd + 2, PAIR_SEED_LEN);
    /* Below the server's 0x7000-0xFFFF (tanoclo ws-server/lib/coap-transport.js:39-44),
     * so an answer to the server's request is never taken for ours. */
    w.mid_off   = (uint16_t)((rnd[0] << 8 | rnd[1]) % MID_SPAN);
    w.open      = true;
    w.opened_ms = now_ms;
    w.window_ms = window_ms < PAIR_WINDOW_MS ? window_ms : PAIR_WINDOW_MS;
    stats.windows++;
    return true;
}

void pair_close(void) {
    ccm_clear_key(&w.key);
    mbedtls_platform_zeroize(w.net_key, sizeof w.net_key);
    mbedtls_platform_zeroize(w.seed, sizeof w.seed);
    w.open    = false;
    w.engaged = false;
    w.armed   = false;
}

/* The exchange is over (paired, failed or idle): no d/pair is due any more
 * until a joiner shows up again. */
static void end_exchange(void) {
    w.engaged = false;
    w.armed   = false;
}

/* An exchange with the joiner starts (true), or the one going on made
 * progress. */
static bool progress(uint32_t now_ms) {
    if (!w.engaged) {
        w.engaged = true;
        w.exchange++;
        stats.exchanges++;
        w.progress_ms = now_ms;
        w.ex_beacons  = 0;
        w.ex_ra_pairs = 0;
        w.ex_dpairs   = 0;
        w.ra_skip     = false;
        return true;
    }
    if ((int32_t)(now_ms - w.progress_ms) > 0) {
        w.progress_ms = now_ms;
    }
    return false;
}

bool pair_active(uint32_t now_ms) {
    if (w.open && (uint32_t)(now_ms - w.opened_ms) >= w.window_ms) {
        pair_close();
    }
    /* Signed: a caller's clock read a little before the last progress (the
     * radio task reads it once per loop pass) is not 49 days later. */
    if (w.engaged && w.in_flight) {
        if ((int32_t)(now_ms - w.progress_ms) > 0) {
            w.progress_ms = now_ms; /* a d/pair in flight: its time does not count */
        }
    } else if (w.engaged && (int32_t)(now_ms - w.progress_ms) >= (int32_t)PAIR_EXCHANGE_IDLE_MS) {
        stats.ex_idle++;
        end_exchange();
    }
    return w.open;
}

uint32_t pair_left_ms(uint32_t now_ms) {
    return pair_active(now_ms) ? w.window_ms - (uint32_t)(now_ms - w.opened_ms) : 0u;
}

bool pair_engaged(uint32_t now_ms) {
    return pair_active(now_ms) && w.engaged;
}

const struct ccm_key *pair_key(void) {
    return &w.key;
}

bool pair_net_key(uint8_t out[CCM_KEY_LEN]) {
    if (!w.open) {
        return false;
    }
    memcpy(out, w.net_key, CCM_KEY_LEN);
    return true;
}

bool pair_is_joiner(const uint8_t wire[MAC_EUI_LEN]) {
    return w.open && w.have_joiner && memcmp(wire, w.joiner, MAC_EUI_LEN) == 0;
}

bool pair_joiner(uint8_t wire[MAC_EUI_LEN]) {
    if (w.have_joiner) {
        memcpy(wire, w.joiner, MAC_EUI_LEN);
    }
    return w.have_joiner;
}

/* d/pair becomes due at `at`, unless one of this exchange is in flight,
 * the exchange sent all of its own, or one is due sooner already. One of
 * an earlier exchange still in flight (its 2.04 came before the
 * coordinator's final report) does not stop the arming: pair_dpair_due()
 * waits for it to end, then this exchange's goes. */
static void arm(uint32_t at) {
    if ((w.in_flight && w.flight_ex == w.exchange) || w.ex_dpairs >= PAIR_EX_DPAIR_MAX) {
        return;
    }
    if (!w.armed || (int32_t)(at - w.due_ms) < 0) {
        w.due_ms = at;
        w.armed  = true;
    }
}

/* --- Enhanced Beacon -------------------------------------------------------- */
static enum pair_req check_request(const uint8_t *req, size_t len, bool room, uint32_t now_ms) {
    static const uint8_t bcast[4] = {0xFF, 0xFF, 0xFF, 0xFF};
    if (!pair_active(now_ms)) {
        return PAIR_REQ_CLOSED;
    }
    if (!req || len != PAIR_REQUEST_LEN || mac_classify(req, len) != MAC_BEACON_REQUEST
        || memcmp(req + 3, bcast, sizeof bcast) != 0 || req[15] != SEC_CTRL
        || !node_address(req + 7)) {
        return PAIR_REQ_MALFORMED;
    }
    /* The address first: nothing from a device that is not answered now
     * is decrypted. */
    bool same = w.have_joiner && memcmp(req + 7, w.joiner, MAC_EUI_LEN) == 0;
    if (w.named && !same) {
        return PAIR_REQ_NOT_TARGET;
    }
    if (w.engaged && !same) {
        return PAIR_REQ_BUSY;
    }
    uint8_t body[REQ_BODY_LEN + MAC_FCS_LEN];
    size_t  n = 0;
    bool ok = mac_open(&w.key, req, len, body, sizeof body, &n) == MAC_OPEN_OK && n == REQ_BODY_LEN;
    uint8_t cmd = body[4];
    mbedtls_platform_zeroize(body, sizeof body);
    if (!ok) {
        return PAIR_REQ_MIC;
    }
    if (cmd != MAC_CMD_BEACON_REQ) {
        return PAIR_REQ_NOT_BEACON_REQ;
    }
    if (!room) {
        return PAIR_REQ_FULL;
    }
    if (w.engaged && w.ex_beacons >= PAIR_EX_BEACONS_MAX) {
        return PAIR_REQ_LIMIT;
    }
    return PAIR_REQ_OK;
}

enum pair_req pair_check_request(const uint8_t *req, size_t len, bool room, uint32_t now_ms) {
    enum pair_req r = check_request(req, len, room, now_ms);
    stats.req[r]++;
    return r;
}

size_t pair_build_beacon(uint8_t       out[PAIR_BEACON_LEN],
                         uint16_t      pan,
                         uint8_t       seq,
                         const uint8_t dst[MAC_EUI_LEN],
                         const uint8_t own[MAC_EUI_LEN],
                         uint32_t      counter) {
    if (!w.open || !mac_pan_usable(pan)) {
        return 0;
    }
    uint8_t hdr[MAC_HDR_LEN] = {0x18, 0xEC, seq, (uint8_t)pan, (uint8_t)(pan >> 8)};
    memcpy(hdr + 5, dst, MAC_EUI_LEN);
    memcpy(hdr + 13, own, 3);
    uint8_t body[10];
    memcpy(body, own + 3, 5);
    body[5]  = SEC_CTRL;
    body[6]  = (uint8_t)counter;
    body[7]  = (uint8_t)(counter >> 8);
    body[8]  = (uint8_t)(counter >> 16);
    body[9]  = (uint8_t)(counter >> 24);
    size_t n = mac_seal(&w.key, hdr, body, sizeof body, out, PAIR_BEACON_LEN);
    return n == PAIR_BEACON_LEN ? n : 0;
}

bool pair_beacon_sent(const uint8_t dst[MAC_EUI_LEN], uint32_t now_ms) {
    if (!pair_active(now_ms) || !node_address(dst)) {
        return false;
    }
    bool same = w.have_joiner && memcmp(dst, w.joiner, MAC_EUI_LEN) == 0;
    if ((w.named || w.engaged) && !same) {
        return false; /* never: pair_check_request() refused its request */
    }
    memcpy(w.joiner, dst, MAC_EUI_LEN);
    w.have_joiner = true;
    bool started  = progress(now_ms);
    w.ex_beacons++;
    arm(now_ms + PAIR_DPAIR_FALLBACK_MS);
    return started;
}

/* --- The joiner's other frames ---------------------------------------------- */
bool pair_note_joiner(uint32_t now_ms) {
    if (!pair_active(now_ms) || !w.have_joiner) {
        return false;
    }
    stats.joiner_frames++;
    bool started = progress(now_ms);
    arm(now_ms + PAIR_DPAIR_DELAY_MS);
    return started;
}

/* No pair at the window's opening (#75, C6 of docs/polite-access-plan.md):
 * the joiner's solicitation asks for one (freedo docs/PROTOCOL.md:875-876:
 * within 1.4 s), or the d/pair does (pair_dpair_wants_ra(), #88). Stock
 * sends one before any joiner frame (:872-873); without a joiner it is 2 s
 * of airtime for nobody. */
bool pair_ra_pair_wanted(uint32_t now_ms) {
    return pair_active(now_ms) && w.engaged && w.ex_ra_pairs < PAIR_EX_RA_PAIRS_MAX;
}

bool pair_take_ra_pair(uint32_t now_ms) {
    if (!pair_ra_pair_wanted(now_ms)) {
        return false;
    }
    w.ex_ra_pairs++;
    stats.ra_pairs++;
    return true;
}

/* d/pair is due, and this exchange has sent neither an advertisement pair
 * nor a d/pair (#88): the joiner sent no Router Solicitation, so it does
 * not know our link-layer address yet. */
bool pair_dpair_wants_ra(uint32_t now_ms) {
    return pair_active(now_ms) && w.engaged && w.armed && !w.ra_skip && w.ex_dpairs == 0
           && w.ex_ra_pairs == 0 && !(w.in_flight && w.flight_ex == w.exchange)
           && (int32_t)(now_ms - w.due_ms) >= 0;
}

void pair_dpair_skip_ra(void) {
    w.ra_skip = true;
}

/* --- d/pair ------------------------------------------------------------------- */
size_t pair_build_coap(uint8_t      *out,
                       size_t        cap,
                       uint16_t      mid,
                       const uint8_t session[PAIR_SESSION_LEN],
                       const uint8_t key[CCM_KEY_LEN]) {
    if (cap < PAIR_COAP_LEN) {
        return 0;
    }
    uint8_t *p = out;
    *p++       = 0x40; /* version 1, CON, no token */
    *p++       = 0x02; /* POST */
    *p++       = (uint8_t)(mid >> 8);
    *p++       = (uint8_t)mid;
    *p++       = 0xB1; /* Uri-Path (11) "d" */
    *p++       = 'd';
    *p++       = 0x04; /* Uri-Path "pair" */
    memcpy(p, "pair", 4);
    p += 4;
    *p++ = 0x11; /* Content-Format (12): 42 */
    *p++ = 42;
    /* Option 2048: delta 2036 = 269 + 0x06e7 (nibble 14), length 8. */
    *p++ = 0xE8;
    *p++ = (uint8_t)((COAP_SESSION_OPTION - 12u - 269u) >> 8);
    *p++ = (uint8_t)(COAP_SESSION_OPTION - 12u - 269u);
    memcpy(p, session, PAIR_SESSION_LEN);
    p += PAIR_SESSION_LEN;
    *p++ = 0xFF;
    *p++ = 0x12; /* tag: network key in the clear (freedo tado/build_resources.go:453-456) */
    *p++ = CCM_KEY_LEN;
    memcpy(p, key, CCM_KEY_LEN);
    p += CCM_KEY_LEN;
    return (size_t)(p - out);
}

/* Session value of the window's datagram n (pair.h, PAIR_RAND_LEN). */
static void session_of(uint32_t n, uint8_t out[PAIR_SESSION_LEN]) {
    static const char tag[] = "tado-bridge d/pair session";
    uint8_t           in[sizeof tag - 1u + PAIR_SEED_LEN + 4u], h[32];
    memcpy(in, tag, sizeof tag - 1u);
    memcpy(in + sizeof tag - 1u, w.seed, PAIR_SEED_LEN);
    for (unsigned i = 0; i < 4u; i++) {
        in[sizeof tag - 1u + PAIR_SEED_LEN + i] = (uint8_t)(n >> (8u * i));
    }
    (void)mbedtls_sha256(in, sizeof in, h, 0);
    memcpy(out, h, PAIR_SESSION_LEN);
    mbedtls_platform_zeroize(in, sizeof in);
    mbedtls_platform_zeroize(h, sizeof h);
}

size_t pair_dpair_due(uint8_t *coap, size_t cap, uint32_t now_ms) {
    if (!pair_active(now_ms) || !w.engaged || !w.armed || w.in_flight
        || w.ex_dpairs >= PAIR_EX_DPAIR_MAX || (int32_t)(now_ms - w.due_ms) < 0) {
        return 0;
    }
    uint16_t mid = (uint16_t)(MID_FIRST + (w.mid_off + w.dpair_n) % MID_SPAN);
    uint8_t  session[PAIR_SESSION_LEN];
    session_of(w.dpair_n, session);
    size_t n = pair_build_coap(coap, cap, mid, session, w.net_key);
    if (n) {
        unsigned i      = w.dpair_n % PAIR_DPAIR_LOG;
        w.log[i].used   = true;
        w.log[i].paired = false;
        w.log[i].mid    = mid;
        w.log[i].ex     = w.exchange;
        memcpy(w.log[i].dst, w.joiner, MAC_EUI_LEN);
        memcpy(w.flight_dst, w.joiner, MAC_EUI_LEN);
        w.flight_ex   = w.exchange;
        w.armed       = false;
        w.in_flight   = true;
        w.progress_ms = now_ms;
        w.dpair_n++;
        w.ex_dpairs++;
    }
    return n;
}

void pair_dpair_sent(void) {
    stats.dpair_sent++;
}

void pair_dpair_done(const uint8_t dst[MAC_EUI_LEN], bool delivered) {
    if (!w.in_flight || memcmp(dst, w.flight_dst, MAC_EUI_LEN) != 0) {
        return;
    }
    w.in_flight = false;
    if (delivered) {
        stats.dpair_delivered++;
        return;
    }
    stats.dpair_failed++;
    if (w.engaged && w.flight_ex == w.exchange && w.ex_dpairs >= PAIR_EX_DPAIR_MAX) {
        stats.ex_failed++; /* nothing left to send the key with */
        end_exchange();
    }
}

enum pair_reply pair_reply(const uint8_t src[MAC_EUI_LEN], const uint8_t *coap, size_t len) {
    if (len < 4u || (coap[0] >> 6) != 1u || ((coap[0] >> 4) & 3u) != COAP_ACK) {
        return PAIR_REPLY_NONE;
    }
    uint16_t mid = (uint16_t)(coap[2] << 8 | coap[3]);
    unsigned i   = 0;
    while (
        i < PAIR_DPAIR_LOG
        && !(w.log[i].used && w.log[i].mid == mid && memcmp(w.log[i].dst, src, MAC_EUI_LEN) == 0)) {
        i++;
    }
    if (i == PAIR_DPAIR_LOG) {
        return PAIR_REPLY_NONE; /* an answer to the server's own request */
    }
    /* The answer to a d/pair of the exchange going on ends it; a late one,
     * to an earlier exchange's d/pair (this device's or another's),
     * changes nothing but the count. */
    bool current = w.open && w.engaged && w.log[i].ex == w.exchange;
    if (coap[1] != COAP_CHANGED) {
        if (current) {
            stats.ex_failed++;
            end_exchange();
        }
        return PAIR_REPLY_OTHER;
    }
    /* Counted once per exchange, also when it comes after the window. */
    bool counted = false;
    for (unsigned j = 0; j < PAIR_DPAIR_LOG; j++) {
        counted |= w.log[j].used && w.log[j].ex == w.log[i].ex && w.log[j].paired;
    }
    w.log[i].paired = true;
    if (!counted) {
        stats.paired++;
    }
    if (current) {
        end_exchange(); /* the window stays open (owner spec 2026-11-17) */
    }
    return PAIR_REPLY_PAIRED;
}

const struct pair_stats *pair_stats(void) {
    return &stats;
}
