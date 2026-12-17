/* Host test of src/link.c as a channel-26 build compiles it
 * (TXGATE_NET_ON_PROTECTED, stage P7.1; CLAUDE.md: any channel-26 transmit
 * needs the owner's approval). #65 steps 2 and 3 add nothing to such a
 * build: no z/extui request is ever queued and no zone datagram is
 * forwarded; the zone answer of step 1 stays as it was (the named spare
 * only). Built with the stand-in pairing target of provision/peer
 * (wire 0b b1 ce fa 07 c5 1b 00). */
#include "link.h"

#include "coap.h"
#include "csl.h"
#include "drv_model.h"
#include "extui.h"
#include "lowpan.h"
#include "relay.h"
#include "txgate.h"
#include "zone.h"

#include "test.h"
#include "vectors_freedo.h"

#if !TXGATE_NET_ON_PROTECTED
#error "test_link_ch26 is built as a channel-26 build"
#endif

static struct ccm_key key;
static const uint8_t  own[8]   = {0x10, 0x20, 0x30, 0x40, 0x50, 0xC5, 0x1B, 0x00};
static const uint8_t  spare[8] = {0x0b, 0xb1, 0xce, 0xfa, 0x07, 0xc5, 0x1b, 0x00};
static const uint8_t  other[8] = {0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xC5, 0x1B, 0x00};

void devlist_heard(const uint8_t ipv6[16], bool paired) {
    (void)ipv6;
    (void)paired;
}
bool devlist_room(const uint8_t ipv6[16]) {
    (void)ipv6;
    return true;
}
bool devlist_take(const uint8_t ipv6[16]) {
    (void)ipv6;
    return true;
}
uint32_t link_port_airtime_used_us(void) {
    return 0;
}

static uint64_t                  now_us = 1000000;
static unsigned                  n_data;
static uint8_t                   data_dst[8];
static const struct txgate_radio radio = {0x21, 0x32, 0x76, TXGATE_TEST_CHANNEL, 0x22, 0xF8, 0};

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
uint32_t csl_port_airtime_used_us(void) {
    return 0; /* the coordinator's admission: tests/host/test_csl.c */
}
void csl_port_listen_begin(void) {}
bool csl_port_listen_busy(void) {
    return false;
}
bool csl_port_send_cca_busy(void) {
    return false;
}
/* The driver's rules for frames of ours (tests/host/drv_model.h, #90) as
 * a channel-26 build has them, always 1 % mode: nothing refused for Toff
 * or Ton, a new transmission within PSA_TOFF_US counted as a close start,
 * and Toff never asked. */
static struct drv_model drv;
uint64_t                csl_port_tx_free_at(void) {
    CHECK(!"csl_port_tx_free_at() in a 1 % build (channel 26)");
    return 0;
}
void csl_port_report(const struct csl_report *r) {
    link_on_report(r);
}
bool csl_port_send(const uint8_t *frame, size_t len, unsigned flags) {
    CHECK_EQ(txgate_check_frame(&radio, own, MAC_PAN_TADO, frame, len, NULL, flags), TXGATE_OK);
    bool     cont  = false;
    uint32_t extra = 0;
    CHECK_EQ(drv_check(&drv, now_us, len, &cont, &extra), DRV_OK);
    drv_task_sent(&drv, now_us, len, cont);
    now_us += 4000;
    enum mac_class c = mac_classify(frame, len);
    if (c == MAC_DATA || c == MAC_DATA_PENDING) {
        n_data++;
        memcpy(data_dst, frame + 3, 8);
    }
    return true;
}

static void run_ms(uint32_t *now_ms, uint32_t ms) {
    for (uint32_t t = 0; t < ms; t++) {
        (*now_ms)++;
        now_us += 1000;
        link_poll(*now_ms, 777);
        while (csl_step() == 0) {
        }
    }
}

/* A context-0 CON PUT z/s from src: to our own address (dst NULL) or to
 * dst's own address. */
