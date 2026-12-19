/* Host tests for src/link.c (#17): nothing happens without a key, uplinks
 * reach the queue for the net task, downlinks reach the coordinator, the
 * uplink queue fills without overflowing, Router Advertisements. */
#include "link.h"

#include "airtime.h"
#include "csl.h"
#include "drv_model.h"
#include "extui.h"
#include "icmp6.h"
#include "lowpan.h"
#include "pair.h"
#include "pair_found.h"
#include "relay.h"
#include "txgate.h"
#include "zone.h"

#include "test.h"
#include "vectors_freedo.h"

static struct ccm_key key;
static const uint8_t  own[8] = {0x10, 0x20, 0x30, 0x40, 0x50, 0xC5, 0x1B, 0x00};
static const uint8_t  dev[8] = {0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xC5, 0x1B, 0x00};

/* --- The device list (#61, src/devlist.h): what link.c hands it --------------- */
static unsigned dl_calls;
static uint8_t  dl_ipv6[16];
static bool     dl_paired;

/* Every paired device, in order, for several joiners in one window (#62). */
static uint8_t  dl_paired_log[8][16];
static unsigned dl_n_paired;
/* devlist_room(): false makes the list full for every device (#62). */
static bool     dl_room = true;
static unsigned dl_room_calls;

void devlist_heard(const uint8_t ipv6[16], bool paired) {
    dl_calls++;
    memcpy(dl_ipv6, ipv6, 16);
    dl_paired = paired;
    if (paired && dl_n_paired < 8) {
        memcpy(dl_paired_log[dl_n_paired++], ipv6, 16);
    }
}

bool devlist_room(const uint8_t ipv6[16]) {
    (void)ipv6;
    dl_room_calls++;
    return dl_room;
}

/* devlist_take() (#62 review L3): every joiner a d/pair is sent to, in
 * order; false: the list has filled since its beacon. */
static bool     dl_take = true;
static uint8_t  dl_take_log[8][16];
static unsigned dl_take_calls;

bool devlist_take(const uint8_t ipv6[16]) {
    if (dl_take_calls < 8) {
        memcpy(dl_take_log[dl_take_calls], ipv6, 16);
    }
    dl_take_calls++;
    return dl_take;
}

/* --- Airtime of the last hour (src/link.h port), for the z/extui gate ---------- */
/* What link_poll() sees (the z/extui requests' gate) and, unless
 * sim_airtime_rx_us is set (not -1), what a frame's handling sees (the
 * zone relay's gate, #65 review L4). */
static uint32_t sim_airtime_us;
static int64_t  sim_airtime_rx_us = -1;
static bool     in_poll;
uint32_t        link_port_airtime_used_us(void) {
    return in_poll || sim_airtime_rx_us < 0 ? sim_airtime_us : (uint32_t)sim_airtime_rx_us;
}

/* --- CSL port: counts what would go on the air ------------------------------- */
static uint64_t now_us = 1000000;
static unsigned n_wake, n_data, n_bcast;
static uint8_t  last_bcast[MAC_FRAME_MAX];
static size_t   last_bcast_len;
static uint8_t  last_data[MAC_FRAME_MAX];
static size_t   last_data_len;
/* Every broadcast, for the pairing window's advertisement pairs. */
static uint8_t  bcast_log[64][MAC_FRAME_MAX];
static size_t   bcast_log_len[64];
static unsigned n_bcast_log;
/* The test channel, as the driver's registers would give it. */
static const struct txgate_radio radio = {0x21, 0x32, 0x76, TXGATE_TEST_CHANNEL, 0x22, 0xF8, 0};
/* The PAN the driver's gate holds: the one given to link_set_key() (#43). */
static uint16_t sim_pan = MAC_PAN_TADO;

uint64_t csl_port_now(void) {
    return now_us;
}
uint32_t csl_port_random(void) {
    return 1;
}
bool csl_port_seq_seed(uint8_t *seed) {
    *seed = 1;
    return true;
}
/* The coordinator's view of the hour's airtime (src/csl.h "Airtime
 * admission"), apart from the link's gates above so that those tests do
 * not hold the coordinator back. */
static uint32_t sim_csl_airtime_us;
uint32_t        csl_port_airtime_used_us(void) {
    return sim_csl_airtime_us;
}
void csl_port_listen_begin(void) {}
bool csl_port_listen_busy(void) {
    return false;
}
bool csl_port_send_cca_busy(void) {
    return false;
}
/* The driver's rules for frames of ours (tests/host/drv_model.h, #90):
 * Toff from the last frame's charged end, as csl_port_tx_free_at() of
 * src/radio_csl.c gives it (a PSA build only asks), and the Toff and Ton
 * refusals, which none of these tests should meet. Test Toff itself:
 * tests/host/test_csl.c. */
static struct drv_model drv;
uint64_t                csl_port_tx_free_at(void) {
#if !RADIO_PSA
    CHECK(!"csl_port_tx_free_at() in a 1 % build");
#endif
    return drv_free_at(&drv, now_us);
}
#if RADIO_PSA && RADIO_FP_COALESCE
/* The Frame Pending follow-up's Toff (src/csl.h csl_port_fp_free_at(),
 * built by default since 2026-12-19, #76): this model does not track the
 * dialogue (drv_task_frame() is not called here), so a follow-up waits out
 * Toff as every other frame. The dialogue reading itself: test_csl.c,
 * test_radio_csl.c, test_cc110l.c. */
uint64_t csl_port_fp_free_at(const uint8_t dst[MAC_EUI_LEN], size_t len, uint64_t start_us) {
    (void)dst;
    (void)len;
    (void)start_us;
    return drv_free_at(&drv, now_us);
}
#endif
/* Data frames, for the z/extui requests (#65 step 2), and the Enhanced ACK
 * of the device auto_ack names (none: nobody answers, as before). */
static uint8_t        data_log[16][MAC_FRAME_MAX];
static size_t         data_log_len[16];
static unsigned       n_data_log;
static const uint8_t *auto_ack;
static uint8_t        ack_frame[MAC_ACK_LEN];
static bool           ack_due;
/* Every report, for the trains of d/pair (#42). */
static struct csl_report rep_log[256];
static enum txkind       rep_kind[256]; /* its kind when it was reported (S2-2) */
static unsigned          n_rep;

void csl_port_report(const struct csl_report *r) {
    if (n_rep < 256) {
        rep_kind[n_rep] = link_tx_kind(r->id);
        rep_log[n_rep++] = *r;
    }
    link_on_report(r);
}
bool csl_port_send(const uint8_t *frame, size_t len, unsigned flags) {
    /* The same rules the driver applies. */
    CHECK_EQ(txgate_check_frame(&radio, own, sim_pan, frame, len, NULL, flags), TXGATE_OK);
    bool     cont  = false;
    uint32_t extra = 0;
    enum drv_result rule = drv_check(&drv, now_us, len, &cont, &extra);
    CHECK_EQ(rule, DRV_OK);
    if (rule != DRV_OK) {
        return false;
    }
    drv_task_sent(&drv, now_us, len, cont);
    now_us += 4000;
    switch (mac_classify(frame, len)) {
        case MAC_WAKEUP:
            n_wake++;
            break;
        case MAC_BROADCAST:
            n_bcast++;
            memcpy(last_bcast, frame, len);
            last_bcast_len = len;
            if (n_bcast_log < 64) {
                memcpy(bcast_log[n_bcast_log], frame, len);
                bcast_log_len[n_bcast_log++] = len;
            }
            break;
        default:
            n_data++;
            memcpy(last_data, frame, len);
            last_data_len = len;
            if (n_data_log < 16) {
                memcpy(data_log[n_data_log], frame, len);
                data_log_len[n_data_log++] = len;
            }
            if (auto_ack && memcmp(frame + 3, auto_ack, 8) == 0) {
                /* The device's Enhanced ACK, taken after this pass. */
                mac_build_enh_ack(ack_frame, frame[2], own, auto_ack, 0);
                ack_due = true;
            }
            break;
    }
    return true;
}

static void run_ms(uint32_t *now_ms, uint32_t ms) {
    for (uint32_t t = 0; t < ms; t++) {
        (*now_ms)++;
        now_us += 1000;
        in_poll = true;
        link_poll(*now_ms, 12345);
        in_poll = false;
        while (csl_step() == 0) {
        }
        if (ack_due) {
            ack_due = false;
            now_us += 1000;
            CHECK_EQ(link_on_frame(ack_frame, sizeof ack_frame, true, now_us, *now_ms),
                     LINK_RX_ACK_TAKEN);
        }
    }
}

static size_t
uplink_frame(uint8_t *f, uint8_t seq, const uint8_t *to, const uint8_t *coap, size_t n) {
    uint8_t dg[LOWPAN_FRAME_MAX];
    size_t  dl = lowpan_build_udp_ll(dg, sizeof dg, dev, to, 40001, 5683, coap, n);
    return mac_build_data(&key, f, MAC_FRAME_MAX, false, seq, to, dev, seq, dg, dl);
}

static size_t downlink_msg(uint8_t *msg, const uint8_t *coap, size_t n) {
    uint8_t ip[16];
    relay_ipv6_from_wire(dev, ip);
    relay_frame_header(msg, ip, 5683, n);
    msg[1] = (uint8_t)RELAY_DIR_DOWN;
    memcpy(msg + RELAY_HDR_LEN, coap, n);
    return RELAY_HDR_LEN + n;
}

/* --- Pairing (#19) ------------------------------------------------------------- */
static const uint8_t  joiner[8]   = {0x0b, 0xb1, 0xce, 0xfa, 0x07, 0xc5, 0x1b, 0x00};
static const uint8_t  stranger[8] = {0x0b, 0xb1, 0xce, 0xfa, 0x08, 0xc5, 0x1b, 0x00};
static struct ccm_key pk; /* the pairing key */

static size_t beacon_request(uint8_t *f, const uint8_t src[8], uint8_t seq) {
    uint8_t hdr[16] = {0x0b, 0xe8, seq, 0xff, 0xff, 0xff, 0xff};
    memcpy(hdr + 7, src, 8);
    hdr[15]         = 0x04;
    uint8_t body[5] = {seq, 0, 0, 0, 0x07};
    return mac_seal(&pk, hdr, body, sizeof body, f, MAC_FRAME_MAX);
}

static size_t frame_from(uint8_t              *f,
                         const uint8_t        *src,
                         const struct ccm_key *k,
                         uint8_t               seq,
                         const uint8_t        *coap,
                         size_t                n) {
    uint8_t dg[LOWPAN_FRAME_MAX];
    size_t  dl = lowpan_build_udp_ll(dg, sizeof dg, src, own, 5683, 5683, coap, n);
    return mac_build_data(k, f, MAC_FRAME_MAX, false, seq, own, src, seq, dg, dl);
}

/* A Beacon Request of dev answered and its beacon on the air: an exchange
 * with dev starts (or goes on). */
static void beacon_to(const uint8_t *dev_wire, uint8_t seq, uint32_t now_ms) {
    uint8_t        f[MAC_FRAME_MAX];
    size_t         n = beacon_request(f, dev_wire, seq), bl = 0;
    const uint8_t *ans;
    CHECK_EQ(link_on_frame(f, n, true, now_us, now_ms), LINK_RX_BEACON_ANSWER);
    const uint8_t *b = link_beacon(&bl, &ans);
    CHECK(b != NULL);
    if (b) {
        CHECK_MEM(b + 5, dev_wire, 8);
    }
    link_beacon_done(true, now_ms);
}

static unsigned count_pending_bcasts(unsigned from) {
    unsigned n = 0;
    for (unsigned i = from; i < n_bcast_log; i++) {
        n += bcast_log[i][0] == 0x59;
    }
    return n;
}

static unsigned reports_of(uint16_t id, unsigned from, struct csl_report *out, unsigned max);

static void test_pairing(uint32_t *now_ms) {
    static uint8_t       f[MAC_FRAME_MAX], out[RELAY_MSG_MAX], body[MAC_FRAME_MAX];
    static const uint8_t rs[] = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    uint8_t              rnd[PAIR_RAND_LEN];
    for (unsigned i = 0; i < sizeof rnd; i++) {
        rnd[i] = (uint8_t)(i * 7u);
    }
    ccm_set_key(&pk, pair_static_key);
    /* A network whose record holds another PAN than tado's (#43): the
     * beacon and every wake-up frame carry it (the simulated gate checks
     * each frame against it). */
    sim_pan = 0x4E43u;

    /* No key, no window; never one named for ourselves. */
    link_init(own);
    CHECK(!link_pair_open(NULL, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
    link_set_key(sim_pan, v_key.p, 2000, UINT32_MAX);
    CHECK(!link_pair_open(own, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
    CHECK(!link_pair_active(*now_ms));

    /* No window: a Beacon Request gets nothing. */
    size_t         n = beacon_request(f, joiner, 0x7b), bl = 0;
    const uint8_t *ans;
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_REQ);
    CHECK(link_beacon(&bl, &ans) == NULL);

    /* The window opens, for any device (#62: no device named); no
     * advertisement pair goes until a joiner asks (#75). */
    CHECK(link_pair_open(NULL, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
    CHECK(link_pair_active(*now_ms));
    n_bcast_log = 0;
    run_ms(now_ms, 3000);
    CHECK_EQ(n_bcast_log, 0);
    CHECK_EQ(link_stats()->ra_pairs_queued, 0);
    size_t  b0 = 0, b1 = 0;
    uint8_t body1[MAC_FRAME_MAX];

    /* Any device's request is answered (#62): a stranger's too, here with
     * a beacon that is not sent (busy channel), which starts nothing. With
     * the device list full (#62), it gets no beacon at all; the check is
     * asked once per request. A request with a bad CRC: nothing. */
    n = beacon_request(f, stranger, 1);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_ANSWER);
    CHECK(link_beacon(&bl, &ans) != NULL);
    link_beacon_done(false, *now_ms);
    CHECK(!link_pair_engaged(*now_ms));
    CHECK(link_beacon(&bl, &ans) == NULL);
    dl_room            = false;
    unsigned room_asks = dl_room_calls;
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_REQ);
    CHECK(link_beacon(&bl, &ans) == NULL);
    CHECK_EQ(dl_room_calls, room_asks + 1u);
    CHECK_EQ(pair_stats()->req[PAIR_REQ_FULL], 1);
    dl_room = true;
    CHECK_EQ(link_on_frame(f, n, false, now_us, *now_ms), LINK_RX_BAD_CRC);
    /* No beacon once the hour's airtime with it would pass the pairing
     * threshold (row 46); nothing taken (seq, counter), counted. At the
     * threshold, as before. */
    uint32_t ctr = link_counter(), no_air = link_stats()->beacons_airtime;
    sim_airtime_us = AIRTIME_ADMIT_HIGH_US - AIRTIME_FRAME_US(PAIR_BEACON_LEN) + 1u;
    n              = beacon_request(f, stranger, 2);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_REQ);
    CHECK(link_beacon(&bl, &ans) == NULL);
    CHECK_EQ(link_stats()->beacons_airtime, no_air + 1u);
    CHECK_EQ(link_counter(), ctr);
    sim_airtime_us = AIRTIME_ADMIT_HIGH_US - AIRTIME_FRAME_US(PAIR_BEACON_LEN);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_ANSWER);
    link_beacon_done(false, *now_ms);
    CHECK_EQ(link_stats()->beacons_airtime, no_air + 1u);
    sim_airtime_us = 0;
    /* The joiner's: a beacon, with the bridge's next seq and counter, that
     * the transmit gate passes only as a pairing frame answering that
     * request. */
    ctr = link_counter();
    n            = beacon_request(f, joiner, 0x7b);
    CHECK_EQ(link_on_frame(f, n, false, now_us, *now_ms), LINK_RX_BAD_CRC);
    CHECK(link_beacon(&bl, &ans) == NULL);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_ANSWER);
    const uint8_t *b = link_beacon(&bl, &ans);
    CHECK(b != NULL);
    CHECK_EQ(bl, PAIR_BEACON_LEN);
    if (b) {
        CHECK_EQ(txgate_check_frame(&radio, own, sim_pan, b, bl, ans, TXGATE_PAIRING), TXGATE_OK);
        CHECK(txgate_check_frame(&radio, own, sim_pan, b, bl, ans, 0) != TXGATE_OK);
        CHECK(txgate_check_frame(&radio, own, sim_pan, b, bl, NULL, TXGATE_PAIRING) != TXGATE_OK);
        CHECK_EQ(b[3] | b[4] << 8, sim_pan);
        CHECK(txgate_check_frame(&radio, own, MAC_PAN_TADO, b, bl, ans, TXGATE_PAIRING)
              == TXGATE_BAD_PAN);
        CHECK_MEM(b + 5, joiner, 8);
        CHECK_MEM(b + 13, own, 3);
        size_t k = 0;
        CHECK_EQ(mac_open(&pk, b, bl, body, sizeof body, &k), MAC_OPEN_OK);
        CHECK_EQ(k, 10);
        CHECK_MEM(body, own + 3, 5);
        CHECK_EQ(body[5], 0x04);
        CHECK_EQ(body[6] | body[7] << 8 | body[8] << 16 | (uint32_t)body[9] << 24, ctr);
    }
    CHECK_EQ(link_counter(), ctr + 1u);
    CHECK(!link_pair_engaged(*now_ms)); /* not before the beacon is on the air */
    link_beacon_done(true, *now_ms);
    CHECK(link_beacon(&bl, &ans) == NULL);
    CHECK_EQ(link_stats()->beacons_sent, 1);
    CHECK(link_pair_engaged(*now_ms)); /* the exchange with the joiner */
    /* Meanwhile the stranger is not answered: one exchange at a time. */
    n = beacon_request(f, stranger, 2);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_REQ);
    CHECK(link_beacon(&bl, &ans) == NULL);

    /* The joiner's Router Solicitation under the pairing key; a stranger's
     * is not even tried under it. Neither goes to the server. */
    n = mac_build_broadcast(&pk, f, sizeof f, false, 8, stranger, 17, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_MIC_FAIL);
    n = mac_build_broadcast(&pk, f, sizeof f, false, 8, joiner, 17, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
    CHECK_EQ(link_uplink_peek(out, sizeof out), 0);

    /* Its advertisement pair a second later: 59 e8 under the network key,
     * then 49 e8 under the pairing key; d/pair, a few seconds after the
     * solicitation and once the pair has gone: a Data frame to the target
     * under the pairing key carrying the network key as tag 0x12. */
    n_data      = 0;
    n_bcast_log = 0;
    run_ms(now_ms, PAIR_DPAIR_DELAY_MS + 2000);
    CHECK_EQ(n_bcast_log, 2);
    CHECK_EQ(bcast_log[0][0], 0x59);
    CHECK_EQ(bcast_log[1][0], 0x49);
    CHECK_EQ(mac_open(&key, bcast_log[0], bcast_log_len[0], body, sizeof body, &b0), MAC_OPEN_OK);
    CHECK_EQ(mac_open(&pk, bcast_log[1], bcast_log_len[1], body1, sizeof body1, &b1), MAC_OPEN_OK);
    CHECK_EQ(b0, 2 + LOWPAN_RA_LEN);
    CHECK_EQ(b1, b0);
    CHECK_MEM(body + 2, body1 + 2, LOWPAN_RA_LEN);
    CHECK_EQ(link_stats()->ra_pairs_queued, 1);
    CHECK(n_data >= 1);
    CHECK_EQ(link_stats()->dpair_queued, 1);
    struct mac_data d;
    CHECK_EQ(mac_open_data(&key, last_data, last_data_len, body, sizeof body, &d), MAC_OPEN_MIC);
    CHECK_EQ(mac_open_data(&pk, last_data, last_data_len, body, sizeof body, &d), MAC_OPEN_OK);
    CHECK_MEM(d.dst, joiner, 8);
    struct lowpan_udp u;
    uint16_t          mid = 0;
    CHECK(lowpan_parse_udp(d.dgram, d.dgram_len, &u));
    CHECK_EQ(u.sport, 5683);
    CHECK_EQ(u.dport, 5683);
    CHECK_EQ(u.payload_len, PAIR_COAP_LEN);
    if (u.payload_len == PAIR_COAP_LEN) {
        CHECK_EQ(u.payload[0], 0x40);
        CHECK_EQ(u.payload[1], 0x02);
        CHECK_EQ(u.payload[25], 0x12);
        CHECK_EQ(u.payload[26], 0x10);
        CHECK_MEM(u.payload + 27, v_key.p, 16);
        mid = (uint16_t)(u.payload[2] << 8 | u.payload[3]);
    }
    /* Nobody answers in this port: its attempts end, and the target's next
     * frame under the pairing key brings another one. */
    run_ms(now_ms, 12000);
    CHECK_EQ(pair_stats()->dpair_failed, 1);
    n = mac_build_broadcast(&pk, f, sizeof f, false, 9, joiner, 18, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
    run_ms(now_ms, PAIR_DPAIR_DELAY_MS + 2000);
    CHECK_EQ(link_stats()->dpair_queued, 2);

    /* The target's 2.04 under the network key: paired, the exchange is
     * over, the answer is not relayed, and the window stays open (owner
     * spec 2026-11-17). */
    uint8_t reply[4] = {0x60, 0x44, (uint8_t)(mid >> 8), (uint8_t)mid};
    n                = frame_from(f, joiner, &key, 0x31, reply, sizeof reply);
    struct pair_found_report found;
    CHECK(!pair_found_peek(&found));
    unsigned calls = dl_calls;
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRED);
    CHECK(link_pair_active(*now_ms));
    CHECK(!link_pair_engaged(*now_ms));
    CHECK(pair_key()->set);
    CHECK_EQ(link_uplink_peek(out, sizeof out), 0);
    /* Its report for the server (#41): the address its uplinks carry, the
     * one the server keys it by (fe80:: plus its interface identifier),
     * and the network key the window handed it, as stock reports it (#59). */
    uint8_t want[16];
    relay_ipv6_from_wire(joiner, want);
    /* ... and it goes to the device list, as paired (#61). */
    CHECK_EQ(dl_calls, calls + 1u);
    CHECK(dl_paired);
    CHECK_MEM(dl_ipv6, want, 16);
    CHECK(pair_found_peek(&found));
    CHECK_MEM(found.ipv6, want, 16);
    CHECK(found.has_key);
    CHECK_MEM(found.key, v_key.p, 16);
    pair_found_pop();
    CHECK(!pair_found_peek(&found));
    /* From then on the device is one of the network's: to the server. */
    static const uint8_t token_req[] = {0x40, 0x02, 0x12, 0x99, 0xB4, 'a', 'u', 't', 'h'};
    n = frame_from(f, joiner, &key, 0x32, token_req, sizeof token_req);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_FORWARDED);
    CHECK(link_uplink_peek(out, sizeof out) > RELAY_HDR_LEN);
    CHECK_MEM(out + 3, want, 16); /* the address of its report */
    /* An uplink: to the device list, not paired. */
    CHECK_EQ(dl_calls, calls + 2u);
    CHECK(!dl_paired);
    CHECK_MEM(dl_ipv6, want, 16);
    link_uplink_pop();
    /* It may pair again while the window is open: its Beacon Request is
     * answered; a beacon that is not sent starts no exchange. */
    n = beacon_request(f, joiner, 0x7c);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_ANSWER);
    link_beacon_done(false, *now_ms);
    CHECK(!link_pair_engaged(*now_ms));
    /* Once the window is closed, nothing. */
    link_pair_close();
    n = beacon_request(f, joiner, 0x7d);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_REQ);
    CHECK(link_beacon(&bl, &ans) == NULL);
    run_ms(now_ms, 20000);

    /* A new window: no pair at its opening (#75), then at most
     * PAIR_EX_RA_PAIRS_MAX pairs and PAIR_EX_DPAIR_MAX d/pair datagrams per
     * exchange however often the joiner asks. Once the pairs are used up,
     * its Router Solicitations under the pairing key send nothing at all:
     * no lone advertisement under the network key, which it cannot read
     * (#19 review M2). Nobody answers in this port, so the exchange fails
     * once its last d/pair failed. */
    CHECK(link_pair_open(NULL, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
    unsigned from = n_bcast_log;
    run_ms(now_ms, 3000); /* no pair at the opening (#75) */
    CHECK_EQ(count_pending_bcasts(from), 0);
    uint32_t rs_before = link_stats()->rs_seen, dp_before = pair_stats()->dpair_sent;
    uint32_t exf = pair_stats()->ex_failed, exs = pair_stats()->exchanges;
    beacon_to(joiner, 0x20, *now_ms);
    unsigned rounds = 0;
    while (link_pair_engaged(*now_ms) && rounds < 20) {
        n = mac_build_broadcast(
            &pk, f, sizeof f, false, (uint8_t)(20 + rounds), joiner, 30 + rounds, rs, sizeof rs);
        CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
        run_ms(now_ms, 12000);
        rounds++;
    }
    CHECK(rounds < 20);
    CHECK(link_pair_active(*now_ms));
    CHECK(!pair_ra_pair_wanted(*now_ms));
    CHECK_EQ(count_pending_bcasts(from), PAIR_EX_RA_PAIRS_MAX);
    CHECK_EQ(n_bcast_log - from, 2 * PAIR_EX_RA_PAIRS_MAX); /* the pairs, nothing else */
    CHECK_EQ(link_stats()->rs_seen - rs_before, PAIR_EX_RA_PAIRS_MAX);
    CHECK_EQ(pair_stats()->dpair_sent - dp_before, PAIR_EX_DPAIR_MAX);
    CHECK_EQ(pair_stats()->ex_failed, exf + 1u);
    CHECK_EQ(pair_stats()->exchanges, exs + 1u);
    /* Between exchanges a network device's solicitation is answered as
     * outside a window: one advertisement under the network key. */
    from = n_bcast_log;
    n    = mac_build_broadcast(&key, f, sizeof f, false, 0x50, dev, 0x5000, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    run_ms(now_ms, 3000);
    CHECK_EQ(n_bcast_log - from, 1);
    CHECK_EQ(bcast_log[from][0], 0x49);
    CHECK_EQ(mac_open(&key, bcast_log[from], bcast_log_len[from], body, sizeof body, &b0),
             MAC_OPEN_OK);
    /* The failed joiner's next frame under the pairing key starts a new
     * exchange with limits of its own (#62: the airtime budget, not the
     * window, bounds a device that keeps failing). */
    n = mac_build_broadcast(&pk, f, sizeof f, false, 0x60, joiner, 0x60, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
    CHECK(link_pair_engaged(*now_ms));
    CHECK_EQ(pair_stats()->exchanges, exs + 2u);
    from = n_bcast_log;
    run_ms(now_ms, 12000); /* the 10 s hold-off after the lone advertisement */
    CHECK_EQ(count_pending_bcasts(from), 1);
    run_ms(now_ms, PAIR_WINDOW_MS);
    CHECK(!link_pair_active(*now_ms));
    n = beacon_request(f, joiner, 0x7d);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_REQ);

    /* While the window has a pair left, an advertisement outside pairing
     * that still waits (here held by the counter reservation, as one held
     * for airtime) gives way to the pair (#67, review of 6c58bde: before,
     * the pair waited behind it for up to 104 s): it is dropped, and the
     * pair goes, never alone, its first copy under the network key. */
    static const uint8_t other[] = {0x7B, 0x3B, 58, 0x02, 134, 0, 0, 0, 0, 0, 0, 0};
    unsigned             pairs   = link_stats()->ra_pairs_queued;
    uint32_t             ras     = link_stats()->ra_queued;
    /* One counter left: the beacon's (csl_take_seq_counter()). */
    link_set_key(sim_pan, v_key.p, link_counter(), link_counter() + 1u);
    CHECK(csl_enqueue_broadcast(other, sizeof other, 7, 0, CSL_KEY_NETWORK));
    CHECK(link_pair_open(NULL, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
    beacon_to(joiner, 0x30, *now_ms);
    n = mac_build_broadcast(&pk, f, sizeof f, false, 0x31, joiner, 0x31, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
    from            = n_bcast_log;
    unsigned rep0   = 0;
    n_rep           = 0; /* the log holds 256 */
    run_ms(now_ms, 3000);
    CHECK_EQ(n_bcast_log - from, 0);
    CHECK_EQ(csl_broadcasts_queued(), 2); /* the pair, in place of the other */
    CHECK_EQ(link_stats()->ra_queued, ras + 1u);
    struct csl_report dropped;
    CHECK_EQ(reports_of(7, rep0, &dropped, 1), 1);
    CHECK_EQ(dropped.outcome, CSL_ABANDONED);
    CHECK(dropped.final);
    CHECK_EQ(dropped.air_us, 0);
    link_set_counter_limit(UINT32_MAX);
    run_ms(now_ms, 4000);
    CHECK_EQ(n_bcast_log - from, 2);
    CHECK_EQ(bcast_log[from][0], 0x59);
    CHECK_EQ(bcast_log[from + 1][0], 0x49);
    CHECK_EQ(mac_open(&pk, bcast_log[from + 1], bcast_log_len[from + 1], body, sizeof body, &b0),
             MAC_OPEN_OK);
    CHECK_EQ(link_stats()->ra_pairs_queued, pairs + 1);
    link_pair_close();
    run_ms(now_ms, 4000);

    /* A window closes while its d/pair waits for a retry: the job goes with
     * the window (#67 L3), so it never goes out after it, and never under a
     * new window's pairing key (#19 review L3); the next window opens at
     * once. */
    CHECK(!link_pair_frames_queued());
    CHECK(link_pair_open(NULL, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
    run_ms(now_ms, 1500);
    beacon_to(joiner, 0x39, *now_ms);
    n = mac_build_broadcast(&pk, f, sizeof f, false, 40, joiner, 60, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
    uint32_t dq = link_stats()->dpair_queued, failed = pair_stats()->dpair_failed;
    run_ms(now_ms, PAIR_DPAIR_DELAY_MS + 100);
    CHECK_EQ(link_stats()->dpair_queued, dq + 1);
    CHECK(link_pair_frames_queued()); /* in its retry gap */
    link_pair_close();
    unsigned nd = n_data;
    CHECK(!link_pair_frames_queued());
    CHECK_EQ(pair_stats()->dpair_failed, failed + 1);
    run_ms(now_ms, 3000);
    CHECK_EQ(n_data, nd);
    CHECK(link_pair_open(NULL, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
    link_pair_close();

    /* No pair at the window's opening (#75), nor between exchanges. The
     * periodic advertisement is due 600-900 s after the last one (the
     * solicited one here), so a 120 s window (#62) closes before it; a
     * network device's solicitation between exchanges is answered as
     * outside a window (above). During an exchange the joiner's
     * solicitation gets a pair. */
    n = mac_build_broadcast(&key, f, sizeof f, false, 0x51, dev, 0x5001, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST); /* a device heard */
    run_ms(now_ms, 12000);
    CHECK(link_pair_open(NULL, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
    pairs           = link_stats()->ra_pairs_queued;
    ras             = link_stats()->ra_queued;
    unsigned before = n_bcast;
    run_ms(now_ms, PAIR_WINDOW_MS - 10000u); /* none at the opening, no periodic one */
    CHECK(link_pair_active(*now_ms));
    CHECK(!link_pair_engaged(*now_ms));
    CHECK_EQ(link_stats()->ra_queued, ras);
    CHECK_EQ(link_stats()->ra_pairs_queued, pairs);
    CHECK_EQ(n_bcast - before, 0);
    CHECK(!pair_ra_pair_wanted(*now_ms));
    beacon_to(joiner, 0x40, *now_ms);
    CHECK(pair_ra_pair_wanted(*now_ms));
    n = mac_build_broadcast(&pk, f, sizeof f, false, 41, joiner, 61, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
    CHECK(link_pair_engaged(*now_ms));
    run_ms(now_ms, 3000);
    CHECK_EQ(link_stats()->ra_pairs_queued, pairs + 1u);
    CHECK_EQ(n_bcast - before, 2);
    link_pair_close();
    run_ms(now_ms, 12000);

    /* A new key (a new network) closes a window; the net task's copy for
     * GET d/rfkey (#59) follows it. */
    uint8_t k[16];
    CHECK(link_net_key(k));
    CHECK_MEM(k, v_key.p, 16);
    CHECK(link_pair_open(NULL, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
    link_set_key(sim_pan, v_key2.p, 1, UINT32_MAX);
    CHECK(!link_pair_active(*now_ms));
    CHECK(!pair_key()->set);
    CHECK(link_net_key(k));
    CHECK_MEM(k, v_key2.p, 16);
    CHECK(link_pair_open(NULL, v_key2.p, rnd, *now_ms, PAIR_WINDOW_MS));
    link_clear_key();
    CHECK(!link_pair_active(*now_ms));
    memset(k, 0xee, sizeof k);
    CHECK(!link_net_key(k));
    for (unsigned i = 0; i < sizeof k; i++) {
        CHECK_EQ(k[i], 0); /* no key: zeroed */
    }
    sim_pan = MAC_PAN_TADO;
}

/* d/pair's datagram id in src/link.c (ID_DPAIR). */
#define TEST_ID_DPAIR 0xFFFEu

/* The reports of datagram id from rep_log[from] on: how many, and copies
 * of the first max of them in out. */
static unsigned reports_of(uint16_t id, unsigned from, struct csl_report *out, unsigned max) {
    unsigned k = 0;
    for (unsigned i = from; i < n_rep; i++) {
        if (rep_log[i].id == id) {
            if (k < max) {
                out[k] = rep_log[i];
            }
            k++;
        }
    }
    return k;
}

/* Re-pair of a device the bridge knows (#42): it moves its CSL sample grid,
 * so the anchor of its earlier membership is wrong. The window drops it
 * when an exchange with the target starts (a beacon sent to it, or its
 * first frame under the pairing key), and the first d/pair goes on the full
 * train; a device the window names that does not pair keeps its anchor, as
 * does every other device. Nothing in this port answers, so every train
 * ends without an Enhanced ACK. */
/* Outside pairing, an advertisement still queued (waiting for airtime,
 * here for the counter reservation) serves the next one: solicitations
 * 10 s apart queue no second one behind it (row 46), and once it has gone
 * the next solicitation queues one again. */
static void test_ra_collapse(uint32_t *now_ms) {
    static uint8_t       f[MAC_FRAME_MAX];
    static const uint8_t rs[] = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    link_init(own);
    sim_pan = MAC_PAN_TADO;
    link_set_key(sim_pan, v_key.p, 45000, 45000); /* nothing goes */
    size_t n = mac_build_broadcast(&key, f, sizeof f, false, 0x61, dev, 0x6001, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    uint32_t ras = link_stats()->ra_queued, col = link_stats()->ra_collapsed;
    run_ms(now_ms, 3000);
    CHECK_EQ(csl_broadcasts_queued(), 1);
    CHECK_EQ(link_stats()->ra_queued, ras + 1u);
    for (uint8_t k = 0; k < 3; k++) {
        n = mac_build_broadcast(
            &key, f, sizeof f, false, (uint8_t)(0x62 + k), dev, 0x6002u + k, rs, sizeof rs);
        CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
        run_ms(now_ms, 11000u); /* the 10 s hold-off (src/link.c RA_HOLDOFF_MS) */
    }
    CHECK_EQ(csl_broadcasts_queued(), 1);
    CHECK_EQ(link_stats()->ra_queued, ras + 1u);
    CHECK(link_stats()->ra_collapsed >= col + 3u);
    unsigned before = n_bcast;
    link_set_counter_limit(UINT32_MAX);
    run_ms(now_ms, 3000);
    CHECK_EQ(csl_broadcasts_queued(), 0);
    CHECK_EQ(n_bcast, before + 1u);
    n = mac_build_broadcast(&key, f, sizeof f, false, 0x66, dev, 0x6006, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    run_ms(now_ms, 11000u); /* the 10 s hold-off (src/link.c RA_HOLDOFF_MS) */
    CHECK_EQ(link_stats()->ra_queued, ras + 2u);
}

static void test_repair_anchor(uint32_t *now_ms) {
    static uint8_t       f[MAC_FRAME_MAX];
    static const uint8_t rs[]   = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    static const uint8_t coap[] = {0x40, 0x01, 0x22, 0x33, 0xB1, 's'};
    uint8_t              rnd[PAIR_RAND_LEN];
    for (unsigned i = 0; i < sizeof rnd; i++) {
        rnd[i] = (uint8_t)(i * 11u);
    }
    _Static_assert(CSL_ATTEMPTS >= 3u && PAIR_EX_DPAIR_MAX >= 1u, "at least 3 d/pair attempts");
    ccm_set_key(&pk, pair_static_key);
    link_init(own);
    link_set_key(sim_pan, v_key.p, 3000, UINT32_MAX);
    run_ms(now_ms, 2000);

    /* The target and another device are in the network: anchors from
     * their last Enhanced ACKs. */
    csl_anchor_store(joiner, 100, now_us);
    csl_anchor_store(dev, 200, now_us);

    /* A window for any device, but the device does not pair: no exchange,
     * and its anchor stays. A stranger's request and the device's request
     * whose beacons were not sent, the device's uplink under the network
     * key. */
    CHECK(link_pair_open(NULL, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
    run_ms(now_ms, 3000); /* the window's first advertisement pair */
    size_t         n = beacon_request(f, stranger, 1), bl = 0;
    const uint8_t *ans;
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_ANSWER);
    link_beacon_done(false, *now_ms);
    n = beacon_request(f, joiner, 2);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_ANSWER);
    CHECK(link_beacon(&bl, &ans) != NULL);
    link_beacon_done(false, *now_ms);
    n = frame_from(f, joiner, &key, 0x21, coap, sizeof coap);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_FORWARDED);
    link_uplink_pop();
    CHECK(!link_pair_engaged(*now_ms));
    CHECK(csl_anchor_known(joiner));
    /* A downlink to it goes on a short train around its anchor. */
    uint8_t  dg[LOWPAN_FRAME_MAX];
    size_t   dl   = lowpan_build_udp_ll(dg, sizeof dg, own, joiner, 5683, 5683, coap, sizeof coap);
    unsigned from = n_rep;
    CHECK(csl_enqueue_data(joiner, dg, dl, 0x0100, 0, CSL_KEY_NETWORK));
    run_ms(now_ms, 3000);
    struct csl_report r[4];
    CHECK(reports_of(0x0100, from, r, 4) >= 1);
    CHECK(r[0].anchored && r[0].attempt == 1 && r[0].wake_frames < 40);
    run_ms(now_ms, 10000);                 /* its retries end; nobody answers here */
    csl_anchor_store(joiner, 100, now_us); /* as the next Enhanced ACK would */

    /* It pairs again: the beacon sent to it starts an exchange and drops
     * its anchor, not the other device's. */
    n = beacon_request(f, joiner, 3);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_ANSWER);
    link_beacon_done(true, *now_ms);
    CHECK(link_pair_engaged(*now_ms));
    CHECK(!csl_anchor_known(joiner));
    CHECK(csl_anchor_known(dev));
    /* Its Router Solicitation; d/pair 3 s later, on the full train, and its
     * retries on the full train too (all of CSL_ATTEMPTS). */
    n = mac_build_broadcast(&pk, f, sizeof f, false, 4, joiner, 40, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
    from            = n_rep;
    uint32_t queued = link_stats()->dpair_queued;
    run_ms(now_ms, PAIR_DPAIR_DELAY_MS + 15000);
    CHECK_EQ(link_stats()->dpair_queued, queued + 1u);
    CHECK_EQ(reports_of(TEST_ID_DPAIR, from, r, 4), CSL_ATTEMPTS);
    for (unsigned i = 0; i < CSL_ATTEMPTS && i < 4; i++) {
        CHECK_EQ(r[i].attempt, i + 1u);
        CHECK(!r[i].anchored);
        CHECK(r[i].wake_frames > 200); /* 1 s of 4 ms frames in this port */
    }
    CHECK(r[CSL_ATTEMPTS - 1].final);
    link_pair_close();
    run_ms(now_ms, 3000);
    CHECK(!link_pair_frames_queued());

    /* The other way in: a new window named for the device (a channel-26
     * build's), and its first frame under the pairing key starts the
     * exchange and drops the anchor. An anchor
     * placed during the exchange (the d/pair's Enhanced ACK would) stays
     * when more of its pairing-key frames come: the exchange goes on, it
     * does not start again. */
    csl_anchor_store(joiner, 100, now_us);
    CHECK(link_pair_open(joiner, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
    n = mac_build_broadcast(&pk, f, sizeof f, false, 5, joiner, 41, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
    CHECK(link_pair_engaged(*now_ms));
    CHECK(!csl_anchor_known(joiner));
    CHECK(csl_anchor_known(dev));
    csl_anchor_store(joiner, 150, now_us);
    n = mac_build_broadcast(&pk, f, sizeof f, false, 6, joiner, 42, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
    n = beacon_request(f, joiner, 7);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_ANSWER);
    link_beacon_done(true, *now_ms);
    CHECK(csl_anchor_known(joiner));
    from = n_rep;
    run_ms(now_ms, PAIR_DPAIR_DELAY_MS + 2000);
    CHECK(reports_of(TEST_ID_DPAIR, from, r, 4) >= 1);
    CHECK(r[0].anchored && r[0].attempt == 1);
    link_pair_close();
    run_ms(now_ms, 15000);
    CHECK(!link_pair_frames_queued());
}

/* The d/pair datagram last sent (last_data): its destination and MID. */
static uint16_t last_dpair(const uint8_t *want_dst) {
    static uint8_t  body[MAC_FRAME_MAX];
    struct mac_data d;
    CHECK_EQ(mac_open_data(&pk, last_data, last_data_len, body, sizeof body, &d), MAC_OPEN_OK);
    CHECK_MEM(d.dst, want_dst, 8);
    struct lowpan_udp u;
    CHECK(lowpan_parse_udp(d.dgram, d.dgram_len, &u));
    CHECK_EQ(u.payload_len, PAIR_COAP_LEN);
    if (u.payload_len != PAIR_COAP_LEN) {
        return 0;
    }
    CHECK_EQ(u.payload[25], 0x12);
    CHECK_MEM(u.payload + 27, v_key.p, 16);
    return (uint16_t)(u.payload[2] << 8 | u.payload[3]);
}

/* Several devices pair in one window opened with no device named (#62,
 * owner decision 2026-12-10, as stock): one exchange at a time; each gets
 * its d/pair, each 2.04 is a PAIRED with its own joiner report (address and
 * network key) and its own device list entry, in the order they paired;
 * the second device's request during the first's exchange is not
 * answered. A third device while the list is full gets no beacon. */
static void test_several_joiners(uint32_t *now_ms) {
    static uint8_t       f[MAC_FRAME_MAX];
    static const uint8_t rs[]    = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    static const uint8_t devc[8] = {0x0b, 0xb1, 0xce, 0xfa, 0x0c, 0xc5, 0x1b, 0x00};
    uint8_t              rnd[PAIR_RAND_LEN];
    for (unsigned i = 0; i < sizeof rnd; i++) {
        rnd[i] = (uint8_t)(i * 13u);
    }
    ccm_set_key(&pk, pair_static_key);
    link_init(own);
    link_set_key(sim_pan, v_key.p, 5000, UINT32_MAX);
    run_ms(now_ms, 2000);
    struct pair_found_report found;
    while (pair_found_peek(&found)) {
        pair_found_pop();
    }
    dl_n_paired     = 0;
    dl_take_calls   = 0;
    uint32_t paired = pair_stats()->paired;
    CHECK(link_pair_open(NULL, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
    run_ms(now_ms, 3000);

    /* A: beacon, solicitation, d/pair. B asks meanwhile: not answered. */
    beacon_to(joiner, 1, *now_ms);
    size_t         n = beacon_request(f, stranger, 2), bl = 0;
    const uint8_t *ans;
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_REQ);
    CHECK(link_beacon(&bl, &ans) == NULL);
    n = mac_build_broadcast(&pk, f, sizeof f, false, 3, joiner, 3, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
    unsigned nd = n_data;
    run_ms(now_ms, PAIR_DPAIR_DELAY_MS + 1500);
    CHECK(n_data > nd);
    uint16_t mid_a = last_dpair(joiner);
    /* A's 2.04 (nobody ACKs in this port, so its d/pair is still being
     * retried). */
    uint8_t reply[4] = {0x60, 0x44, (uint8_t)(mid_a >> 8), (uint8_t)mid_a};
    n                = frame_from(f, joiner, &key, 0x41, reply, sizeof reply);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRED);
    CHECK(!link_pair_engaged(*now_ms));

    /* B asks again: answered, its exchange; its d/pair waits until A's
     * retries are over, then goes to B. */
    beacon_to(stranger, 4, *now_ms);
    CHECK(link_pair_engaged(*now_ms));
    n = mac_build_broadcast(&pk, f, sizeof f, false, 5, stranger, 5, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
    /* A's frames under the pairing key are no longer tried. */
    n = mac_build_broadcast(&pk, f, sizeof f, false, 6, joiner, 6, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_MIC_FAIL);
    uint32_t dq = link_stats()->dpair_queued;
    run_ms(now_ms, 15000);
    CHECK_EQ(link_stats()->dpair_queued, dq + 1u);
    uint16_t mid_b = last_dpair(stranger);
    CHECK(mid_b != mid_a);
    reply[2] = (uint8_t)(mid_b >> 8);
    reply[3] = (uint8_t)mid_b;
    /* B's MID from A is no answer of B's (relayed as any uplink). */
    n = frame_from(f, joiner, &key, 0x42, reply, sizeof reply);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_FORWARDED);
    link_uplink_pop();
    n = frame_from(f, stranger, &key, 0x43, reply, sizeof reply);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRED);
    CHECK(!link_pair_engaged(*now_ms));
    CHECK(link_pair_active(*now_ms));
    CHECK_EQ(pair_stats()->paired, paired + 2u);

    /* Each its own report, A first, both with the key; each in the device
     * list as paired. */
    uint8_t ip_a[16], ip_b[16];
    relay_ipv6_from_wire(joiner, ip_a);
    relay_ipv6_from_wire(stranger, ip_b);
    CHECK(pair_found_peek(&found));
    CHECK_MEM(found.ipv6, ip_a, 16);
    CHECK(found.has_key);
    CHECK_MEM(found.key, v_key.p, 16);
    pair_found_pop();
    CHECK(pair_found_peek(&found));
    CHECK_MEM(found.ipv6, ip_b, 16);
    CHECK(found.has_key);
    pair_found_pop();
    CHECK(!pair_found_peek(&found));
    CHECK_EQ(dl_n_paired, 2);
    CHECK_MEM(dl_paired_log[0], ip_a, 16);
    CHECK_MEM(dl_paired_log[1], ip_b, 16);
    /* Each listed when its d/pair went, before its 2.04 (review L3). */
    CHECK(dl_take_calls >= 2u);
    CHECK_MEM(dl_take_log[0], ip_a, 16);
    CHECK_MEM(dl_take_log[dl_take_calls - 1u], ip_b, 16);

    /* A third device with the device list full: no beacon, no exchange. */
    dl_room = false;
    n       = beacon_request(f, devc, 7);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_REQ);
    CHECK(link_beacon(&bl, &ans) == NULL);
    CHECK(!link_pair_engaged(*now_ms));
    dl_room = true;
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BEACON_ANSWER);
    link_beacon_done(false, *now_ms);
    link_pair_close();
    run_ms(now_ms, 15000);
    CHECK(!link_pair_frames_queued());
}

/* #62 review L3: the device list fills between a joiner's beacon and its
 * d/pair (devlist_take() false): no d/pair goes, each counts as failed,
 * and after PAIR_EX_DPAIR_MAX the exchange has failed; the key never left. */
static void test_dpair_list_full(uint32_t *now_ms) {
    static uint8_t       f[MAC_FRAME_MAX];
    static const uint8_t rs[] = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    uint8_t              rnd[PAIR_RAND_LEN];
    for (unsigned i = 0; i < sizeof rnd; i++) {
        rnd[i] = (uint8_t)(i * 7u);
    }
    ccm_set_key(&pk, pair_static_key);
    link_init(own);
    link_set_key(sim_pan, v_key.p, 5000, UINT32_MAX);
    run_ms(now_ms, 2000);
    CHECK(link_pair_open(NULL, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
    run_ms(now_ms, 3000);
    beacon_to(joiner, 1, *now_ms);
    dl_take       = false;
    dl_take_calls = 0;
    uint32_t dq = link_stats()->dpair_queued, failed = pair_stats()->dpair_failed;
    uint32_t ex_failed = pair_stats()->ex_failed, sent = pair_stats()->dpair_sent;
    unsigned nd = n_data;
    for (unsigned k = 0; k < PAIR_EX_DPAIR_MAX; k++) {
        CHECK(link_pair_engaged(*now_ms));
        size_t n = mac_build_broadcast(
            &pk, f, sizeof f, false, (uint8_t)(3 + k), joiner, 3 + k, rs, sizeof rs);
        CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
        run_ms(now_ms, PAIR_DPAIR_DELAY_MS + 500);
        CHECK_EQ(dl_take_calls, k + 1u);
        CHECK_EQ(pair_stats()->dpair_failed, failed + k + 1u);
    }
    uint8_t ip_j[16];
    relay_ipv6_from_wire(joiner, ip_j);
    CHECK_MEM(dl_take_log[0], ip_j, 16);
    CHECK_EQ(link_stats()->dpair_queued, dq);
    CHECK_EQ(pair_stats()->dpair_sent, sent); /* none counted as sent (#62 review nit) */
    CHECK_EQ(n_data, nd);                     /* nothing sent to it */
    CHECK_EQ(pair_stats()->ex_failed, ex_failed + 1u);
    CHECK(!link_pair_engaged(*now_ms));
    dl_take = true;
    link_pair_close();
    run_ms(now_ms, 15000);
    CHECK(!link_pair_frames_queued());
}

/* Zone plane (#65): a member's CON PUT z/s to our own context-0 address
 * gets an empty 2.04 under context 0 as an ordinary downlink; nothing of it
 * goes to the server; a non-member, a NON, another node's address and a
 * MAC retransmission get none. Every not-relayed datagram leaves a note
 * for its log line. */
static size_t zone_push(uint8_t       *f,
                        const uint8_t *src,
                        uint8_t        seq,
                        uint8_t        type,
                        uint16_t       mid,
                        const uint8_t *dst_iid) {
    static const uint8_t tok[2] = {0x77, 0x88};
    uint8_t              c[64];
    struct coap_writer   w;
    coap_begin(&w, c, sizeof c, type, COAP_PUT, mid, tok, sizeof tok);
    coap_option(&w, COAP_OPT_URI_PATH, "z", 1);
    coap_option(&w, COAP_OPT_URI_PATH, "s", 1);
    uint8_t cf = COAP_CF_OCTET_STREAM;
    coap_option(&w, COAP_OPT_CONTENT_FORMAT, &cf, 1);
    coap_option(&w, 15u, "lid=1", 5);
    static const uint8_t body[] = {0x62, 0x40, 0x01, 0x00};
    coap_payload(&w, body, sizeof body);
    CHECK(!w.overflow);
    uint8_t dg[LOWPAN_FRAME_MAX];
    size_t  dl;
    if (dst_iid) {
        /* Destination IID inline (DAM 1), source elided. */
        dl       = 0;
        dg[dl++] = 0x7E;
        dg[dl++] = 0xF5;
        dg[dl++] = 0x00;
        memcpy(dg + dl, dst_iid, 8);
        dl += 8;
        dg[dl++] = 0xF0;
        dg[dl++] = 0xC0;
        dg[dl++] = 0x01;
        dg[dl++] = 0x16;
        dg[dl++] = 0x33;
        dg[dl++] = 0;
        dg[dl++] = 0;
        memcpy(dg + dl, c, w.len);
        dl += w.len;
    } else {
        dl = lowpan_build_udp_ctx0(dg, sizeof dg, src, own, 0xC001, 5683, c, w.len);
    }
    return mac_build_data(&key, f, MAC_FRAME_MAX, false, seq, own, src, seq, dg, dl);
}

static void test_zone(uint32_t *now_ms) {
    static const uint8_t zdev[8] = {0xD1, 0xD2, 0xD3, 0xD4, 0xD5, 0xC5, 0x1B, 0x00};
    static uint8_t       f[MAC_FRAME_MAX], out[RELAY_MSG_MAX];
    link_init(own);
    sim_pan = MAC_PAN_TADO;
    link_set_key(sim_pan, v_key.p, 7000, UINT32_MAX);
    run_ms(now_ms, 2000);
    uint32_t q0 = link_stats()->zone_acks_queued;

    /* Not a member yet (no uplink relayed this boot): logged, no answer,
     * and not taken into the device list (#61). */
    unsigned calls = dl_calls;
    size_t   n     = zone_push(f, zdev, 0x40, COAP_CON, 0x1234, NULL);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK_EQ(dl_calls, calls);
    const struct zone_note *zn = link_zone_note();
    CHECK(zn != NULL);
    if (zn) {
        CHECK_EQ(zn->verdict, ZONE_NOT_MEMBER);
        CHECK_EQ(zn->mid, 0x1234);
    }
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);
    CHECK_EQ(link_uplink_peek(out, sizeof out), 0);

    /* Its uplink to the server makes it a member. */
    static const uint8_t up[] = {0x40, 0x02, 0x55, 0x66, 0xB1, 'x'};
    uint8_t              dg[LOWPAN_FRAME_MAX];
    size_t dl = lowpan_build_udp_ll(dg, sizeof dg, zdev, own, 5683, 5683, up, sizeof up);
    n         = mac_build_data(&key, f, MAC_FRAME_MAX, false, 0x41, own, zdev, 0x41, dg, dl);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_FORWARDED);
    CHECK(link_zone_note() == NULL);
    link_uplink_pop();

    /* The push again (a CoAP retransmission: new seq, same MID): answered. */
    n = zone_push(f, zdev, 0x42, COAP_CON, 0x1234, NULL);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    zn = link_zone_note();
    CHECK(zn != NULL && zn->verdict == ZONE_QUEUED && zn->answer_id == 0xFF90u);
    CHECK_EQ(link_stats()->zone_acks_queued, q0 + 1u);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL - 1u);
    CHECK_EQ(link_uplink_peek(out, sizeof out), 0); /* not for the server */
    /* Its MAC retransmission (same seq, same datagram): no second answer. */
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms + 50u), LINK_RX_DUPLICATE);
    CHECK(link_zone_note() == NULL);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL - 1u);

    /* It goes out as a Data frame to the device: ACK 2.04, context 0. */
    unsigned d0 = n_data;
    run_ms(now_ms, 1500);
    CHECK(n_data > d0);
    struct mac_data d;
    uint8_t         plain[MAC_FRAME_MAX];
    CHECK_EQ(mac_open_data(&key, last_data, last_data_len, plain, sizeof plain, &d), MAC_OPEN_OK);
    CHECK_MEM(last_data + 3, zdev, 8);
    static const uint8_t ack[] = {0x62, 0x44, 0x12, 0x34, 0x77, 0x88, 0xC1, 42};
    uint8_t              want[ZONE_ACK_MAX];
    size_t wl = lowpan_build_udp_ctx0(want, sizeof want, own, zdev, 5683, 0xC001, ack, sizeof ack);
    CHECK_EQ(d.dgram_len, wl);
    CHECK_MEM(d.dgram, want, wl);
    run_ms(now_ms, 15000); /* its retries end: nothing answers in this port */

    /* A NON push, and a CON to another node's context-0 address: no
     * answer (that node is no member here: not forwarded either, #65
     * step 3). */
    n = zone_push(f, zdev, 0x43, COAP_NON, 0x1235, NULL);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_NOT_CON);
    uint8_t other_iid[8];
    lowpan_iid_from_wire(dev, other_iid);
    n = zone_push(f, zdev, 0x44, COAP_CON, 0x1236, other_iid);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_RELAY_NOT_MEMBER);
    /* Our own IID inline: answered, with the next id. */
    uint8_t own_iid[8];
    lowpan_iid_from_wire(own, own_iid);
    n = zone_push(f, zdev, 0x45, COAP_CON, 0x1237, own_iid);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_QUEUED
          && link_zone_note()->answer_id == 0xFF91u);
    CHECK_EQ(link_stats()->zone_acks_queued, q0 + 2u);
    CHECK_EQ(link_uplink_peek(out, sizeof out), 0);

    /* The job pool full: no answer, counted (the device sends it again). */
    run_ms(now_ms, 20000);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);
    for (unsigned i = 0; i < CSL_JOB_POOL; i++) {
        CHECK(csl_enqueue_data(dev, dg, dl, (uint16_t)i, 0, CSL_KEY_NETWORK));
    }
    uint32_t dropped = link_stats()->zone_acks_dropped;
    n                = zone_push(f, zdev, 0x46, COAP_CON, 0x1238, NULL);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_QUEUE_FULL);
    CHECK_EQ(link_stats()->zone_acks_dropped, dropped + 1u);
    link_set_key(sim_pan, v_key.p, 9000, UINT32_MAX); /* drops the queue */

    /* A Router Solicitation is not relayed either: its note says so. */
    static const uint8_t rs[] = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    dl                        = sizeof rs;
    n = mac_build_data(&key, f, MAC_FRAME_MAX, false, 0x47, own, zdev, 0x47, rs, dl);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_NOT_UDP);
    /* Any other frame clears it. */
    CHECK_EQ(link_on_frame(f, n, false, now_us, *now_ms), LINK_RX_BAD_CRC);
    CHECK(link_zone_note() == NULL);
}

/* A device of the device list loaded at boot (#61) is a member at once:
 * its zone push is answered before any uplink of this boot. */
static void test_member_add(uint32_t *now_ms) {
    static const uint8_t mdev[8] = {0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xC5, 0x1B, 0x00};
    static uint8_t       f[MAC_FRAME_MAX];
    link_init(own);
    sim_pan = MAC_PAN_TADO;
    link_set_key(sim_pan, v_key.p, 11000, UINT32_MAX);
    run_ms(now_ms, 2000);
    size_t n = zone_push(f, mdev, 0x50, COAP_CON, 0x2001, NULL);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_NOT_MEMBER);
    uint8_t ll[16];
    relay_ipv6_from_wire(mdev, ll);
    link_member_add(ll + 8, *now_ms);
    unsigned calls = dl_calls;
    n              = zone_push(f, mdev, 0x51, COAP_CON, 0x2002, NULL);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_QUEUED);
    CHECK_EQ(dl_calls, calls); /* nothing new for the list */
    /* link_init() (a new identity) starts from no members again. */
    link_init(own);
    link_set_key(sim_pan, v_key.p, 12000, UINT32_MAX);
    n = zone_push(f, mdev, 0x52, COAP_CON, 0x2003, NULL);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_NOT_MEMBER);
}

/* z/extui (#65 step 2) through the link layer: a member's first uplink of
 * the boot makes its read due; the GET goes out link-local from port 4005
 * under the network key, not before EXTUI_HEARD_DELAY_MS, not while the
 * airtime is above AIRTIME_ADMIT_HIGH_US (27 s) or the job pool is short;
 * the device's fragmented 2.05 with another node's endpoints is taken (not for the
 * server) and the PUT with ours follows in two fragments; its 2.04 ends
 * it. A non-member gets nothing. */
static void dev_frames(const uint8_t *src, uint8_t seq, const uint8_t *coap, size_t n, uint32_t now_ms,
                       enum link_rx want_last) {
    static uint8_t dg[LOWPAN_PKT_MAX], f[MAC_FRAME_MAX];
    size_t         dl    = lowpan_build_udp_ll(dg, sizeof dg, src, own, 5683, RELAY_PORT_BRIDGE, coap, n);
    unsigned       count = lowpan_frag_count(dg, dl);
    CHECK(count >= 1u);
    for (unsigned i = 0; i < count; i++) {
        uint8_t body[LOWPAN_FRAME_MAX];
        size_t  bl = count == 1u ? dl : lowpan_frag_body(dg, dl, 0x4242, i, body);
        size_t  fl = mac_build_data(&key, f, sizeof f, false, (uint8_t)(seq + i), own, src,
                                    (uint32_t)(seq + i), count == 1u ? dg : body, bl);
        CHECK_EQ(link_on_frame(f, fl, true, now_us, now_ms),
                 i + 1u < count ? LINK_RX_HELD : want_last);
    }
}

/* The CoAP message of the datagram in data_log[from..] to dst. */
static bool coap_sent(unsigned from, const uint8_t *dst, uint8_t *coap, size_t *n) {
    static struct lowpan_reasm ra;
    static uint8_t             b[MAC_FRAME_MAX];
    memset(&ra, 0, sizeof ra);
    for (unsigned i = from; i < n_data_log; i++) {
        struct mac_data d;
        if (mac_open_data(&key, data_log[i], data_log_len[i], b, sizeof b, &d) != MAC_OPEN_OK
            || memcmp(d.dst, dst, 8) != 0) {
            continue;
        }
        const uint8_t *dg = d.dgram;
        size_t         dl = d.dgram_len;
        if (lowpan_is_fragment(dg, dl)
            && lowpan_reasm_add(&ra, d.src, d.dgram, d.dgram_len, 0, &dg, &dl) != LOWPAN_REASM_DONE) {
            continue;
        }
        struct lowpan_udp u;
        CHECK(lowpan_parse_udp(dg, dl, &u));
        CHECK_EQ(u.sport, RELAY_PORT_BRIDGE);
        CHECK_EQ(u.dport, 5683);
        CHECK(u.ip.src.ctx == LOWPAN_CTX_STATELESS && u.ip.dst.ctx == LOWPAN_CTX_STATELESS);
        memcpy(coap, u.payload, u.payload_len);
        *n = u.payload_len;
        return true;
    }
    return false;
}

static void test_extui_link(uint32_t *now_ms) {
    static const uint8_t xdev[8] = {0x31, 0x32, 0x33, 0x34, 0x35, 0xC5, 0x1B, 0x00};
    static const uint8_t ndev[8] = {0x41, 0x42, 0x43, 0x44, 0x45, 0xC5, 0x1B, 0x00};
    static uint8_t       f[MAC_FRAME_MAX], out[RELAY_MSG_MAX], coap[RELAY_COAP_MAX];
    link_init(own);
    sim_pan = MAC_PAN_TADO;
    link_set_key(sim_pan, v_key.p, 21000, UINT32_MAX);
    run_ms(now_ms, 2000);
    uint32_t reads = extui_stats()->reads;

    /* A non-member's zone push: nothing. */
    size_t n = zone_push(f, ndev, 0x60, COAP_CON, 0x3001, NULL);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    run_ms(now_ms, 2 * EXTUI_HEARD_DELAY_MS);
    CHECK_EQ(extui_stats()->reads, reads);

    /* A member's first uplink; the read waits for the airtime gate. */
    static const uint8_t up[] = {0x40, 0x02, 0x55, 0x67, 0xB1, 'x'};
    uint8_t              dg[LOWPAN_FRAME_MAX];
    size_t dl = lowpan_build_udp_ll(dg, sizeof dg, xdev, own, 5683, 5683, up, sizeof up);
    n         = mac_build_data(&key, f, MAC_FRAME_MAX, false, 0x61, own, xdev, 0x61, dg, dl);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_FORWARDED);
    link_uplink_pop();
    char     t[EXTUI_TEXT_MAX];
    unsigned lines = 0;
    while (link_extui_log(t, sizeof t)) {
        lines++;
    }
    CHECK_EQ(lines, 1);
    sim_airtime_us = AIRTIME_ADMIT_HIGH_US + 1u;
    run_ms(now_ms, EXTUI_HEARD_DELAY_MS + 2000u);
    CHECK_EQ(extui_stats()->reads, reads);
    /* The pool short of EXTUI_JOBS_SPARE + 2 free jobs: still nothing. */
    sim_airtime_us = AIRTIME_ADMIT_HIGH_US;
    while (csl_free_jobs() >= 18u) {
        CHECK(csl_enqueue_data(dev, dg, dl, 0x0200, 0, CSL_KEY_NETWORK));
    }
    unsigned from = n_data_log;
    link_poll(*now_ms + 200u, 1);
    CHECK_EQ(extui_stats()->reads, reads);
    link_set_key(sim_pan, v_key.p, 22000, UINT32_MAX); /* drops the queue, and the read */
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);

    /* Heard again after the new key: its read goes. */
    n = mac_build_data(&key, f, MAC_FRAME_MAX, false, 0x62, own, xdev, 0x62, dg, dl);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_FORWARDED);
    link_uplink_pop();
    auto_ack   = xdev;
    n_data_log = 0;
    from       = 0;
    run_ms(now_ms, EXTUI_HEARD_DELAY_MS + 3000u);
    CHECK_EQ(extui_stats()->reads, reads + 1u);
    size_t cl = 0;
    CHECK(coap_sent(from, xdev, coap, &cl));
    struct coap_msg m;
    CHECK(coap_parse(coap, cl, &m));
    CHECK(m.type == COAP_CON && m.code == COAP_GET && coap_path_is(&m, "z/extui") && m.tkl == 4);
    /* Its 2.05: the whole 134-byte buffer, another node's endpoints. */
    uint8_t body[134] = {0};
    memcpy(body, v_extui_other_body.p, v_extui_other_body.n);
    uint8_t            a[200];
    struct coap_writer w;
    coap_begin(&w, a, sizeof a, COAP_ACK, COAP_CONTENT, m.mid, m.token, m.tkl);
    uint8_t cf = COAP_CF_OCTET_STREAM;
    coap_option(&w, COAP_OPT_CONTENT_FORMAT, &cf, 1);
    coap_payload(&w, body, sizeof body);
    unsigned dlq = dl_calls;
    dev_frames(xdev, 0x70, a, w.len, *now_ms, LINK_RX_EXTUI);
    CHECK_EQ(link_uplink_peek(out, sizeof out), 0); /* not for the server */
    CHECK_EQ(dl_calls, dlq + 1u);                  /* evidence for the device list */
    /* The write follows: two fragments, our endpoints. */
    n_data_log = 0;
    run_ms(now_ms, 3000);
    CHECK_EQ(extui_stats()->writes, 1);
    CHECK_EQ(n_data_log, 2);
    CHECK(coap_sent(0, xdev, coap, &cl));
    CHECK(coap_parse(coap, cl, &m));
    CHECK(m.type == COAP_CON && m.code == COAP_PUT && coap_path_is(&m, "z/extui"));
    enum extui_holds hs, hp;
    CHECK(extui_body_holds(m.payload, m.payload_len, own, &hs, &hp));
    /* Its 2.04 ends it; no more requests. */
    coap_begin(&w, a, sizeof a, COAP_ACK, COAP_CHANGED, m.mid, m.token, m.tkl);
    dev_frames(xdev, 0x78, a, w.len, *now_ms, LINK_RX_EXTUI);
    CHECK_EQ(extui_stats()->written, 1);
    /* Late copy: still ours. Another device's ACK with the same bytes: the
     * server's. */
    dev_frames(xdev, 0x79, a, w.len, *now_ms, LINK_RX_EXTUI);
    dev_frames(ndev, 0x7A, a, w.len, *now_ms, LINK_RX_FORWARDED);
    link_uplink_pop();
    /* Nothing more for xdev; ndev, a member by that uplink, is read in its
     * turn: three tries of three MAC attempts (it never ACKs here), then
     * given up. */
    n_data_log     = 0;
    uint32_t gave  = extui_stats()->gave_up;
    run_ms(now_ms, 200000);
    CHECK(!coap_sent(0, xdev, coap, &cl));
    CHECK(coap_sent(0, ndev, coap, &cl));
    CHECK_EQ(n_data_log, 3u * CSL_ATTEMPTS);
    CHECK_EQ(extui_stats()->gave_up, gave + 1u);
    lines = 0;
    while (link_extui_log(t, sizeof t)) {
        lines++;
        CHECK(strstr(t, "extui") != NULL || strstr(t, "device") != NULL);
    }
    CHECK(lines >= 5u);
    auto_ack       = NULL;
    sim_airtime_us = 0;
}

/* Zone relay (#65 step 3) through the link layer: member A's context-0
 * push to member B's own address goes to B over the air as an ordinary
 * downlink (network key, hop limit 63, A's IID inline), nothing to the
 * server; a MAC retransmission is a duplicate; a CoAP retransmission
 * while the hop is queued is not queued again, after it was delivered it
 * is; B's answer to A goes back the same way; never to a non-member, from
 * a non-member, to the sender; a push to our own address is still
 * answered by the bridge (step 1). */
static size_t ctx0_frame(uint8_t       *f,
                         const uint8_t *src,
                         const uint8_t *dst, /* NULL: our own address */
                         uint8_t        seq,
                         uint8_t        type,
                         uint8_t        code,
                         uint16_t       mid,
                         uint16_t       sport,
                         uint16_t       dport) {
    static const uint8_t tok[2] = {0x33, 0x44};
    uint8_t              c[64];
    struct coap_writer   w;
    coap_begin(&w, c, sizeof c, type, code, mid, tok, sizeof tok);
    if (type == COAP_CON) {
        coap_option(&w, COAP_OPT_URI_PATH, "z", 1);
        coap_option(&w, COAP_OPT_URI_PATH, "s", 1);
    }
    uint8_t cf = COAP_CF_OCTET_STREAM;
    coap_option(&w, COAP_OPT_CONTENT_FORMAT, &cf, 1);
    if (type == COAP_CON) {
        coap_option(&w, 15u, "lid=4", 5);
    }
    static const uint8_t body[] = {0x62, 0x40, 0x01, 0x00, 0x63, 0x00, 0x01, 0x05};
    coap_payload(&w, body, sizeof body);
    uint8_t dg[LOWPAN_FRAME_MAX];
    size_t  dl;
    if (!dst) {
        dl = lowpan_build_udp_ctx0(dg, sizeof dg, src, own, sport, dport, c, w.len);
    } else {
        uint8_t s16[16] = {0xAA, 0xAA}, d16[16] = {0xAA, 0xAA};
        lowpan_iid_from_wire(src, s16 + 8);
        lowpan_iid_from_wire(dst, d16 + 8);
        uint16_t ck = lowpan_udp_checksum(s16, d16, sport, dport, c, w.len);
        dl          = 0;
        dg[dl++]    = 0x7E;
        dg[dl++]    = 0xF5;
        dg[dl++]    = 0x00;
        memcpy(dg + dl, d16 + 8, 8);
        dl += 8;
        dg[dl++] = 0xF0;
        dg[dl++] = (uint8_t)(sport >> 8);
        dg[dl++] = (uint8_t)sport;
        dg[dl++] = (uint8_t)(dport >> 8);
        dg[dl++] = (uint8_t)dport;
        dg[dl++] = (uint8_t)(ck >> 8);
        dg[dl++] = (uint8_t)ck;
        memcpy(dg + dl, c, w.len);
        dl += w.len;
    }
    return mac_build_data(&key, f, MAC_FRAME_MAX, false, seq, own, src, (uint32_t)seq * 7u, dg, dl);
}

/* The last Data frame to dst in data_log: its datagram parsed. */
static bool hop_sent(const uint8_t *dst, struct lowpan_udp *u, uint8_t *copy, size_t *cl) {
    static uint8_t b[MAC_FRAME_MAX];
    for (unsigned i = n_data_log; i-- > 0;) {
        struct mac_data d;
        if (mac_open_data(&key, data_log[i], data_log_len[i], b, sizeof b, &d) == MAC_OPEN_OK
            && memcmp(d.dst, dst, 8) == 0) {
            memcpy(copy, d.dgram, d.dgram_len);
            *cl = d.dgram_len;
            return lowpan_parse_udp(copy, *cl, u);
        }
    }
    return false;
}

static void test_zone_relay_link(uint32_t *now_ms) {
    static const uint8_t ma[8] = {0x51, 0x52, 0x53, 0x54, 0x55, 0xC5, 0x1B, 0x00};
    static const uint8_t mb[8] = {0x61, 0x62, 0x63, 0x64, 0x65, 0xC5, 0x1B, 0x00};
    static const uint8_t nm[8] = {0x71, 0x72, 0x73, 0x74, 0x75, 0xC5, 0x1B, 0x00};
    static uint8_t       f[MAC_FRAME_MAX], out[RELAY_MSG_MAX], copy[MAC_FRAME_MAX];
    link_init(own);
    sim_pan = MAC_PAN_TADO;
    link_set_key(sim_pan, v_key.p, 31000, UINT32_MAX);
    run_ms(now_ms, 2000);
    /* A and B are members by the device list (no uplink: no z/extui read
     * either, until they are heard; they are heard below, so the reads
     * would go: the airtime gate holds them back in this test). */
    uint8_t ll[16];
    relay_ipv6_from_wire(ma, ll);
    link_member_add(ll + 8, *now_ms);
    relay_ipv6_from_wire(mb, ll);
    link_member_add(ll + 8, *now_ms);
    sim_airtime_us    = AIRTIME_BUDGET_US;
    sim_airtime_rx_us = 0; /* the hops' own gate (#65 review L4): open */
    struct link_stats s0 = *link_stats();

    /* A's push to B: forwarded, with the first hop id. */
    size_t n = ctx0_frame(f, ma, mb, 0x10, COAP_CON, COAP_PUT, 0x7001, 5683, 5683);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    const struct zone_note *zn = link_zone_note();
    CHECK(zn && zn->verdict == ZONE_RELAYED && zn->answer_id == 0xFF80u);
    CHECK_EQ(link_stats()->zone_fwd_queued, s0.zone_fwd_queued + 1u);
    CHECK_EQ(link_uplink_peek(out, sizeof out), 0);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL - 1u);
    /* Its MAC retransmission: a duplicate, not forwarded again. */
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms + 20u), LINK_RX_DUPLICATE);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL - 1u);
    /* Its CoAP retransmission (a new frame) while the hop is queued: not
     * queued again. */
    n = ctx0_frame(f, ma, mb, 0x11, COAP_CON, COAP_PUT, 0x7001, 5683, 5683);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_RELAY_DUP);
    CHECK_EQ(link_stats()->zone_fwd_collapsed, s0.zone_fwd_collapsed + 1u);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL - 1u);

    /* On air to B: hop limit 63, A's IID inline, the CoAP message as A
     * sent it, the checksum right; B ACKs it. */
    auto_ack   = mb;
    n_data_log = 0;
    run_ms(now_ms, 1500);
    struct lowpan_udp u;
    size_t            cl = 0;
    CHECK(hop_sent(mb, &u, copy, &cl));
    CHECK(copy[0] == 0x7C && copy[1] == 0xD7 && copy[2] == 0x00 && copy[3] == 63);
    uint8_t ia[8];
    lowpan_iid_from_wire(ma, ia);
    CHECK(u.ip.src.ctx == 0 && u.ip.src.has_iid);
    CHECK_MEM(u.ip.src.iid, ia, 8);
    struct coap_msg m;
    CHECK(coap_parse(u.payload, u.payload_len, &m));
    CHECK(m.type == COAP_CON && m.code == COAP_PUT && m.mid == 0x7001 && coap_path_is(&m, "z/s"));
    CHECK_EQ(link_stats()->zone_fwd_delivered, s0.zone_fwd_delivered + 1u);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);
    /* The same CoAP retransmission now: forwarded again (B dedups by MID),
     * in the slot that was freed. */
    n = ctx0_frame(f, ma, mb, 0x12, COAP_CON, COAP_PUT, 0x7001, 5683, 5683);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_RELAYED
          && link_zone_note()->answer_id == 0xFF80u);
    run_ms(now_ms, 1500);

    /* B's answer 2.04 to A, to A's port: forwarded to A. */
    auto_ack = ma;
    n        = ctx0_frame(f, mb, ma, 0x20, COAP_ACK, COAP_CHANGED, 0x7001, 5683, 5683);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_RELAYED);
    n_data_log = 0;
    run_ms(now_ms, 1500);
    CHECK(hop_sent(ma, &u, copy, &cl));
    CHECK(coap_parse(u.payload, u.payload_len, &m));
    CHECK(m.type == COAP_ACK && m.code == COAP_CHANGED && m.mid == 0x7001);

    /* Never to a non-member, from a non-member, or to the sender. */
    n_data_log = 0;
    n          = ctx0_frame(f, ma, nm, 0x13, COAP_CON, COAP_PUT, 0x7002, 5683, 5683);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_RELAY_NOT_MEMBER);
    n = ctx0_frame(f, nm, mb, 0x14, COAP_CON, COAP_PUT, 0x7003, 5683, 5683);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_NOT_MEMBER);
    n = ctx0_frame(f, ma, ma, 0x15, COAP_CON, COAP_PUT, 0x7004, 5683, 5683);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_RELAY_SELF);
    run_ms(now_ms, 3000);
    CHECK_EQ(n_data_log, 0);
    CHECK_EQ(link_stats()->zone_fwd_refused, s0.zone_fwd_refused + 3u);
    /* A's push to our own address: still answered by the bridge. */
    n = ctx0_frame(f, ma, NULL, 0x16, COAP_CON, COAP_PUT, 0x7005, 0xC001, 5683);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_QUEUED);

    /* B never ACKs: the hop fails after its MAC attempts and frees its
     * slot. 8 hops to one member at most; the ninth is dropped. */
    auto_ack = NULL;
    run_ms(now_ms, 20000);
    uint32_t failed = link_stats()->zone_fwd_failed;
    for (unsigned i = 0; i < ZONE_HOPS_PER_DST + 1u; i++) {
        n = ctx0_frame(f, ma, mb, (uint8_t)(0x30 + i), COAP_CON, COAP_PUT, (uint16_t)(0x7100 + i), 5683, 5683);
        CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
        CHECK(link_zone_note()
              && link_zone_note()->verdict == (i < ZONE_HOPS_PER_DST ? ZONE_RELAYED : ZONE_RELAY_FULL));
    }
    CHECK_EQ(link_stats()->zone_fwd_dropped, s0.zone_fwd_dropped + 1u);
    run_ms(now_ms, 120000);
    CHECK_EQ(link_stats()->zone_fwd_failed, failed + ZONE_HOPS_PER_DST);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);
    /* All slots free again. A new key drops the queue and the hops. */
    n = ctx0_frame(f, ma, mb, 0x50, COAP_CON, COAP_PUT, 0x7200, 5683, 5683);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->answer_id == 0xFF80u);
    link_set_key(sim_pan, v_key.p, 32000, UINT32_MAX);
    n = ctx0_frame(f, ma, mb, 0x51, COAP_CON, COAP_PUT, 0x7200, 5683, 5683);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_RELAYED);

    /* Airtime over AIRTIME_ADMIT_HIGH_US (27 s; half the budget until row
     * 46): no new hop (#65 review L4), counted; at it, forwarded. A copy still queued stays a copy. */
    sim_airtime_rx_us = AIRTIME_ADMIT_HIGH_US + 1u;
    n = ctx0_frame(f, ma, mb, 0x52, COAP_CON, COAP_PUT, 0x7200, 5683, 5683);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_RELAY_DUP);
    uint32_t over = link_stats()->zone_fwd_airtime;
    unsigned jobs = csl_free_jobs();
    n = ctx0_frame(f, mb, ma, 0x53, COAP_CON, COAP_PUT, 0x7300, 5683, 5683);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_RELAY_AIRTIME);
    CHECK_EQ(link_stats()->zone_fwd_airtime, over + 1u);
    CHECK_EQ(csl_free_jobs(), jobs);
    sim_airtime_rx_us = AIRTIME_ADMIT_HIGH_US;
    n = ctx0_frame(f, mb, ma, 0x54, COAP_CON, COAP_PUT, 0x7300, 5683, 5683);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_RELAYED);
    CHECK_EQ(link_stats()->zone_fwd_airtime, over + 1u);
    CHECK_EQ(csl_free_jobs(), jobs - 1u);
    sim_airtime_us    = 0;
    sim_airtime_rx_us = -1;
}