static size_t push(uint8_t *f, const uint8_t *src, const uint8_t *dst, uint8_t seq) {
    static const uint8_t tok[1] = {0x5A};
    uint8_t              c[48];
    struct coap_writer   w;
    coap_begin(&w, c, sizeof c, COAP_CON, COAP_PUT, (uint16_t)(0x4000u + seq), tok, 1);
    coap_option(&w, COAP_OPT_URI_PATH, "z", 1);
    coap_option(&w, COAP_OPT_URI_PATH, "s", 1);
    coap_option(&w, 15u, "lid=1", 5);
    static const uint8_t body[] = {0x62, 0x40, 0x01, 0x00};
    coap_payload(&w, body, sizeof body);
    uint8_t dg[LOWPAN_FRAME_MAX];
    size_t  dl;
    if (!dst) {
        dl = lowpan_build_udp_ctx0(dg, sizeof dg, src, own, 5683, 5683, c, w.len);
    } else {
        uint8_t s16[16] = {0xAA, 0xAA}, d16[16] = {0xAA, 0xAA};
        lowpan_iid_from_wire(src, s16 + 8);
        lowpan_iid_from_wire(dst, d16 + 8);
        uint16_t ck = lowpan_udp_checksum(s16, d16, 5683, 5683, c, w.len);
        dl          = 0;
        dg[dl++]    = 0x7E;
        dg[dl++]    = 0xF5;
        dg[dl++]    = 0x00;
        memcpy(dg + dl, d16 + 8, 8);
        dl += 8;
        static const uint8_t ports[4] = {0x16, 0x33, 0x16, 0x33};
        dg[dl++]                      = 0xF0;
        memcpy(dg + dl, ports, 4);
        dl += 4;
        dg[dl++] = (uint8_t)(ck >> 8);
        dg[dl++] = (uint8_t)ck;
        memcpy(dg + dl, c, w.len);
        dl += w.len;
    }
    return mac_build_data(&key, f, MAC_FRAME_MAX, false, seq, own, src, seq, dg, dl);
}

int main(void) {
    static uint8_t f[MAC_FRAME_MAX];
    uint32_t       now_ms = 1000;
    ccm_set_key(&key, v_key.p);
    link_init(own);
    link_set_key(MAC_PAN_TADO, v_key.p, 1000, UINT32_MAX);
    run_ms(&now_ms, 2000);
    /* Both devices are members, the spare heard often: no z/extui read. */
    uint8_t ll[16];
    relay_ipv6_from_wire(spare, ll);
    link_member_add(ll + 8, now_ms);
    relay_ipv6_from_wire(other, ll);
    link_member_add(ll + 8, now_ms);
    static const uint8_t up[] = {0x40, 0x02, 0x00, 0x01, 0xB1, 'x'};
    uint8_t              dg[LOWPAN_FRAME_MAX];
    size_t dl = lowpan_build_udp_ll(dg, sizeof dg, spare, own, 5683, 5683, up, sizeof up);
    size_t n  = mac_build_data(&key, f, sizeof f, false, 1, own, spare, 1, dg, dl);
    CHECK_EQ(link_on_frame(f, n, true, now_us, now_ms), LINK_RX_FORWARDED);
    link_uplink_pop();
    /* The spare's push to the other member's address: not forwarded. */
    n = push(f, spare, other, 2);
    CHECK_EQ(link_on_frame(f, n, true, now_us, now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_RELAY_OFF);
    CHECK_EQ(link_stats()->zone_fwd_queued, 0);
    CHECK_EQ(link_stats()->zone_fwd_refused, 1);
    run_ms(&now_ms, 120000);
    CHECK_EQ(n_data, 0);
    CHECK_EQ(extui_stats()->reads, 0);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);
    /* Step 1 as before: the spare's push to our own address is answered,
     * the other device's is not (not the named spare). */
    n = push(f, spare, NULL, 3);
    CHECK_EQ(link_on_frame(f, n, true, now_us, now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_QUEUED);
    n = push(f, other, NULL, 4);
    CHECK_EQ(link_on_frame(f, n, true, now_us, now_ms), LINK_RX_NOT_RELAYED);
    CHECK(link_zone_note() && link_zone_note()->verdict == ZONE_NOT_PEER);
    run_ms(&now_ms, 15000);
    CHECK(n_data >= 1u);
    CHECK_MEM(data_dst, spare, 8);
    CHECK_EQ(extui_stats()->reads, 0);

    /* #88: a Neighbor Solicitation for our address is answered for the
     * named spare only (src/txgate.h rule 6). */
    for (unsigned k = 0; k < 2u; k++) {
        const uint8_t *src = k ? spare : other;
        uint8_t        s16[16] = {0xFE, 0x80}, t16[16] = {0xFE, 0x80}, g[16] = {0xFF, 0x02};
        lowpan_iid_from_wire(src, s16 + 8);
        lowpan_iid_from_wire(own, t16 + 8);
        g[11]          = 0x01;
        g[12]          = 0xFF;
        memcpy(g + 13, t16 + 13, 3);
        uint8_t p[9 + 24] = {0x7B, 0x39, 58, 0x02, 0x01, 0xFF, t16[13], t16[14], t16[15], 135};
        memcpy(p + 9 + 8, t16, 16);
        uint16_t c = lowpan_icmp6_checksum(s16, g, p + 9, 24);
        p[11]      = (uint8_t)(c >> 8);
        p[12]      = (uint8_t)c;
        n          = mac_build_broadcast(&key, f, sizeof f, false, (uint8_t)(9 + k), src,
                                         900u + k, p, sizeof p);
        unsigned nd = n_data;
        CHECK_EQ(link_on_frame(f, n, true, now_us, now_ms), LINK_RX_BROADCAST);
        CHECK_EQ(link_stats()->ns_own, k + 1u);
        CHECK_EQ(link_stats()->na_queued, k);
        char t[LINK_NOTE_MAX];
        CHECK(link_note_next(t, sizeof t));
        CHECK(strstr(t, k ? "advertisement queued" : "not the named spare") != NULL);
        run_ms(&now_ms, 15000);
        CHECK_EQ(n_data, nd + k * CSL_ATTEMPTS);
        if (k) {
            CHECK_MEM(data_dst, spare, 8);
        }
        while (link_note_next(t, sizeof t)) {
        }
    }
    /* #73: a unicast advertisement for the named spare only; the other
     * member, anchor or not, gets the broadcast. */
    for (unsigned k = 0; k < 2u; k++) {
        const uint8_t *src = k ? spare : other;
        csl_anchor_store(src, 100, now_us);
        uint8_t s16[16] = {0xFE, 0x80}, all_r[16] = {0xFF, 0x02};
        all_r[15] = 2;
        lowpan_iid_from_wire(src, s16 + 8);
        uint8_t  rs[12] = {0x7B, 0x3B, 58, 0x02, 133};
        uint16_t c      = lowpan_icmp6_checksum(s16, all_r, rs + 4, 8);
        rs[6]           = (uint8_t)(c >> 8);
        rs[7]           = (uint8_t)c;
        run_ms(&now_ms, 12000);
        n = mac_build_broadcast(&key, f, sizeof f, false, (uint8_t)(0x20 + k), src, 950u + k, rs,
                                sizeof rs);
        CHECK_EQ(link_on_frame(f, n, true, now_us, now_ms), LINK_RX_BROADCAST);
        CHECK_EQ(link_stats()->ra_uni_queued, k);
        char t[LINK_NOTE_MAX];
        while (link_note_next(t, sizeof t)) {
        }
    }
    run_ms(&now_ms, 15000);
    return TEST_REPORT("test_link_ch26");
}