/* fw-reviewer follow-ups of #65 through the link layer: L2, the empty ACK
 * to a device's CON answer to our z/extui request, on air; L3, an answer
 * to our request leaves the ports for the server's next answer alone;
 * nit 1, the link's answer ids rotate through more than the job pool;
 * nit 2, a member pushed out of the full set loses its z/extui entry, so
 * the 65th device is read and the table is never full. */
static void test_review65_link(uint32_t *now_ms) {
    static const uint8_t xdev[8] = {0x81, 0x82, 0x83, 0x84, 0x85, 0xC5, 0x1B, 0x00};
    static uint8_t       f[MAC_FRAME_MAX], out[RELAY_MSG_MAX], copy[MAC_FRAME_MAX], msg[RELAY_MSG_MAX];
    static uint8_t       coap[RELAY_COAP_MAX];
    link_init(own);
    sim_pan = MAC_PAN_TADO;
    link_set_key(sim_pan, v_key.p, 41000, UINT32_MAX);
    run_ms(now_ms, 2000);
    sim_airtime_us = 0;
    auto_ack       = xdev;

    /* xdev's request to the server, from its port 40001: relayed. */
    static const uint8_t req[] = {0x44, 0x01, 0x23, 0x45, 9, 8, 7, 6, 0xB1, 'q'};
    uint8_t              dg[LOWPAN_FRAME_MAX];
    size_t dl = lowpan_build_udp_ll(dg, sizeof dg, xdev, own, 40001, 5683, req, sizeof req);
    size_t n  = mac_build_data(&key, f, MAC_FRAME_MAX, false, 0x10, own, xdev, 0x10, dg, dl);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_FORWARDED);
    link_uplink_pop();

    /* Its z/extui read goes; the device answers with its empty ACK (4
     * bytes, no token: #65 review L1), then the 2.05 as a CON. */
    n_data_log = 0;
    run_ms(now_ms, EXTUI_HEARD_DELAY_MS + 3000u);
    size_t cl = 0;
    CHECK(coap_sent(0, xdev, coap, &cl));
    struct coap_msg m;
    CHECK(coap_parse(coap, cl, &m));
    CHECK(m.type == COAP_CON && m.code == COAP_GET);
    uint8_t            a[200];
    struct coap_writer w;
    coap_begin(&w, a, sizeof a, COAP_ACK, 0, m.mid, m.token, 0);
    CHECK_EQ(w.len, 4);
    dev_frames(xdev, 0x20, a, w.len, *now_ms, LINK_RX_EXTUI);
    uint8_t body[134] = {0};
    memcpy(body, v_extui_other_body.p, v_extui_other_body.n);
    coap_begin(&w, a, sizeof a, COAP_CON, COAP_CONTENT, 0x9001, m.token, m.tkl);
    uint8_t cf = COAP_CF_OCTET_STREAM;
    coap_option(&w, COAP_OPT_CONTENT_FORMAT, &cf, 1);
    coap_payload(&w, body, sizeof body);
    uint32_t acks = link_stats()->extui_acks_queued;
    dev_frames(xdev, 0x21, a, w.len, *now_ms, LINK_RX_EXTUI);
    CHECK_EQ(link_uplink_peek(out, sizeof out), 0); /* not for the server */
    CHECK_EQ(link_stats()->extui_acks_queued, acks + 1u);
    /* Our empty ACK on air (from 4005 to its 5683, network key), and the
     * write, which its answer made due, behind it. */
    n_data_log = 0;
    run_ms(now_ms, 3000);
    CHECK(coap_sent(0, xdev, coap, &cl));
    CHECK_EQ(cl, 4);
    CHECK(coap[0] == 0x60 && coap[1] == 0x00 && coap[2] == 0x90 && coap[3] == 0x01);
    CHECK_EQ(extui_stats()->writes, 1);
    /* Its copy of the CON (our ACK late): ACKed again, still not relayed. */
    dev_frames(xdev, 0x23, a, w.len, *now_ms, LINK_RX_EXTUI);
    CHECK_EQ(link_stats()->extui_acks_queued, acks + 2u);
    CHECK_EQ(link_uplink_peek(out, sizeof out), 0);
    run_ms(now_ms, 3000);

    /* L3: the server's answer to xdev's request goes to the port of the
     * request it got (40001), not to the port of the z/extui answer. */
    static const uint8_t ans[] = {0x64, 0x45, 0x23, 0x45, 9, 8, 7, 6, 0xFF, 1};
    uint8_t              ip[16];
    relay_ipv6_from_wire(xdev, ip);
    relay_frame_header(msg, ip, 0, sizeof ans);
    msg[1] = (uint8_t)RELAY_DIR_DOWN;
    memcpy(msg + RELAY_HDR_LEN, ans, sizeof ans);
    CHECK(link_downlink_put(msg, RELAY_HDR_LEN + sizeof ans));
    n_data_log = 0;
    run_ms(now_ms, 3000);
    struct lowpan_udp u;
    CHECK(hop_sent(xdev, &u, copy, &cl));
    CHECK_EQ(u.sport, 5683);
    CHECK_EQ(u.dport, 40001);
    CHECK_EQ(u.payload_len, sizeof ans);

    /* Nit 1: zone answers (and these ACKs) rotate through 110 ids,
     * 0xFF90-0xFFFD, then wrap. */
    uint16_t first = 0, prev = 0;
    for (unsigned i = 0; i < 112u; i++) {
        n = zone_push(f, xdev, (uint8_t)(0x40 + i), COAP_CON, (uint16_t)(0x5000 + i), NULL);
        CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
        const struct zone_note *zn = link_zone_note();
        CHECK(zn && zn->verdict == ZONE_QUEUED);
        uint16_t id = zn ? zn->answer_id : 0;
        CHECK(id >= 0xFF90u && id <= 0xFFFDu);
        if (i == 0) {
            first = id;
        } else {
            CHECK_EQ(id, prev == 0xFFFDu ? 0xFF90u : prev + 1u);
        }
        prev = id;
        if (i % 8u == 7u) {
            run_ms(now_ms, 9000); /* sent, slots free again */
        }
    }
    CHECK(first != prev);
    run_ms(now_ms, 20000);

    /* Nit 2: 64 members (the device list), then a 65th device's uplink
     * pushes the one heard longest ago out of the set, and with it out of
     * the z/extui table: the 65th is read, the table never full. */
    link_init(own);
    link_set_key(sim_pan, v_key.p, 43000, UINT32_MAX);
    auto_ack = NULL;
    uint8_t w64[8] = {0, 0x91, 0x92, 0x93, 0x94, 0xC5, 0x1B, 0x00};
    char    t[EXTUI_TEXT_MAX];
    for (unsigned i = 0; i < EXTUI_DEVICES; i++) { /* MEMBERS_MAX, src/link.c */
        w64[0] = (uint8_t)i;
        relay_ipv6_from_wire(w64, ip);
        link_member_add(ip + 8, *now_ms + i);
        /* Each one heard (any frame of a member): its read becomes due. */
        n = zone_push(f, w64, (uint8_t)i, COAP_NON, (uint16_t)(0x6000 + i), NULL);
        CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms + i), LINK_RX_NOT_RELAYED);
        while (link_extui_log(t, sizeof t)) {
        }
    }
    uint32_t full = extui_stats()->full, forgot = extui_stats()->forgotten;
    w64[0] = 0xEE;
    dl = lowpan_build_udp_ll(dg, sizeof dg, w64, own, 40001, 5683, req, sizeof req);
    n  = mac_build_data(&key, f, MAC_FRAME_MAX, false, 0x77, own, w64, 0x77, dg, dl);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms + 100u), LINK_RX_FORWARDED);
    link_uplink_pop();
    CHECK_EQ(extui_stats()->forgotten, forgot + 1u);
    CHECK_EQ(extui_stats()->full, full);
    bool saw_forgotten = false;
    while (link_extui_log(t, sizeof t)) {
        saw_forgotten |= strstr(t, "forgotten") != NULL;
        CHECK(strstr(t, "FULL") == NULL);
    }
    CHECK(saw_forgotten);
    auto_ack       = NULL;
    sim_airtime_us = 0;
}

/* #67 M1 (review of 6c58bde): with the hour at 25.5 s, between the 24 s and
 * the 27 s admission, an advertisement outside pairing goes in the 27 s
 * class when none has gone yet, when it answers a Router Solicitation, and
 * once 16 minutes (#74) have passed since the last one went; a periodic one
 * before that waits, is dropped for airtime after 92-104 s, and is queued
 * again a second later, so it goes as soon as it is overdue. */
static void test_ra_admission(uint32_t *now_ms) {
    static uint8_t       f[MAC_FRAME_MAX];
    static const uint8_t rs[]   = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    static const uint8_t coap[] = {0x40, 0x01, 0x22, 0x33, 0xB1, 's'};
    link_init(own);
    sim_pan = MAC_PAN_TADO;
    link_set_key(sim_pan, v_key.p, 80000, UINT32_MAX);
    size_t n = uplink_frame(f, 0x31, own, coap, sizeof coap);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_FORWARDED); /* a device heard */
    link_uplink_pop();
    sim_csl_airtime_us = (AIRTIME_ADMIT_LOW_US + AIRTIME_ADMIT_HIGH_US) / 2u; /* 25.5 s */

    /* None has gone since the key: the first is overdue. */
    unsigned b0 = n_bcast;
    run_ms(now_ms, 3000);
    CHECK_EQ(n_bcast, b0 + 1u);
    uint32_t went = *now_ms;

    /* The next periodic one (600-900 s later, #74) waits in the 24 s class
     * until 16 minutes after the last went; then it goes. */
    while (*now_ms - went < 959000u) {
        run_ms(now_ms, 1000);
        if (n_bcast != b0 + 1u) {
            break;
        }
    }
    CHECK_EQ(n_bcast, b0 + 1u);
    CHECK(link_stats()->ra_queued >= 3u); /* queued, dropped for airtime, queued again */
    run_ms(now_ms, 120000); /* past 960 s, plus a drop, a 10 s look and its train */
    CHECK_EQ(n_bcast, b0 + 2u);
    went = *now_ms;

    /* A solicitation: answered in the 27 s class at once (after the 10 s
     * hold-off), well before 16 minutes. */
    run_ms(now_ms, 30000);
    n = mac_build_broadcast(&key, f, sizeof f, false, 0x72, dev, 0x7201, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    run_ms(now_ms, 3000);
    CHECK_EQ(n_bcast, b0 + 3u);
    CHECK(*now_ms - went < 60000u);

    /* Above 27 s nothing outside pairing goes, solicited or not. */
    sim_csl_airtime_us = AIRTIME_ADMIT_HIGH_US - 500000u; /* 26.5 s */
    run_ms(now_ms, 12000);
    n = mac_build_broadcast(&key, f, sizeof f, false, 0x73, dev, 0x7301, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    run_ms(now_ms, 15000);
    CHECK_EQ(n_bcast, b0 + 3u);
    sim_csl_airtime_us = 0;
    run_ms(now_ms, 15000); /* the next 10 s look admits it */
    CHECK_EQ(n_bcast, b0 + 4u);
}

/* #67 L3 (review of 6c58bde): when the window's time runs out, its d/pair
 * waiting for a retry and an advertisement pair waiting for airtime go with
 * it: nothing of the window goes on the air after it, and the next window
 * opens at once. */
static void test_pair_jobs_end_with_window(uint32_t *now_ms) {
    static uint8_t       f[MAC_FRAME_MAX];
    static const uint8_t rs[] = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    uint8_t              rnd[PAIR_RAND_LEN];
    memset(rnd, 0x5A, sizeof rnd);
    link_init(own);
    sim_pan = MAC_PAN_TADO;
    link_set_key(sim_pan, v_key.p, 90000, UINT32_MAX);
    CHECK(link_pair_open(NULL, v_key.p, rnd, *now_ms, 20000));
    run_ms(now_ms, 3000); /* the window's first pair */
    beacon_to(joiner, 0x41, *now_ms);
    size_t n = mac_build_broadcast(&pk, f, sizeof f, false, 41, joiner, 61, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
    uint32_t dq = link_stats()->dpair_queued;
    /* The d/pair queued and its first attempt sent. In a PSA build the
     * exchange's advertisement pair, which d/pair waits for (#88), and the
     * d/pair keep Toff before each of their trains (#90: this stub's
     * driver): about 0.2 s later. */
    run_ms(now_ms, PAIR_DPAIR_DELAY_MS + 100 + (RADIO_PSA ? 3u * PSA_TOFF_US / 1000u : 0u));
    CHECK_EQ(link_stats()->dpair_queued, dq + 1u);
    CHECK(link_pair_frames_queued()); /* the d/pair, no ACK: in its retry gap */
    /* An advertisement pair held for airtime as well. */
    sim_csl_airtime_us = AIRTIME_BUDGET_US - 1000000u; /* 29 s */
    n = mac_build_broadcast(&pk, f, sizeof f, false, 42, joiner, 62, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
    unsigned nd = n_data, nb = n_bcast, held = 0;
    while (link_pair_active(*now_ms)) {
        held = csl_pairing_jobs() > held ? csl_pairing_jobs() : held;
        run_ms(now_ms, 100);
    }
    run_ms(now_ms, 1);
    CHECK(held >= 3u); /* the d/pair and an advertisement pair waited */
    CHECK(!link_pair_frames_queued());
    sim_csl_airtime_us = 0;
    run_ms(now_ms, 20000);
    CHECK_EQ(n_data, nd);
    CHECK_EQ(n_bcast, nb);
    CHECK(link_pair_open(NULL, v_key.p, rnd, *now_ms, 20000));
    link_pair_close();
}

/* S2-2 (#69): each attempt counts under its datagram's kind, with the
 * airtime of its report: a server request and a server answer to a device
 * (told apart by the CoAP code), and the advertisement that answers a
 * Router Solicitation. */
static void test_tx_kinds(uint32_t *now_ms) {
    static uint8_t       f[MAC_FRAME_MAX], msg[RELAY_MSG_MAX];
    static const uint8_t rs[]  = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    static const uint8_t req[] = {0x40, 0x03, 0x12, 0x40, 0xB1, 's'}; /* CON PUT */
    static const uint8_t ans[] = {0x60, 0x44, 0x12, 0x41};            /* ACK 2.04 */
    link_init(own);
    sim_pan = MAC_PAN_TADO;
    link_set_key(sim_pan, v_key.p, 70000, UINT32_MAX);
    struct txkind_minute mn;
    link_tx_minute(&mn); /* the minute so far */
    auto_ack    = dev;
    n_rep       = 0; /* the log holds 256 */
    unsigned r0 = 0;
    CHECK(link_downlink_put(msg, downlink_msg(msg, req, sizeof req)));
    CHECK(link_downlink_put(msg, downlink_msg(msg, ans, sizeof ans)));
    run_ms(now_ms, 5000);
    size_t n = mac_build_broadcast(&key, f, sizeof f, false, 0x71, dev, 0x7001, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    run_ms(now_ms, 12000); /* past the 10 s hold-off after an advertisement */
    link_tx_minute(&mn);

    unsigned want_n[TXK_COUNT]   = {0};
    uint32_t want_air[TXK_COUNT] = {0}, all = 0;
    for (unsigned i = r0; i < n_rep; i++) {
        if (rep_log[i].air_us != 0) {
            enum txkind k = rep_kind[i];
            want_n[k]++;
            want_air[k] += rep_log[i].air_us;
            all += rep_log[i].air_us;
        }
    }
    CHECK_EQ(mn.n[TXK_SRV_REQ], 1);
    CHECK_EQ(mn.n[TXK_SRV_ANS], 1);
    CHECK_EQ(mn.n[TXK_RA_SOLICITED], 1);
    CHECK(mn.n[TXK_RA_PERIODIC] <= 1); /* the first after the key, if a device was heard */
    CHECK_EQ(mn.n[TXK_OTHER], 0);
    CHECK_EQ(mn.retry_n, 0);
    CHECK(all > 0);
    for (unsigned k = 0; k < TXK_COUNT; k++) {
        CHECK_EQ(mn.n[k], want_n[k]);
        CHECK_EQ(mn.air_us[k], want_air[k]);
    }
    link_tx_minute(&mn); /* taken: cleared */
    CHECK_EQ(mn.n[TXK_SRV_REQ], 0);
    CHECK_EQ(mn.air_us[TXK_RA_SOLICITED], 0);
    auto_ack = NULL;
}

/* --- ICMPv6 for our own addresses (#88) ---------------------------------------- */
/* fe80:: (ctx0 false) or aaaa:: plus the IID of wire. */
static void ip_of(const uint8_t wire[8], bool ctx0, uint8_t out[16]) {
    memset(out, 0, 16);
    out[0] = ctx0 ? 0xAA : 0xFE;
    out[1] = ctx0 ? 0xAA : 0x80;
    lowpan_iid_from_wire(wire, out + 8);
}

/* The Neighbor Solicitation src broadcasts for our fe80:: address, as the
 * 2026-12-15 joiner did (IPHC 7b 39, to ff02::1:ffXX:XXXX), with its source
 * link-layer option. */
static size_t ns_pkt(uint8_t *p, const uint8_t *src, const uint8_t *target_wire) {
    uint8_t s16[16], t16[16], g[16] = {0xFF, 0x02};
    ip_of(src, false, s16);
    ip_of(target_wire, false, t16);
    g[11]    = 0x01;
    g[12]    = 0xFF;
    memcpy(g + 13, t16 + 13, 3);
    size_t i = 0;
    p[i++]   = 0x7B;
    p[i++]   = 0x39;
    p[i++]   = 58;
    p[i++]   = 0x02;
    memcpy(p + i, g + 11, 5);
    i += 5;
    uint8_t *m = p + i;
    memset(m, 0, 40);
    m[0] = 135;
    memcpy(m + 8, t16, 16);
    m[24] = 1;
    m[25] = 2;
    for (unsigned k = 0; k < 8; k++) {
        m[26 + k] = src[7 - k];
    }
    uint16_t c = lowpan_icmp6_checksum(s16, g, m, 40);
    m[2]       = (uint8_t)(c >> 8);
    m[3]       = (uint8_t)c;
    return i + 40;
}

/* The Neighbor Advertisement in the Data frame f (len bytes) under k: to
 * dst, from us, for our fe80:: address. */
static void check_na(const uint8_t *f, size_t len, const struct ccm_key *k, const uint8_t *dst) {
    static uint8_t  body[MAC_FRAME_MAX];
    struct mac_data d;
    CHECK_EQ(mac_open_data(k, f, len, body, sizeof body, &d), MAC_OPEN_OK);
    CHECK_MEM(d.dst, dst, 8);
    CHECK_EQ(d.dgram_len, 43);
    if (d.dgram_len != 43) {
        return;
    }
    uint8_t self[16], to[16];
    ip_of(own, false, self);
    ip_of(dst, false, to);
    CHECK_EQ(d.dgram[0], 0x7B); /* hop limit 255 */
    CHECK_EQ(d.dgram[1], 0x33);
    CHECK_EQ(d.dgram[2], 58);
    CHECK_EQ(d.dgram[3], 136);
    CHECK_EQ(d.dgram[7], 0xE0); /* R, S, O */
    CHECK_MEM(d.dgram + 11, self, 16);
    CHECK_EQ(d.dgram[27], 2); /* target link-layer address: our EUI-64 */
    CHECK_EQ(d.dgram[28], 2);
    for (unsigned i = 0; i < 8; i++) {
        CHECK_EQ(d.dgram[29 + i], own[7 - i]);
    }
    CHECK_EQ(lowpan_icmp6_checksum(self, to, d.dgram + 3, 40), 0);
}

/* The link's notes waiting, the last one into last (if any). */
static unsigned drain_notes(char *last, size_t cap) {
    char     t[LINK_NOTE_MAX];
    unsigned k = 0;
    while (link_note_next(t, sizeof t)) {
        CHECK(strlen(t) < LINK_NOTE_MAX - 1u);
        CHECK(strlen(t) < 189u - 20u); /* a log line, with its prefix */
        snprintf(last, cap, "%s", t);
        k++;
    }
    return k;
}

/* #88 (a), (c): a solicitation for our address from a device of our
 * network gets a unicast advertisement under the network key; one from the
 * window's joiner under the pairing key gets it under the pairing key; an
 * echo request to us gets its reply; a copy while the answer waits gets
 * none; a solicitation for another node, under a wrong key, or from a
 * stranger under the pairing key gets nothing; everything is counted. */
static void test_icmp_link(uint32_t *now_ms) {
    static uint8_t f[MAC_FRAME_MAX], p[MAC_FRAME_MAX];
    char           last[LINK_NOTE_MAX] = "";
    link_init(own);
    sim_pan = MAC_PAN_TADO;
    link_set_key(sim_pan, v_key.p, 95000, UINT32_MAX);
    run_ms(now_ms, 2000);
    drain_notes(last, sizeof last);

    /* A device of our network (it holds the key) broadcasts the
     * solicitation: one advertisement, to it, on its next sample. */
    size_t pl = ns_pkt(p, dev, own);
    size_t n  = mac_build_broadcast(&key, f, sizeof f, false, 0x11, dev, 0x9001, p, pl);
    n_data_log  = 0; /* the log holds 16 */
    unsigned nd = 0;
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    CHECK_EQ(link_stats()->ns_own, 1);
    CHECK_EQ(link_stats()->na_queued, 1);
    CHECK_EQ(drain_notes(last, sizeof last), 1);
    CHECK(strstr(last, "neighbor solicitation for our fe80:: address: advertisement queued") != NULL);
    /* Asked again while it waits: no second copy. */
    n = mac_build_broadcast(&key, f, sizeof f, false, 0x12, dev, 0x9002, p, pl);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    CHECK_EQ(link_stats()->ns_own, 2);
    CHECK_EQ(link_stats()->na_queued, 1);
    CHECK_EQ(link_stats()->icmp_copy, 1);
    drain_notes(last, sizeof last);
    CHECK(strstr(last, "still queued") != NULL);
    auto_ack = dev;
    n_rep    = 0;
    run_ms(now_ms, 3000);
    CHECK(n_data_log > nd);
    if (n_data_log > nd) {
        check_na(data_log[nd], data_log_len[nd], &key, dev);
    }
    CHECK_EQ(link_stats()->icmp_delivered, 1);
    CHECK_EQ(rep_kind[0], TXK_ICMP);
    drain_notes(last, sizeof last);
    CHECK(strstr(last, "delivered") != NULL);
    /* Once it has gone, a new solicitation gets a new one. */
    n = mac_build_broadcast(&key, f, sizeof f, false, 0x13, dev, 0x9003, p, pl);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    CHECK_EQ(link_stats()->na_queued, 2);
    run_ms(now_ms, 3000);
    CHECK_EQ(link_stats()->icmp_delivered, 2);

    /* Unicast to us in a Data frame (IPHC 7b 33, to our fe80::): the same. */
    uint8_t s16[16], self[16];
    ip_of(dev, false, s16);
    ip_of(own, false, self);
    uint8_t u[27] = {0x7B, 0x33, 58, 135};
    memcpy(u + 3 + 8, self, 16);
    uint16_t c = lowpan_icmp6_checksum(s16, self, u + 3, 24);
    u[5]       = (uint8_t)(c >> 8);
    u[6]       = (uint8_t)c;
    n          = mac_build_data(&key, f, sizeof f, false, 0x14, own, dev, 0x9004, u, sizeof u);
    n_data_log = 0;
    nd         = 0;
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK_EQ(link_stats()->na_queued, 3);
    run_ms(now_ms, 3000);
    CHECK(n_data_log > nd);
    if (n_data_log > nd) {
        check_na(data_log[nd], data_log_len[nd], &key, dev);
    }
    CHECK_EQ(link_uplink_peek(f, sizeof f), 0); /* nothing of it to the server */

    /* An echo request to our fe80:: address: the reply. */
    uint8_t e[14] = {0x7A, 0x33, 58, 128, 0, 0, 0, 0x40, 0x40, 0x07, 0x08, 1, 2, 3};
    c             = lowpan_icmp6_checksum(s16, self, e + 3, 11);
    e[5]          = (uint8_t)(c >> 8);
    e[6]          = (uint8_t)c;
    n             = mac_build_data(&key, f, sizeof f, false, 0x15, own, dev, 0x9005, e, sizeof e);
    n_data_log = 0;
    nd            = 0;
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_NOT_RELAYED);
    CHECK_EQ(link_stats()->echo_own, 1);
    CHECK_EQ(link_stats()->echo_queued, 1);
    run_ms(now_ms, 3000);
    CHECK(n_data_log > nd);
    if (n_data_log > nd) {
        static uint8_t  body[MAC_FRAME_MAX];
        struct mac_data d;
        CHECK_EQ(mac_open_data(&key, data_log[nd], data_log_len[nd], body, sizeof body, &d),
                 MAC_OPEN_OK);
        CHECK_EQ(d.dgram_len, sizeof e);
        CHECK_EQ(d.dgram[3], 129);
        CHECK_MEM(d.dgram + 7, e + 7, sizeof e - 7u);
        CHECK_EQ(lowpan_icmp6_checksum(self, s16, d.dgram + 3, 11), 0);
    }
    auto_ack = NULL;

    /* Not ours to answer: another node's address; a wrong key; a stranger
     * under the pairing key without a window. Nothing queued, nothing
     * counted as ours. */
    uint32_t ns = link_stats()->ns_own, q = link_stats()->na_queued;
    pl          = ns_pkt(p, dev, joiner);
    n           = mac_build_broadcast(&key, f, sizeof f, false, 0x16, dev, 0x9006, p, pl);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    struct ccm_key wrong;
    ccm_set_key(&wrong, v_key2.p);
    pl = ns_pkt(p, dev, own);
    n  = mac_build_broadcast(&wrong, f, sizeof f, false, 0x17, dev, 0x9007, p, pl);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_MIC_FAIL);
    ccm_set_key(&pk, pair_static_key);
    n = mac_build_broadcast(&pk, f, sizeof f, false, 0x18, joiner, 0x9008, p, pl);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_MIC_FAIL);
    CHECK_EQ(link_stats()->ns_own, ns);
    CHECK_EQ(link_stats()->na_queued, q);
    CHECK_EQ(drain_notes(last, sizeof last) >= 1u, true); /* the answers' ends only */
    CHECK(strstr(last, "neighbor solicitation") == NULL);

    /* In a window: the joiner's solicitation under the pairing key (before
     * it has our key) gets the advertisement under the pairing key, a
     * window frame; a stranger's is not even tried. */
    uint8_t rnd[PAIR_RAND_LEN];
    memset(rnd, 0x33, sizeof rnd);
    CHECK(link_pair_open(NULL, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
    beacon_to(joiner, 0x50, *now_ms);
    pl = ns_pkt(p, joiner, own);
    n  = mac_build_broadcast(&pk, f, sizeof f, false, 0x19, stranger, 0x9009, p, pl);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_MIC_FAIL);
    n = mac_build_broadcast(&pk, f, sizeof f, false, 0x1A, joiner, 0x900A, p, pl);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
    CHECK_EQ(link_stats()->na_queued, q + 1u);
    CHECK_EQ(csl_pairing_jobs(), 1); /* a window frame: it goes with the window */
    drain_notes(last, sizeof last);
    CHECK(strstr(last, "pairing key: advertisement queued") != NULL);
    n_data_log = 0;
    nd = 0;
    run_ms(now_ms, 2500);
    CHECK(n_data_log > nd);
    if (n_data_log > nd) {
        check_na(data_log[nd], data_log_len[nd], &pk, joiner);
    }
    link_pair_close();
    run_ms(now_ms, 12000);
    CHECK(!link_pair_frames_queued());

    /* The 2026-12-15 case: the joiner took our key from the fallback
     * d/pair and asks for our address under the network key. It is no
     * member yet and has no anchor, and the hour is between the 24 s and
     * the 27 s class: its advertisement still goes (27 s class during its
     * exchange), under the network key. */
    CHECK(link_pair_open(NULL, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
    beacon_to(joiner, 0x51, *now_ms);
    sim_csl_airtime_us = (AIRTIME_ADMIT_LOW_US + AIRTIME_ADMIT_HIGH_US) / 2u; /* 25.5 s */
    n  = mac_build_broadcast(&key, f, sizeof f, false, 0x1B, joiner, 0x900B, p, pl);
    n_data_log = 0;
    nd = 0;
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    CHECK_EQ(link_stats()->na_queued, q + 2u);
    CHECK_EQ(csl_pairing_jobs(), 0);
    run_ms(now_ms, 2500);
    CHECK(n_data_log > nd);
    if (n_data_log > nd) {
        check_na(data_log[nd], data_log_len[nd], &key, joiner);
    }
    /* Outside its exchange the same device's goes in the 24 s class: it
     * waits. */
    link_pair_close();
    run_ms(now_ms, 12000);
    n  = mac_build_broadcast(&key, f, sizeof f, false, 0x1C, joiner, 0x900C, p, pl);
    n_data_log = 0;
    nd = 0;
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    run_ms(now_ms, 5000);
    CHECK_EQ(n_data_log, nd);
    sim_csl_airtime_us = 0;
    run_ms(now_ms, 15000); /* the next look admits it */
    CHECK(n_data_log > nd);
    drain_notes(last, sizeof last);
}

/* #88 (b): a joiner that takes the beacon but sends no Router
 * Solicitation (the 2026-12-15 real device, not factory-reset) gets the
 * advertisement pair before the fallback d/pair, so that it learns our
 * link-layer address; d/pair goes once both copies have gone. With the
 * solicitation, d/pair waits for the pair it asked for. */
static void test_ra_before_dpair_link(uint32_t *now_ms) {
    static uint8_t       f[MAC_FRAME_MAX];
    static const uint8_t rs[] = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    char                 last[LINK_NOTE_MAX] = "";
    uint8_t              rnd[PAIR_RAND_LEN];
    memset(rnd, 0x21, sizeof rnd);
    ccm_set_key(&pk, pair_static_key);
    link_init(own);
    sim_pan = MAC_PAN_TADO;
    link_set_key(sim_pan, v_key.p, 97000, UINT32_MAX);
    run_ms(now_ms, 2000);
    for (unsigned k = 0; k < 2u; k++) {
        CHECK(link_pair_open(NULL, v_key.p, rnd, *now_ms, PAIR_WINDOW_MS));
        n_rep = 0;
        /* None at the window's opening (#75); the 10 s hold-off after the
         * last advertisement passes. */
        run_ms(now_ms, 12000);
        CHECK_EQ(n_rep, 0);
        drain_notes(last, sizeof last);
        uint32_t before = link_stats()->ra_before_dpair, pairs = pair_stats()->ra_pairs;
        beacon_to(joiner, (uint8_t)(0x60 + k), *now_ms);
        if (k == 1u) {
            size_t n = mac_build_broadcast(
                &pk, f, sizeof f, false, (uint8_t)(0x70 + k), joiner, 0xA000u + k, rs, sizeof rs);
            CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_PAIRING);
        }
        run_ms(now_ms, (k ? PAIR_DPAIR_DELAY_MS : PAIR_DPAIR_FALLBACK_MS) - 1000u);
        CHECK_EQ(reports_of(TEST_ID_DPAIR, 0, NULL, 0), 0);
        run_ms(now_ms, 6000);
        /* The pair's two reports, then d/pair's first. */
        int ra1 = -1, ra2 = -1, dp = -1;
        for (unsigned i = 0; i < n_rep; i++) {
            if (rep_log[i].id == 0xFFFFu && rep_kind[i] == TXK_RA_PAIR) {
                if (ra1 < 0) {
                    ra1 = (int)i;
                } else if (ra2 < 0) {
                    ra2 = (int)i;
                }
            }
            if (rep_log[i].id == TEST_ID_DPAIR && dp < 0) {
                dp = (int)i;
            }
        }
        CHECK(ra1 >= 0 && ra2 > ra1 && dp > ra2);
        CHECK_EQ(pair_stats()->ra_pairs, pairs + 1u);
        CHECK_EQ(link_stats()->ra_before_dpair, before + (k == 0u ? 1u : 0u));
        if (k == 0u) {
            CHECK(drain_notes(last, sizeof last) >= 1u);
            /* the note came right when the pair was queued */
        }
        link_pair_close();
        run_ms(now_ms, 12000);
        CHECK(!link_pair_frames_queued());
    }
}

/* A Router Solicitation of src from its fe80:: address to ff02::2 with a
 * correct checksum (the link tests' others carry none). */
static size_t rs_pkt(uint8_t p[12], const uint8_t *src) {
    static const uint8_t rs0[12] = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    uint8_t              s16[16], all_r[16] = {0xFF, 0x02};
    all_r[15] = 2;
    ip_of(src, false, s16);
    memcpy(p, rs0, 12);
    uint16_t c = lowpan_icmp6_checksum(s16, all_r, p + 4, 8);
    p[6]       = (uint8_t)(c >> 8);
    p[7]       = (uint8_t)c;
    return 12;
}

/* #73 (C2): a member with an anchor that solicits gets the advertisement
 * on a short train to it, not the 1 s broadcast; it is watched: no second
 * solicitation within 60 s is VERIFIED, one sooner brings the broadcast;
 * no anchor, not a member, a second solicitor within 10 s, a failed one:
 * the broadcast; three not taken in a row turn unicast off. */
static void test_ra_unicast(uint32_t *now_ms) {
    static uint8_t       f[MAC_FRAME_MAX], p[16];
    static const uint8_t coap[] = {0x40, 0x01, 0x22, 0x33, 0xB1, 's'};
    static const uint8_t devb[8] = {0xA1, 0xA2, 0xA3, 0xA4, 0xA6, 0xC5, 0x1B, 0x00};
    static const uint8_t gw[4]   = {192, 168, 1, 1};
    char                 last[LINK_NOTE_MAX] = "";
    link_init(own);
    sim_pan = MAC_PAN_TADO;
    link_set_key(sim_pan, v_key.p, 99000, UINT32_MAX);
    link_set_router(0x0101A8C0u, 0x0101A8C0u);
    CHECK(!link_stats()->ra_uni_off);
    /* dev is a member (its uplink), with an anchor; devb a member too. */
    size_t n = uplink_frame(f, 0x41, own, coap, sizeof coap);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_FORWARDED);
    link_uplink_pop();
    uint8_t ll[16];
    relay_ipv6_from_wire(devb, ll);
    link_member_add(ll + 8, *now_ms);
    run_ms(now_ms, 15000); /* the first advertisement after the key */
    csl_anchor_store(dev, 100, now_us);
    csl_anchor_store(devb, 300, now_us);
    drain_notes(last, sizeof last);
    auto_ack = dev;

    /* Its solicitation: a unicast advertisement on its short train, no
     * broadcast. */
    struct link_stats st = *link_stats();
    unsigned          b0 = n_bcast;
    n_data_log           = 0;
    n_rep                = 0;
    n = mac_build_broadcast(&key, f, sizeof f, false, 0x42, dev, 0xB001, p, rs_pkt(p, dev));
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    CHECK_EQ(link_stats()->ra_uni_queued, st.ra_uni_queued + 1u);
    CHECK_EQ(drain_notes(last, sizeof last), 1);
    CHECK(strstr(last, "unicast advertisement queued") != NULL);
    /* Asked again while it is on its way: nothing more. */
    n = mac_build_broadcast(&key, f, sizeof f, false, 0x43, dev, 0xB002, p, rs_pkt(p, dev));
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    run_ms(now_ms, 12000);
    CHECK_EQ(n_bcast, b0);
    CHECK_EQ(n_data_log, 1);
    static uint8_t  body[MAC_FRAME_MAX];
    struct mac_data d;
    CHECK_EQ(mac_open_data(&key, data_log[0], data_log_len[0], body, sizeof body, &d), MAC_OPEN_OK);
    CHECK_MEM(d.dst, dev, 8);
    uint8_t want[LOWPAN_RA_UNICAST_LEN];
    CHECK_EQ(lowpan_build_ra_to(want, sizeof want, own, dev, gw, gw), LOWPAN_RA_UNICAST_LEN);
    CHECK_EQ(d.dgram_len, LOWPAN_RA_UNICAST_LEN);
    CHECK_MEM(d.dgram, want, LOWPAN_RA_UNICAST_LEN);
    CHECK(n_rep >= 1);
    CHECK(rep_log[0].anchored && rep_log[0].wake_frames < 40);
    CHECK_EQ(rep_kind[0], TXK_RA_UNICAST);
    CHECK_EQ(link_stats()->ra_uni_delivered, st.ra_uni_delivered + 1u);
    CHECK_EQ(link_stats()->ra_queued, st.ra_queued); /* no broadcast queued */
    /* 60 s without another solicitation of it: VERIFIED. */
    run_ms(now_ms, 50000);
    CHECK_EQ(link_stats()->ra_uni_verified, st.ra_uni_verified + 1u);
    drain_notes(last, sizeof last);
    CHECK(strstr(last, "VERIFIED") != NULL);

    /* Again, and it solicits again 5 s after the delivery: not taken, the
     * broadcast goes. */
    st = *link_stats();
    b0 = n_bcast;
    n  = mac_build_broadcast(&key, f, sizeof f, false, 0x44, dev, 0xB003, p, rs_pkt(p, dev));
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    run_ms(now_ms, 5000);
    CHECK_EQ(link_stats()->ra_uni_delivered, st.ra_uni_delivered + 1u);
    n = mac_build_broadcast(&key, f, sizeof f, false, 0x45, dev, 0xB004, p, rs_pkt(p, dev));
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    CHECK_EQ(link_stats()->ra_uni_again, st.ra_uni_again + 1u);
    run_ms(now_ms, 12000);
    CHECK_EQ(n_bcast, b0 + 1u);
    CHECK_EQ(link_stats()->ra_queued, st.ra_queued + 1u);
    drain_notes(last, sizeof last);

    /* No anchor: the broadcast. Not a member (a stranger with an anchor):
     * the broadcast. */
    st = *link_stats();
    b0 = n_bcast;
    csl_anchor_forget(dev);
    n = mac_build_broadcast(&key, f, sizeof f, false, 0x46, dev, 0xB005, p, rs_pkt(p, dev));
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    run_ms(now_ms, 12000);
    CHECK_EQ(link_stats()->ra_uni_queued, st.ra_uni_queued);
    CHECK_EQ(link_stats()->ra_uni_no_anchor, st.ra_uni_no_anchor + 1u);
    CHECK_EQ(n_bcast, b0 + 1u);
    csl_anchor_store(stranger, 200, now_us);
    n = mac_build_broadcast(&key, f, sizeof f, false, 0x47, stranger, 0xB006, p,
                            rs_pkt(p, stranger));
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    run_ms(now_ms, 12000);
    CHECK_EQ(link_stats()->ra_uni_queued, st.ra_uni_queued);
    CHECK_EQ(n_bcast, b0 + 2u);
    /* Without a correct checksum (the other tests' solicitations): the
     * broadcast. */
    csl_anchor_store(dev, 100, now_us);
    static const uint8_t rs0[] = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    n = mac_build_broadcast(&key, f, sizeof f, false, 0x48, dev, 0xB007, rs0, sizeof rs0);
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    run_ms(now_ms, 12000);
    CHECK_EQ(link_stats()->ra_uni_queued, st.ra_uni_queued);
    CHECK_EQ(n_bcast, b0 + 3u);

    /* Two members within 10 s: the first gets its unicast, the second the
     * broadcast. */
    run_ms(now_ms, 12000);
    st = *link_stats();
    b0 = n_bcast;
    n  = mac_build_broadcast(&key, f, sizeof f, false, 0x49, dev, 0xB008, p, rs_pkt(p, dev));
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    run_ms(now_ms, 3000);
    n = mac_build_broadcast(&key, f, sizeof f, false, 0x4A, devb, 0xB009, p, rs_pkt(p, devb));
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    run_ms(now_ms, 12000);
    CHECK_EQ(link_stats()->ra_uni_queued, st.ra_uni_queued + 1u);
    CHECK_EQ(link_stats()->ra_uni_crowd, st.ra_uni_crowd + 1u);
    CHECK_EQ(n_bcast, b0 + 1u);
    run_ms(now_ms, 60000);

    /* A failed one (no ACK): the broadcast follows. */
    auto_ack = NULL;
    st       = *link_stats();
    b0       = n_bcast;
    n = mac_build_broadcast(&key, f, sizeof f, false, 0x4B, dev, 0xB00A, p, rs_pkt(p, dev));
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    run_ms(now_ms, 20000);
    CHECK_EQ(link_stats()->ra_uni_failed, st.ra_uni_failed + 1u);
    CHECK_EQ(n_bcast, b0 + 1u);
    drain_notes(last, sizeof last);

    /* Not taken three times in a row: off until reboot; then every
     * solicitation gets the broadcast. */
    auto_ack = dev;
    for (unsigned k = 0; k < 3u; k++) {
        csl_anchor_store(dev, 100, now_us);
        run_ms(now_ms, 12000);
        n = mac_build_broadcast(&key, f, sizeof f, false, (uint8_t)(0x50 + 2 * k), dev,
                                0xB010u + 2u * k, p, rs_pkt(p, dev));
        CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
        run_ms(now_ms, 4000);
        n = mac_build_broadcast(&key, f, sizeof f, false, (uint8_t)(0x51 + 2 * k), dev,
                                0xB011u + 2u * k, p, rs_pkt(p, dev));
        CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
        drain_notes(last, sizeof last); /* as the radio task does after each frame */
    }
    CHECK(link_stats()->ra_uni_off);
    CHECK(strstr(last, "OFF until reboot") != NULL);
    st = *link_stats();
    run_ms(now_ms, 12000);
    n = mac_build_broadcast(&key, f, sizeof f, false, 0x60, dev, 0xB020, p, rs_pkt(p, dev));
    CHECK_EQ(link_on_frame(f, n, true, now_us, *now_ms), LINK_RX_BROADCAST);
    CHECK_EQ(link_stats()->ra_uni_queued, st.ra_uni_queued);
    run_ms(now_ms, 12000);
    auto_ack = NULL;
    drain_notes(last, sizeof last);
}

static void test_from_network(void) {
    static const bool want[LINK_RX_COUNT] = {
        [LINK_RX_BAD_CRC]       = false,
        [LINK_RX_ACK_TAKEN]     = true,
        [LINK_RX_ACK_OTHER]     = false,
        [LINK_RX_FORWARDED]     = true,
        [LINK_RX_HELD]          = true,
        [LINK_RX_DUPLICATE]     = true,
        [LINK_RX_NOT_RELAYED]   = true,
        [LINK_RX_DROPPED]       = true,
        [LINK_RX_NOT_FOR_US]    = false,
        [LINK_RX_NO_KEY]        = false,
        [LINK_RX_MIC_FAIL]      = false,
        [LINK_RX_BROADCAST]     = true,
        [LINK_RX_BEACON_REQ]    = false,
        [LINK_RX_BEACON_ANSWER] = false,
        [LINK_RX_PAIRING]       = false,
        [LINK_RX_PAIRED]        = true,
        [LINK_RX_EXTUI]         = true,
        [LINK_RX_OTHER]         = false,
    };
    _Static_assert(LINK_RX_OTHER + 1 == LINK_RX_COUNT, "a row for every link_rx");
    for (int r = 0; r < LINK_RX_COUNT; r++) {
        CHECK_EQ(link_rx_from_network((enum link_rx)r), want[r]);
    }
    CHECK(!link_rx_from_network(LINK_RX_COUNT));
}

int main(void) {
    static const uint8_t coap[] = {0x44, 0x02, 0x12, 0x34, 1, 2, 3, 4, 0xB1, 's', 0xFF, 7};
    static uint8_t       f[MAC_FRAME_MAX], msg[RELAY_MSG_MAX], out[RELAY_MSG_MAX];
    uint32_t             now_ms = 5000;
    ccm_set_key(&key, v_key.p);

    /* No identity: nothing is taken. */
    link_init(NULL);
    CHECK(!link_ready());
    CHECK(link_own() == NULL);
    size_t n = uplink_frame(f, 1, own, coap, sizeof coap);
    CHECK_EQ(link_on_frame(f, n, true, now_us, now_ms), LINK_RX_OTHER);

    /* Identity but no key: frames for us are seen and left alone; a server
     * message is refused; nothing is queued for the air. */
    link_init(own);
    CHECK(!link_ready());
    CHECK_MEM(link_own(), own, 8);
    CHECK_EQ(link_on_frame(f, n, true, now_us, now_ms), LINK_RX_NO_KEY);
    CHECK_EQ(link_uplink_peek(out, sizeof out), 0);
    size_t m = downlink_msg(msg, coap, sizeof coap);
    CHECK(link_downlink_put(msg, m));
    run_ms(&now_ms, 3000);
    CHECK_EQ(link_stats()->down_refused, 1);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);
    CHECK_EQ(n_wake + n_data + n_bcast, 0);

    /* No key: no copy for GET d/rfkey (#59). */
    uint8_t nk[16];
    CHECK(!link_net_key(nk));

    /* A record's PAN that no network may have (#43): no key is set, and
     * none is handed out. */
    link_set_key(0xFFFFu, v_key.p, 500, UINT32_MAX);
    CHECK(!link_ready());
    CHECK(!link_net_key(nk));
    CHECK_EQ(link_on_frame(f, n, true, now_us, now_ms), LINK_RX_NO_KEY);
    link_set_key(0xFFFEu, v_key.p, 500, UINT32_MAX);
    CHECK(!link_ready());

    /* With the key: the uplink is queued for the server with its header. */
    link_set_key(MAC_PAN_TADO, v_key.p, 500, UINT32_MAX);
    CHECK(link_ready());
    CHECK(link_net_key(nk));
    CHECK_MEM(nk, v_key.p, 16);
    CHECK_EQ(link_counter(), 500);
    CHECK(link_uplink_room());
    CHECK_EQ(link_on_frame(f, n, true, now_us, now_ms), LINK_RX_FORWARDED);
    size_t l = link_uplink_peek(out, sizeof out);
    CHECK_EQ(l, RELAY_HDR_LEN + sizeof coap);
    struct relay_frame rf;
    CHECK(relay_frame_parse(out, l, &rf));
    CHECK_EQ(rf.direction, RELAY_DIR_UP);
    CHECK_EQ(rf.port, 40001);
    CHECK_MEM(rf.coap, coap, sizeof coap);
    /* field_a/b/c 3 / 2 / 5, as the stock bridge relays (P8.2 capture B, #55). */
    CHECK_EQ(out[19] << 8 | out[20], 3);
    CHECK_EQ(out[21], 2);
    CHECK_EQ(out[24] << 8 | out[25], 5);
    uint8_t ip[16];
    relay_ipv6_from_wire(dev, ip);
    CHECK_MEM(rf.ipv6, ip, 16);
    link_uplink_pop();
    CHECK_EQ(link_uplink_peek(out, sizeof out), 0);

    /* The same frame again, a bad CRC, another destination, a wrong key. */
    CHECK_EQ(link_on_frame(f, n, true, now_us, now_ms + 100), LINK_RX_DUPLICATE);
    CHECK_EQ(link_on_frame(f, n, false, now_us, now_ms), LINK_RX_BAD_CRC);
    static const uint8_t other[8] = {9, 9, 9, 9, 9, 0xC5, 0x1B, 0x00};
    size_t               n2       = uplink_frame(f, 2, other, coap, sizeof coap);
    CHECK_EQ(link_on_frame(f, n2, true, now_us, now_ms), LINK_RX_NOT_FOR_US);
    struct ccm_key wrong;
    ccm_set_key(&wrong, v_key2.p);
    uint8_t dg[LOWPAN_FRAME_MAX];
    size_t  dl = lowpan_build_udp_ll(dg, sizeof dg, dev, own, 1, 5683, coap, sizeof coap);
    n2         = mac_build_data(&wrong, f, sizeof f, false, 3, own, dev, 1, dg, dl);
    CHECK_EQ(link_on_frame(f, n2, true, now_us, now_ms), LINK_RX_MIC_FAIL);
    CHECK_EQ(link_uplink_peek(out, sizeof out), 0);
    /* Frames that are nobody's business here. */
    uint8_t a[MAC_ACK_LEN];
    mac_build_enh_ack(a, 1, own, dev, 0);
    CHECK_EQ(link_on_frame(a, sizeof a, true, now_us, now_ms), LINK_RX_ACK_OTHER);
    static const uint8_t req[27] = {0x0B, 0xE8};
    CHECK_EQ(link_on_frame(req, sizeof req, true, now_us, now_ms), LINK_RX_BEACON_REQ);

    /* The uplink queue fills: room is refused before a frame would be lost. */
    unsigned stored = 0, calls0 = dl_calls;
    for (unsigned i = 0; i < 200 && link_uplink_room(); i++) {
        n = uplink_frame(f, (uint8_t)(10 + i), own, coap, sizeof coap);
        CHECK_EQ(link_on_frame(f, n, true, now_us, now_ms), LINK_RX_FORWARDED);
        stored++;
    }
    CHECK(stored > 20 && stored < 200);
    CHECK(!link_uplink_room());
    CHECK_EQ(dl_calls, calls0 + stored); /* every uplink queued, to the device list */
    unsigned drained = 0;
    while (link_uplink_peek(out, sizeof out) != 0) {
        link_uplink_pop();
        drained++;
    }
    CHECK_EQ(drained, stored);
    CHECK(link_uplink_room());

    /* A server message becomes a job and goes out: a train, then the frame. */
    m = downlink_msg(msg, coap, sizeof coap);
    CHECK(link_downlink_put(msg, m));
    link_poll(now_ms, 0);
    CHECK_EQ(link_stats()->down_queued, 1);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL - 1);
    run_ms(&now_ms, 200);
    CHECK(n_wake > 20);
    /* More than the job pool holds: the rest waits in the queue, in order. */
    for (unsigned i = 0; i < CSL_JOB_POOL + 8u; i++) {
        CHECK(link_downlink_put(msg, m));
    }
    link_poll(now_ms, 0);
    CHECK_EQ(csl_free_jobs(), 0);
    CHECK_EQ(link_stats()->down_queued, 1 + CSL_JOB_POOL - 1);
    CHECK_EQ(link_stats()->down_full, 0);

    /* Router Advertisement: after a Router Solicitation, with the gateway
     * and DNS addresses the net task gave. A new key drops what was queued. */
    link_set_key(MAC_PAN_TADO, v_key.p, 900, UINT32_MAX);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);
    n_bcast = 0;
    link_set_router(0x0101A8C0u, 0x0101A8C0u); /* 192.168.1.1 as stored in memory */
    static const uint8_t rs[] = {0x7B, 0x3B, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    n = mac_build_broadcast(&key, f, sizeof f, false, 7, dev, 3, rs, sizeof rs);
    CHECK_EQ(link_on_frame(f, n, true, now_us, now_ms), LINK_RX_BROADCAST);
    CHECK_EQ(link_stats()->rs_seen, 1);
    run_ms(&now_ms, 3000);
    CHECK_EQ(n_bcast, 1);
    uint8_t body[MAC_FRAME_MAX];
    size_t  bl = 0;
    CHECK_EQ(mac_open(&key, last_bcast, last_bcast_len, body, sizeof body, &bl), MAC_OPEN_OK);
    CHECK_EQ(bl, 2 + LOWPAN_RA_LEN);
    uint8_t              want[LOWPAN_RA_LEN];
    static const uint8_t gw[4] = {192, 168, 1, 1};
    CHECK_EQ(lowpan_build_ra(want, sizeof want, own, gw, gw), LOWPAN_RA_LEN);
    CHECK_MEM(body + 2, want, LOWPAN_RA_LEN);
    /* The periodic ones follow 600-900 s apart (#74) while a device is
     * around: the solicited one, then one 612 s later (rnd 12345), none
     * before 600 s. */
    run_ms(&now_ms, 597000);
    CHECK_EQ(n_bcast, 1);
    run_ms(&now_ms, 103000);
    CHECK_EQ(n_bcast, 2);
    /* With no device heard for 30 minutes they stop. */
    run_ms(&now_ms, 1800000);
    unsigned before = n_bcast;
    run_ms(&now_ms, 1300000);
    CHECK_EQ(n_bcast, before);

    test_pairing(&now_ms);
    test_ra_collapse(&now_ms);
    test_repair_anchor(&now_ms);
    test_several_joiners(&now_ms);
    test_dpair_list_full(&now_ms);
    test_from_network();
    test_zone(&now_ms);
    test_member_add(&now_ms);
    test_extui_link(&now_ms);
    test_zone_relay_link(&now_ms);
    test_review65_link(&now_ms);
    test_tx_kinds(&now_ms);
    test_ra_admission(&now_ms);
    test_pair_jobs_end_with_window(&now_ms);
    test_icmp_link(&now_ms);
    test_ra_before_dpair_link(&now_ms);
    test_ra_unicast(&now_ms); /* last: turns unicast advertisements off */
    return TEST_REPORT(TEST_NAME);
}
