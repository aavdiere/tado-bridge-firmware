/* Host tests for the CSL coordinator, src/csl.c (#17), against a simulated
 * radio and simulated sleeping devices: virtual time, frames with their
 * real airtime, devices that sample once a second with a clock error and
 * answer a Data frame with an Enhanced ACK. */
#include "csl.h"

#include "airtime.h"
#include "cca.h"
#include "csl_steer.h"
#include "drv_model.h"
#if RADIO_PSA && RADIO_FP_COALESCE
#include "cc110l.h" /* CC110L_FOLLOWUP_SLACK_US */
#endif
#include "txgate.h"

#include "test.h"
#include "vectors_freedo.h"

#include <stdlib.h>

/* --- Simulated radio --------------------------------------------------------- */
/* The network's PAN in every configuration here: not tado's 0xABCD, so
 * that the wake-up frames show it comes from the configuration (#43). */
#define TEST_PAN    0x4E43u
#define BYTE_US     160u /* 50 kbps */
/* From the port's call to the frame's preamble, so also the gap between
 * the wake-up frames of a train: 250 us here. The bridge's is 372-383 us on
 * the air by build (src/csl_steer.h CSL_STEER_GAP_US); test_phase() sets
 * tx_setup_us to that, so that its trains have the bridge's step. */
#define TX_SETUP_US 250u
#define ACK_TURN_US 370u /* a device answers 0.35-0.39 ms after the Data frame */
/* Wake-up frames of a fresh short train (src/csl_guard.h: 40 ms each side;
 * 3.9 ms frames here) and of a fresh wide retry (twice the guard):
 * SHORT_MIN-SHORT_MAX, WIDE_MIN-WIDE_MAX (19-23 and 40-46). */
#define SHORT_WAKES (2u * CSL_SAMPLE_GUARD_US / 3900u)
#define SHORT_MIN   (SHORT_WAKES - 1u)
#define SHORT_MAX   (SHORT_WAKES + 3u)
#define WIDE_WAKES  (2u * CSL_WIDE_GUARD_FACTOR * CSL_SAMPLE_GUARD_US / 3900u)
#define WIDE_MIN    (WIDE_WAKES - 1u)
#define WIDE_MAX    (WIDE_WAKES + 5u)

struct sent {
    uint64_t start_us, end_us;
    uint8_t  len;
    unsigned flags;
    /* PSA, RADIO_FP_COALESCE: sent with CSL_SEND_FOLLOWUP, and let go
     * within Toff by the dialogue (owner decision 2026-12-17). */
    bool     followup, in_dlg;
    uint8_t  frame[MAC_FRAME_MAX];
};

static uint64_t    now_us;
static uint32_t    tx_setup_us = TX_SETUP_US; /* reset() sets TX_SETUP_US */
/* The Enhanced ACK's end stamp, this long after its end (0 but in
 * test_phase()). */
static uint32_t ack_stamp_lag_us;
static struct sent sent[4096];
static unsigned    n_sent;
static bool        tx_fail, channel_busy;
static bool        fail_frame; /* a Data frame or broadcast goes out, its send fails (#66 L2) */
static unsigned    listens;
static uint64_t    listen_at;
static uint32_t    next_random;

static struct csl_report reports[256];
static unsigned          n_reports;

static struct ccm_key key;
static const uint8_t  own[8] = {0x10, 0x20, 0x30, 0x40, 0x50, 0xC5, 0x1B, 0x00};

/* A sleeping device: samples at phase_us + k x period on its own clock. */
struct device {
    uint8_t  eui[8];
    uint64_t first_sample_us;
    int      ppm;      /* clock error: its period is 1 s x (1 + ppm / 1e6) */
    int      ppm10;    /* and this many tenths of a ppm more (#91: -3.4 ppm) */
    bool     deaf;     /* does not answer */
    bool     bad_ack;  /* answers with a wrong FCS */
    bool     lost;     /* hears nothing: Data frames and broadcasts */
    unsigned heard;    /* Data frames taken */
    uint8_t  last_seq;
    uint32_t last_counter;
    bool     last_pending;
    /* The sample of the last Data frame heard, in the bench's convention
     * (its Enhanced ACK's end on the air less 320 us x its phase), also
     * when deaf: where a missed first attempt put it (#91). */
    uint64_t last_real_us;
    /* The duplicate filter of the stock stack (#66, docs/radio.md "Sequence
     * numbers (#66)"): the last 6 seqs taken from us, broadcasts included,
     * no age limit; a duplicate is ACKed and dropped. A dropped retry of a
     * frame it took is expected; a dropped new frame (bad_dups) is the bug. */
    uint8_t  hist[6];
    unsigned hist_n;
    int      prev_seq; /* seq of the last Data frame heard, -1: none */
    unsigned took, retry_dups, bad_dups;
    /* 802.15.4 Frame Pending (#76): after its Enhanced ACK to a frame with
     * Frame Pending the device keeps listening this long (0: it sleeps at
     * once), until fp_until; a Data frame for it that starts in that time
     * is taken without a train (fp_taken). */
    uint32_t fp_listen_us;
    uint64_t fp_from, fp_until;
    unsigned fp_taken;
};
static struct device *devices[CSL_ANCHORS + 2];

/* True if seq is in d's history; otherwise it goes in, newest first. */
static bool dev_filter(struct device *d, uint8_t seq) {
    for (unsigned i = 0; i < d->hist_n; i++) {
        if (d->hist[i] == seq) {
            return true;
        }
    }
    memmove(d->hist + 1, d->hist, sizeof d->hist - 1);
    d->hist[0] = seq;
    d->hist_n += d->hist_n < 6;
    return false;
}
static unsigned       n_devices;

/* The period in tenths of a microsecond. */
static uint64_t dev_period10(const struct device *d) {
    return (uint64_t)(10000000 + 10 * d->ppm + d->ppm10);
}

/* The device's last sample at or before t. */
static uint64_t dev_last_sample(const struct device *d, uint64_t t) {
    if (t < d->first_sample_us) {
        return d->first_sample_us;
    }
    uint64_t k = (t - d->first_sample_us) * 10u / dev_period10(d);
    return d->first_sample_us + k * dev_period10(d) / 10u;
}

/* Did a sample instant of d fall into [from, to]? */
static bool dev_sampled(const struct device *d, uint64_t from, uint64_t to) {
    uint64_t s = dev_last_sample(d, to);
    return s >= from && s <= to;
}

uint64_t csl_port_now(void) {
    return now_us;
}

uint32_t csl_port_random(void) {
    return next_random;
}

/* The DSN's random start (#66): port_seed while seed_ready. */
static uint8_t  port_seed;
static bool     seed_ready;
static unsigned seed_asks;

bool csl_port_seq_seed(uint8_t *seed) {
    seed_asks++;
    if (seed_ready) {
        *seed = port_seed;
    }
    return seed_ready;
}

/* The hour's airtime as the coordinator's admission sees it: air_used,
 * plus each frame's charge (AIRTIME_FRAME_US) while air_track is on. */
static uint32_t air_used;
static bool     air_track;

uint32_t csl_port_airtime_used_us(void) {
    return air_used;
}

/* --- The driver and the listen as the port answers (#90) ------------------------
 * The rules of src/cc110l.c for frames of ours (tests/host/drv_model.h):
 * Toff from the last frame's charged end, Toff and Ton refusals, an
 * Enhanced ACK of ours on the air. Frames of ours outside the coordinator
 * (an Enhanced ACK, a beacon) are set with own_ack_ends(). */
static struct drv_model drv;
static unsigned         free_at_asks;

/* An Enhanced ACK of ours whose charged end is end_us (the driver's stamp
 * plus its charge). */
static void own_ack_ends(uint64_t end_us) {
    drv_own_frame_ends(&drv, end_us, MAC_ACK_LEN);
}

/* The charged end of a frame sent (its stamp, here its start, plus its
 * charge): where the driver's Toff counts from. */
static uint64_t charged_end(const struct sent *s) {
    return s->start_us + AIRTIME_FRAME_US(s->len);
}

/* As the real port (src/radio_csl.c): the driver's time left, then the
 * clock, through the same csl_tx_free_at(). clock_creep_us: the clock
 * moves on by this much before each read, as it does on the bridge
 * between csl_step()'s now and the port's call (0: virtual time stands).
 * A 1 % build never asks (src/csl.h). */
static uint32_t clock_creep_us;

uint64_t csl_port_tx_free_at(void) {
    free_at_asks++;
#if !RADIO_PSA
    CHECK(!"csl_port_tx_free_at() in a 1 % build");
#endif
    now_us += clock_creep_us;
    uint32_t left = drv_toff_left(&drv, now_us);
    now_us += clock_creep_us;
    return csl_tx_free_at(now_us, left);
}

#if RADIO_PSA && RADIO_FP_COALESCE
/* As src/radio_csl.c: the lead to start_us, the driver's answer
 * (cc110l_followup_toff_left_us(): 0 if the dialogue lets the follow-up go
 * by then, CC110L_FOLLOWUP_SLACK_US included), then the clock. */
static unsigned fp_free_asks;

uint64_t csl_port_fp_free_at(const uint8_t dst[MAC_EUI_LEN], size_t len, uint64_t start_us) {
    fp_free_asks++;
    now_us += clock_creep_us;
    uint64_t lead = start_us > now_us ? start_us - now_us : 0u;
    uint32_t left = drv_toff_left(&drv, now_us);
    if (left != 0u
        && drv_followup_in_dialogue(&drv, dst, len, now_us + lead + CC110L_FOLLOWUP_SLACK_US)) {
        left = 0;
    }
    now_us += clock_creep_us;
    return csl_tx_free_at(now_us, left);
}
#endif

/* The listen, as src/radio_csl.c judges it: the radio task samples the
 * RSSI from the listen's start to its verdict, at most LISTEN_SAMPLE_US
 * apart (its LBT_SAMPLE_US), with one sample at the start and one at the
 * verdict, through src/cca.c; busy if a packet was on the air
 * (channel_busy: a sync word or the RSSI), a frame of ours was on the air
 * at any time (cc110l_tx_expected()), or cca_verdict() is not clear: the
 * listen shorter than CCA_MIN_US (begun late), a gap in the samples of
 * more than CCA_GAP_MAX_US (listen_gap_us: the task did not sample for
 * that long from the listen's middle), or a failed read
 * (listen_read_fail: the verdict's sample). Causes counted as the port
 * counts them, one per busy listen. */
#define LISTEN_SAMPLE_US 40u
#define QUIET_X2         (-2 * 100) /* -100 dBm */
static uint32_t listen_gap_us;
static bool     listen_read_fail;
static unsigned busy_pkt, busy_short, busy_gap;

void csl_port_listen_begin(void) {
    listens++;
    listen_at = now_us;
}

bool csl_port_listen_busy(void) {
    uint64_t   end = now_us;
    struct cca c;
    cca_begin(&c, (uint32_t)listen_at, PSA_CCA_BUSY_DBM);
    uint64_t gap_from = listen_at + (end - listen_at) / 2u;
    for (uint64_t t = listen_at; t < end; t += LISTEN_SAMPLE_US) {
        if (listen_gap_us != 0u && t > gap_from && t < gap_from + listen_gap_us) {
            continue;
        }
        cca_sample(&c, (uint32_t)t, true, QUIET_X2);
    }
    cca_sample(&c, (uint32_t)end, !listen_read_fail, QUIET_X2);
    enum cca_verdict v   = cca_verdict(&c, (uint32_t)end);
    bool             pkt = channel_busy || drv_own_on_air(&drv, listen_at, end);
    if (pkt) {
        busy_pkt++;
    } else if (v == CCA_BUSY_SHORT) {
        busy_short++;
    } else if (v != CCA_CLEAR) {
        busy_gap++;
    }
    return pkt || v != CCA_CLEAR;
}

/* The listen's last sample before the first frame (CSL_SEND_CCA, #78):
 * busy while final_busy is set. */
static bool     final_busy, cca_refused;
static unsigned cca_sends; /* frames sent with CSL_SEND_CCA */

bool csl_port_send_cca_busy(void) {
    return cca_refused;
}

/* The radio task held off for stall_us right after the frame sent[stall_at
 * - 1] has left the chip (a long interrupt, a higher-priority task), before
 * the coordinator runs again; 0: never. */
static unsigned stall_at;
static uint32_t stall_us;

void csl_port_report(const struct csl_report *r) {
    if (n_reports < 256) {
        reports[n_reports++] = *r;
    }
}

/* Start of the train in flight (first wake-up frame with this seq). */
static uint64_t train_start;
static int      train_seq = -1;

static void deliver_ack(struct device *d, const uint8_t *data, size_t len, uint64_t data_end);

/* In the driver's order (src/cc110l.c tx_begin()): a frame of ours still on
 * the air (waited out by the port, src/radio_csl.c send_frame(), up to 16
 * ticks), the transmit gate, the polite access rules (Toff, Ton), the
 * listen's last sample, then the charge. A refused frame does not go out. */
bool csl_port_send(const uint8_t *frame, size_t len, unsigned flags) {
    cca_refused = false;
    bool cca    = (flags & CSL_SEND_CCA) != 0u;
    flags &= ~CSL_SEND_CCA;
    if (cca) {
        cca_sends++;
    }
    bool followup = false, in_dlg = false;
#if RADIO_PSA && RADIO_FP_COALESCE
    /* The follow-up's mark (src/csl.h CSL_SEND_FOLLOWUP): only with the
     * listen's last sample, only on a unicast Data frame. */
    followup = (flags & CSL_SEND_FOLLOWUP) != 0u;
    flags &= ~CSL_SEND_FOLLOWUP;
    if (followup) {
        CHECK(cca);
        enum mac_class k = mac_classify(frame, len);
        CHECK(k == MAC_DATA || k == MAC_DATA_PENDING);
    }
#endif
    uint64_t busy = drv_busy_until(&drv);
    if (busy > now_us) {
        if (busy - now_us > DRV_BUSY_WAIT_US) {
            drv.busy++;
            return false;
        }
        now_us = busy;
    }
    if (tx_fail) {
        return false;
    }
    /* The same rules the real driver applies. */
    static const struct txgate_radio radio = {0x21, 0x32, 0x76, TXGATE_TEST_CHANNEL, 0x22, 0xF8, 0};
    CHECK_EQ(txgate_check_frame(&radio, own, TEST_PAN, frame, len, NULL, flags), TXGATE_OK);
    bool            cont  = false;
    uint32_t        extra = 0;
    enum drv_result rule  = drv_check(&drv, now_us, len, &cont, &extra);
#if RADIO_PSA && RADIO_FP_COALESCE
    /* The driver's dialogue reading for the follow-up (src/cc110l.c
     * tx_begin()): a Toff refusal lifted for it alone. */
    if (rule == DRV_TOFF && followup && !(flags & TXGATE_PAIRING)
        && drv_followup_in_dialogue(&drv, frame + 3, len, now_us)) {
        drv.toff--;
        rule   = DRV_OK;
        in_dlg = true;
    }
#endif
    if (rule != DRV_OK) {
        return false;
    }
    if (cca && final_busy) {
        cca_refused = true;
        return false;
    }
    if (air_track) {
        /* Span charging in a PSA build (src/cc110l.c psa_check()): a frame
         * that continues a transmission also pays the gap and
         * PSA_SETUP_US. */
        air_used += AIRTIME_FRAME_US(len) + extra;
    }
    struct sent *s = &sent[n_sent < 4096 ? n_sent++ : 4095];
    s->start_us    = now_us + tx_setup_us;
    s->len         = (uint8_t)len;
    s->flags       = flags;
    s->followup    = followup;
    s->in_dlg      = in_dlg;
    memcpy(s->frame, frame, len);
    now_us    = s->start_us + (4u + 4u + 1u + len + 2u) * BYTE_US;
    s->end_us = now_us;
    drv_task_sent(&drv, s->start_us, len, cont);
    drv_task_frame(&drv, frame, len, in_dlg);
    if (stall_at != 0u && n_sent == stall_at) {
        now_us += stall_us;
    }

    enum mac_class c = mac_classify(frame, len);
    if (c == MAC_WAKEUP) {
        if (train_seq != frame[1]) {
            train_seq   = frame[1];
            train_start = s->start_us;
        }
    } else if (c == MAC_DATA || c == MAC_DATA_PENDING) {
        for (unsigned i = 0; i < n_devices; i++) {
            struct device *d = devices[i];
            /* A device takes the Data frame if one of its samples fell
             * inside the train that announced it. */
            if (d->lost || memcmp(frame + 3, d->eui, 8) != 0) {
                continue;
            }
            if (train_seq == frame[2] && dev_sampled(d, train_start, s->start_us)) {
                deliver_ack(d, frame, len, s->end_us);
            } else if (d->fp_until != 0u && s->start_us >= d->fp_from
                       && s->start_us <= d->fp_until) {
                d->fp_taken++;
                deliver_ack(d, frame, len, s->end_us);
            }
        }
        train_seq = -1;
    } else if (c == MAC_BROADCAST) {
        for (unsigned i = 0; i < n_devices; i++) {
            if (!devices[i]->lost && train_seq == frame[2]) {
                (void)dev_filter(devices[i], frame[2]);
            }
        }
        train_seq = -1;
    } else {
        train_seq = -1;
    }
    return !(fail_frame && (c == MAC_DATA || c == MAC_DATA_PENDING || c == MAC_BROADCAST));
}

/* The Enhanced ACK of a device, handed to the state machine when the test
 * loop reaches its arrival time. */
static struct {
    bool     pending, crc_ok;
    uint64_t end_us;
    uint8_t  frame[MAC_ACK_LEN];
} ack;

static void deliver_ack(struct device *d, const uint8_t *data, size_t len, uint64_t data_end) {
    uint8_t         pt[MAC_FRAME_MAX];
    struct mac_data m;
    CHECK_EQ(mac_open_data(&key, data, len, pt, sizeof pt, &m), MAC_OPEN_OK);
    d->heard++;
    if (!dev_filter(d, m.seq)) {
        d->took++;
    } else if ((int)m.seq == d->prev_seq) {
        d->retry_dups++;
    } else {
        d->bad_dups++;
    }
    d->prev_seq     = m.seq;
    d->last_seq     = m.seq;
    d->last_counter = m.counter;
    d->last_pending = m.pending;
    uint64_t t      = data_end + ACK_TURN_US + (4u + 4u + 1u + MAC_ACK_LEN + 2u) * BYTE_US;
    uint64_t phase  = (t - dev_last_sample(d, t)) / CSL_UNIT_US;
    d->last_real_us = t - phase * CSL_UNIT_US;
    d->fp_until     = 0;
    if (d->deaf) {
        return;
    }
    if (m.pending && d->fp_listen_us != 0u) {
        d->fp_from  = t;
        d->fp_until = t + d->fp_listen_us;
    }
    mac_build_enh_ack(ack.frame, m.seq, own, d->eui, (uint16_t)phase);
    ack.crc_ok  = !d->bad_ack;
    ack.end_us  = t + ack_stamp_lag_us; /* also when the stamp is read */
    ack.pending = true;
}

static bool ack_no_stamp;

/* Run the state machine until virtual time `until_us`. */
static void run_until(uint64_t until_us) {
    for (unsigned guard = 0; guard < 2000000 && now_us < until_us; guard++) {
        if (ack.pending && now_us >= ack.end_us) {
            ack.pending = false;
            /* ack_no_stamp: the end edge was missed, the stamp is an old one. */
            (void)csl_on_frame(ack.frame, MAC_ACK_LEN, ack.crc_ok, ack_no_stamp ? 1u : ack.end_us);
        }
        uint32_t wait = csl_step();
        if (wait == 0) {
            continue;
        }
        uint64_t next = wait == UINT32_MAX ? until_us : now_us + wait;
        if (ack.pending && ack.end_us < next) {
            next = ack.end_us;
        }
        now_us = next < until_us ? next : until_us;
    }
}

static void reset(void) {
    struct csl_config cfg = {.pan = TEST_PAN, .key = {&key, NULL}, .counter = 1000, .counter_limit = UINT32_MAX};
    memcpy(cfg.own, own, 8);
    now_us       = 5000000;
    port_seed    = 0x40;
    seed_ready   = true;
    seed_asks    = 0;
    csl_init(&cfg);
    n_sent       = 0;
    n_reports    = 0;
    tx_fail      = false;
    fail_frame   = false;
    channel_busy = false;
    listens      = 0;
    next_random  = 0;
    n_devices    = 0;
    ack.pending  = false;
    train_seq    = -1;
    air_used     = 0;
    air_track    = false;
    ack_no_stamp = false;
    final_busy   = false;
    cca_refused  = false;
    cca_sends    = 0;
    drv_reset(&drv);
    free_at_asks     = 0;
#if RADIO_PSA && RADIO_FP_COALESCE
    fp_free_asks     = 0;
#endif
    listen_gap_us    = 0;
    listen_read_fail = false;
    busy_pkt         = 0;
    busy_short       = 0;
    busy_gap         = 0;
    stall_at         = 0;
    stall_us         = 0;
    clock_creep_us   = 0;
    tx_setup_us    = TX_SETUP_US;
    ack_stamp_lag_us = 0;
}

static struct device *add_device(struct device *d, uint8_t tag, uint64_t first_sample, int ppm) {
    memset(d, 0, sizeof *d);
    d->eui[0] = tag;
    d->eui[1] = (uint8_t)(tag + 1);
    d->eui[2] = 0x33;
    d->eui[3] = 0x44;
    d->eui[4] = 0x55;
    memcpy(d->eui + 5, mac_eui_suffix, 3);
    d->first_sample_us    = first_sample;
    d->ppm                = ppm;
    d->prev_seq           = -1;
#if RADIO_FP_COALESCE
    /* A RADIO_FP_COALESCE build: devices keep listening after Frame Pending
     * by default, so that the tests below also run with follow-ups; the
     * #76 tests set it per device. */
    d->fp_listen_us = CSL_FP_WINDOW_US;
#endif
    devices[n_devices++] = d;
    return d;
}

static const uint8_t body[20] = {0x7E, 0x33, 0xF0, 1, 2, 3, 4, 5, 6, 7, 8, 9};

static unsigned count_class(enum mac_class c, unsigned from) {
    unsigned n = 0;
    for (unsigned i = from; i < n_sent; i++) {
        n += mac_classify(sent[i].frame, sent[i].len) == c;
    }
    return n;
}

/* The index of the first Data frame sent at or after from (n_sent: none). */
static unsigned data_index(unsigned from) {
    for (unsigned i = from; i < n_sent; i++) {
        enum mac_class c = mac_classify(sent[i].frame, sent[i].len);
        if (c == MAC_DATA || c == MAC_DATA_PENDING) {
            return i;
        }
    }
    return n_sent;
}

/* --- Tests ------------------------------------------------------------------- */
static void test_bootstrap_then_anchored(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 123456, 0);
    next_random = 3; /* backoff 3 x 640 us */

    uint64_t t0 = now_us;
    CHECK(!csl_anchor_known(d.eui));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL - 1);
    run_until(t0 + 1500000);

    /* Listen before transmit: the listen starts after the backoff and lasts
     * 3.968 ms, and the train starts where it ends. */
    CHECK_EQ(listens, 1);
    CHECK_EQ(listen_at - t0, 3 * CSL_LBT_SLOT_US);
    CHECK_EQ(sent[0].start_us - TX_SETUP_US - listen_at, CSL_LBT_LISTEN_US);

    /* A full-period train: wake-up frames back to back, the rendezvous time
     * counting down to 0, all with the seq of the Data frame that follows. */
    unsigned wakes = count_class(MAC_WAKEUP, 0);
    CHECK(wakes > 240 && wakes < 270);
    CHECK_EQ(n_sent, wakes + 1);
    const struct sent *data = &sent[n_sent - 1];
    CHECK_EQ(mac_classify(data->frame, data->len), MAC_DATA);
    uint16_t prev = 0xFFFF;
    for (unsigned i = 0; i < wakes; i++) {
        struct mac_wakeup w;
        CHECK(mac_parse_wakeup(sent[i].frame, sent[i].len, &w));
        CHECK_EQ(w.seq, data->frame[2]);
        CHECK_EQ(w.pan, TEST_PAN);
        CHECK_EQ(w.dst_short[0], d.eui[1]);
        CHECK_EQ(w.dst_short[1], d.eui[0]);
        CHECK(w.rendezvous < prev);
        prev = w.rendezvous;
        if (i > 0) { /* back to back: under 4.5 ms from start to start */
            CHECK(sent[i].start_us - sent[i - 1].start_us < 4500);
        }
        /* The announced time is the time left to the Data frame, within
         * the two frames that still have to go out. */
        long long left = (long long)(data->start_us - sent[i].start_us);
        long long said = (long long)w.rendezvous * CSL_UNIT_US;
        CHECK(left - said > -400 && left - said < 9000);
    }
    CHECK_EQ(prev, 0);
#if RADIO_PSA
    /* Cut to Ton (#82): the frame ends within PSA_TON_PLAN_US of the first
     * wake-up frame's start. */
    CHECK(sent[0].start_us + CSL_PSA_SPAN_MAX_US(data->len) <= data->start_us);
    CHECK(data->end_us - sent[0].start_us <= PSA_TON_PLAN_US);
#else
    CHECK(sent[0].start_us + CSL_BOOTSTRAP_US <= data->start_us);
    CHECK(data->start_us - sent[0].start_us < CSL_BOOTSTRAP_US + 10000);
#endif

    CHECK_EQ(d.heard, 1);
    CHECK_EQ(d.last_seq, 0x40);
    CHECK_EQ(d.last_counter, 1000);
    CHECK(!d.last_pending);
    CHECK_EQ(n_reports, 1);
    CHECK_EQ(reports[0].outcome, CSL_DELIVERED);
    CHECK(reports[0].final && !reports[0].anchored);
    CHECK_EQ(reports[0].attempt, 1);
    CHECK_EQ(reports[0].id, 1);
    CHECK(csl_anchor_known(d.eui));
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);
    CHECK_EQ(csl_counter(), 1001);

    /* Second frame: a short train around the device's next sample. */
    unsigned first = n_sent;
    uint64_t t1    = now_us;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    run_until(t1 + 1500000);
    wakes = count_class(MAC_WAKEUP, first);
    CHECK(wakes >= SHORT_MIN && wakes <= SHORT_MAX); /* 2 x 40 ms of 3.9 ms frames */
    CHECK_EQ(n_sent - first, wakes + 1);
    uint64_t sample = dev_last_sample(&d, sent[n_sent - 1].start_us);
    long long before = (long long)(sample - sent[first].start_us);
    long long after  = (long long)(sent[n_sent - 1].start_us - sample);
    /* The guard each side. */
    CHECK(before > (long long)CSL_SAMPLE_GUARD_US - 5000 && before < (long long)CSL_SAMPLE_GUARD_US + 5000);
    CHECK(after > (long long)CSL_SAMPLE_GUARD_US - 5000 && after < (long long)CSL_SAMPLE_GUARD_US + 10000);
    CHECK_EQ(d.heard, 2);
    CHECK_EQ(d.last_seq, 0x41);
    CHECK_EQ(d.last_counter, 1001);
    CHECK_EQ(reports[1].outcome, CSL_DELIVERED);
    CHECK(reports[1].anchored);
    CHECK_EQ(listens, 2);
}

static void test_frame_pending(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 400000, 0);
    /* Two fragments of one datagram, then a separate frame. */
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 7, CSL_JOB_MORE, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 7, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 8, 0, CSL_KEY_NETWORK));
    uint64_t t0 = now_us;
#if RADIO_FP_COALESCE
    /* #76: the two frames behind the first follow its ACK without a train. */
    run_until(t0 + 1300000);
    CHECK_EQ(d.heard, 3);
    CHECK_EQ(d.fp_taken, 2);
    CHECK(!d.last_pending);
#else
    run_until(t0 + 1300000);
    CHECK_EQ(d.heard, 1);
    CHECK(d.last_pending); /* more fragments */
    run_until(t0 + 2300000);
    CHECK_EQ(d.heard, 2);
    CHECK(d.last_pending); /* another frame waits in the queue */
    run_until(t0 + 3300000);
    CHECK_EQ(d.heard, 3);
    CHECK(!d.last_pending); /* the last one */
#endif
    CHECK_EQ(n_reports, 3);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);
    /* Frame Pending on the first two Data frames only, in both builds. */
    enum mac_class want[3] = {MAC_DATA_PENDING, MAC_DATA_PENDING, MAC_DATA};
    unsigned       k       = 0;
    for (unsigned i = 0; i < n_sent; i++) {
        enum mac_class c = mac_classify(sent[i].frame, sent[i].len);
        if (c == MAC_DATA || c == MAC_DATA_PENDING) {
            CHECK(k < 3);
            if (k < 3) {
                CHECK_EQ(c, want[k]);
            }
            k++;
        }
    }
    CHECK_EQ(k, 3);
}

static void test_no_ack_retries(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    d.deaf = true;
    /* A datagram of three fragments and one unrelated frame behind it. */
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 5, CSL_JOB_MORE, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 5, CSL_JOB_MORE, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 5, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 6, 0, CSL_KEY_NETWORK));
    uint64_t t0 = now_us;
    run_until(t0 + 12000000);

    /* Three attempts of the first fragment: same seq, next counter each
     * time, at least 2 s apart; then the datagram is dropped. */
    unsigned data_idx[8], nd = 0;
    for (unsigned i = 0; i < n_sent && nd < 8; i++) {
        if (mac_classify(sent[i].frame, sent[i].len) == MAC_DATA_PENDING
            || mac_classify(sent[i].frame, sent[i].len) == MAC_DATA) {
            data_idx[nd++] = i;
        }
    }
    CHECK(nd >= 3);
    for (unsigned k = 0; k < 3 && k < nd; k++) {
        uint8_t         b[MAC_FRAME_MAX];
        struct mac_data m;
        const struct sent *s = &sent[data_idx[k]];
        CHECK_EQ(mac_open_data(&key, s->frame, s->len, b, sizeof b, &m), MAC_OPEN_OK);
        CHECK_EQ(m.seq, 0x40);
        CHECK_EQ(m.counter, 1000 + k);
        if (k > 0) {
            CHECK(s->start_us - sent[data_idx[k - 1]].end_us >= CSL_RETRY_GAP_US);
        }
    }
    CHECK_EQ(reports[0].outcome, CSL_NO_ACK);
    CHECK(!reports[0].final);
    CHECK_EQ(reports[1].attempt, 2);
    CHECK(!reports[1].final);
    CHECK_EQ(reports[2].outcome, CSL_NO_ACK);
    CHECK(reports[2].final);
    CHECK_EQ(reports[2].attempt, 3);
    /* The other two fragments go with it, unsent. */
    CHECK_EQ(reports[3].outcome, CSL_ABANDONED);
    CHECK_EQ(reports[4].outcome, CSL_ABANDONED);
    CHECK_EQ(reports[3].id, 5);
    /* The unrelated frame is still tried, with its own seq. */
    CHECK(nd >= 4);
    if (nd >= 4) {
        CHECK_EQ(sent[data_idx[3]].frame[2], 0x41);
    }
    run_until(t0 + 30000000);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);
    /* It heard every Data frame (three attempts each of two jobs) and
     * never answered. */
    CHECK_EQ(d.heard, 2 * CSL_ATTEMPTS);
    CHECK_EQ(count_class(MAC_DATA, 0) + count_class(MAC_DATA_PENDING, 0), 2 * CSL_ATTEMPTS);
}

static void test_anchor_miss_falls_back(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    run_until(now_us + 1500000);
    CHECK(csl_anchor_known(d.eui));

    /* The device restarts at another phase: the short train misses it, so
     * does the second attempt on the anchor with twice the guard (row 46);
     * the third is a full train and finds it again. */
    d.first_sample_us += 500000;
    unsigned first = n_sent;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    run_until(now_us + 9000000);
    CHECK_EQ(reports[1].outcome, CSL_NO_ACK);
    CHECK(reports[1].anchored && !reports[1].final);
    CHECK_EQ(reports[2].outcome, CSL_NO_ACK);
    CHECK(reports[2].anchored && !reports[2].final);
    CHECK_EQ(reports[2].attempt, 2);
    CHECK(reports[2].wake_frames >= WIDE_MIN && reports[2].wake_frames <= WIDE_MAX);
    CHECK_EQ(reports[3].outcome, CSL_DELIVERED);
    CHECK(!reports[3].anchored);
    CHECK_EQ(reports[3].attempt, 3);
    CHECK(count_class(MAC_WAKEUP, first) > 250 + WIDE_MIN);

    /* Four misses in a row drop the anchor. */
    d.deaf = true;
    for (uint16_t id = 3; id < 5; id++) {
        CHECK(csl_enqueue_data(d.eui, body, sizeof body, id, 0, CSL_KEY_NETWORK));
    }
    run_until(now_us + 30000000);
    CHECK(!csl_anchor_known(d.eui));
}

/* A device that pairs again moves its sample grid (#42). With its anchor
 * dropped, the next frame goes on the full train and is delivered at the
 * first attempt, where the old anchor's short train missed
 * (test_anchor_miss_falls_back above); the ACK places the new anchor, and
 * the frame after it goes on a short train again. Another device's anchor
 * stays; forgetting an unknown device, or during an anchored transaction,
 * changes nothing else. */
static void test_anchor_forget(void) {
    reset();
    struct device d, other;
    add_device(&d, 0xA0, 250000, 0);
    add_device(&other, 0xB0, 600000, 0);
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(other.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    run_until(now_us + 4000000);
    CHECK_EQ(n_reports, 2);
    CHECK(csl_anchor_known(d.eui) && csl_anchor_known(other.eui));

    static const uint8_t nobody[8] = {0xC0, 0xC1, 0x33, 0x44, 0x55, 0xC5, 0x1B, 0x00};
    csl_anchor_forget(nobody);
    CHECK(csl_anchor_known(d.eui) && csl_anchor_known(other.eui));

    d.first_sample_us += 380000; /* its new grid, 380 ms off the old one */
    csl_anchor_forget(d.eui);
    CHECK(!csl_anchor_known(d.eui));
    CHECK(csl_anchor_known(other.eui));
    unsigned first = n_sent, r0 = n_reports;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    run_until(now_us + 3000000);
    CHECK_EQ(n_reports, r0 + 1);
    CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[r0].attempt, 1);
    CHECK(!reports[r0].anchored);
    CHECK(count_class(MAC_WAKEUP, first) > 240);
    CHECK(csl_anchor_known(d.eui));

    /* The new anchor: a short train, on the new grid. */
    first = n_sent;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 4, 0, CSL_KEY_NETWORK));
    run_until(now_us + 3000000);
    CHECK_EQ(reports[r0 + 1].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[r0 + 1].attempt, 1);
    CHECK(reports[r0 + 1].anchored);
    CHECK(count_class(MAC_WAKEUP, first) < 30);

    /* Dropped while an anchored transaction waits for its sample: that
     * transaction keeps its timing and is delivered; its ACK places the
     * anchor again. */
    CHECK(csl_enqueue_data(other.eui, body, sizeof body, 5, 0, CSL_KEY_NETWORK));
    (void)csl_step(); /* set up on the anchor: waits for the sample */
    CHECK(!csl_idle());
    csl_anchor_forget(other.eui);
    CHECK(!csl_anchor_known(other.eui));
    run_until(now_us + 3000000);
    CHECK_EQ(reports[r0 + 2].id, 5);
    CHECK_EQ(reports[r0 + 2].outcome, CSL_DELIVERED);
    CHECK(reports[r0 + 2].anchored);
    CHECK(csl_anchor_known(other.eui));
}

static void test_bad_ack(void) {
    reset();
    struct device d, other;
    add_device(&d, 0xA0, 250000, 0);
    add_device(&other, 0xB0, 250000, 0);
    d.bad_ack = true; /* its ACK arrives with a bad radio CRC */
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    run_until(now_us + 1500000);
    CHECK_EQ(reports[0].outcome, CSL_BAD_ACK);
    CHECK(!csl_anchor_known(d.eui));

    /* An ACK for another seq, or from another device, closes nothing. */
    reset();
    add_device(&d, 0xA0, 250000, 0);
    d.deaf = true;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    uint64_t t0 = now_us;
    while (d.heard == 0 && now_us < t0 + 2000000) {
        run_until(now_us + 100);
    }
    CHECK_EQ(d.heard, 1);
    CHECK(!csl_may_ack()); /* waiting for the device's ACK */
    uint8_t a[MAC_ACK_LEN];
    mac_build_enh_ack(a, 0x41, own, d.eui, 0);
    CHECK(!csl_on_frame(a, sizeof a, true, now_us));
    mac_build_enh_ack(a, 0x40, own, other.eui, 0);
    CHECK(!csl_on_frame(a, sizeof a, true, now_us));
    mac_build_enh_ack(a, 0x40, d.eui, own, 0); /* our own ACK format, reversed */
    CHECK(!csl_on_frame(a, sizeof a, true, now_us));
    /* An uplink of another device in the window is no damaged ACK. */
    uint8_t up[MAC_FRAME_MAX];
    size_t  n = mac_build_data(&key, up, sizeof up, false, 9, own, other.eui, 1, body, sizeof body);
    CHECK(!csl_on_frame(up, n, true, now_us));
    /* The right one does, and its phase places the anchor. */
    mac_build_enh_ack(a, 0x40, own, d.eui, 100);
    CHECK(csl_on_frame(a, sizeof a, true, now_us));
    CHECK(csl_may_ack());
    CHECK_EQ(reports[0].outcome, CSL_DELIVERED);
    CHECK(csl_anchor_known(d.eui));
    CHECK(!csl_on_frame(a, sizeof a, true, now_us)); /* no transaction any more */
}

static void test_listen_busy(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    channel_busy = true;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    uint64_t t0 = now_us;
    run_until(t0 + 100000);
    /* Nothing was sent; the job waits and listens again 20 ms later. */
    CHECK_EQ(n_sent, 0);
    CHECK(listens >= 3 && listens <= 5);
    CHECK_EQ(reports[0].outcome, CSL_BUSY);
    CHECK(!reports[0].final);
    CHECK_EQ(reports[0].wake_frames, 0);
    CHECK_EQ(csl_counter(), 1000); /* no frame counter used up */
    CHECK(csl_may_ack());          /* the receiver may answer uplinks meanwhile */

    /* The channel clears: delivered on the first attempt. */
    channel_busy = false;
    run_until(t0 + 1500000);
    CHECK_EQ(d.heard, 1);
    CHECK_EQ(d.last_counter, 1000);
    CHECK_EQ(reports[n_reports - 1].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[n_reports - 1].attempt, 1);

    /* A channel that never clears: every CSL_LBT_BUSY_MAX busy listens count
     * as one failed attempt, and the job is dropped after three. */
    reset();
    add_device(&d, 0xA0, 250000, 0);
    channel_busy = true;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    run_until(now_us + 20000000);
    CHECK_EQ(n_sent, 0);
    CHECK_EQ(listens, CSL_ATTEMPTS * CSL_LBT_BUSY_MAX);
    CHECK_EQ(reports[n_reports - 1].outcome, CSL_BUSY);
    CHECK(reports[n_reports - 1].final);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);
}

static void test_tx_failure_and_no_key(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    tx_fail = true;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    run_until(now_us + 100000);
    CHECK_EQ(reports[0].outcome, CSL_TX_FAILED);
    CHECK(!reports[0].final);
    tx_fail = false;
    run_until(now_us + 4000000);
    CHECK_EQ(reports[n_reports - 1].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[n_reports - 1].attempt, 2);

    /* A job for a key that is not set fails at once and sends nothing. */
    unsigned before = n_sent;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_PAIRING));
    run_until(now_us + 100000);
    CHECK_EQ(n_sent, before);
    CHECK_EQ(reports[n_reports - 1].outcome, CSL_NO_KEY);
    CHECK(reports[n_reports - 1].final);
}

static void test_broadcast(void) {
    reset();
    uint8_t pkt[84] = {0x7B, 0x3B, 58, 1, 134};
    next_random     = 6;
    uint64_t t0     = now_us;
    CHECK(csl_enqueue_broadcast(pkt, sizeof pkt, 9, 0, CSL_KEY_NETWORK));
    run_until(t0 + 1200000);
    unsigned wakes = count_class(MAC_WAKEUP, 0);
    CHECK(wakes > 240 && wakes < 270);
    CHECK_EQ(n_sent, wakes + 1);
    CHECK_EQ(sent[0].start_us - TX_SETUP_US - t0, CSL_LBT_MAX_US);
    struct mac_wakeup w;
    CHECK(mac_parse_wakeup(sent[0].frame, sent[0].len, &w));
    CHECK_EQ(w.rendezvous, MAC_CSL_UNITS); /* the first frame announces a whole period */
    CHECK_EQ(w.dst_short[0], 0xFF);
    CHECK_EQ(w.dst_short[1], 0xFF);
    CHECK(mac_parse_wakeup(sent[wakes - 1].frame, MAC_WAKE_LEN, &w));
    CHECK_EQ(w.rendezvous, 0);
    const struct sent *b = &sent[n_sent - 1];
    CHECK_EQ(mac_classify(b->frame, b->len), MAC_BROADCAST);
    CHECK_EQ(b->frame[0], 0x49);
    uint8_t out[MAC_FRAME_MAX];
    size_t  n = 0;
    CHECK_EQ(mac_open(&key, b->frame, b->len, out, sizeof out, &n), MAC_OPEN_OK);
    CHECK_EQ(n, 2 + sizeof pkt);
    CHECK_MEM(out + 2, pkt, sizeof pkt);
    /* Sent means done: no ACK window. */
    CHECK_EQ(n_reports, 1);
    CHECK_EQ(reports[0].outcome, CSL_DELIVERED);
    CHECK(csl_may_ack());
}

static void test_limits(void) {
    reset();
    uint8_t dst[8] = {0, 1, 2, 3, 4, 0xC5, 0x1B, 0x00};
    uint8_t big[MAC_DATA_MAX_DGRAM + 1] = {0};
    CHECK(!csl_enqueue_data(dst, big, sizeof big, 1, 0, CSL_KEY_NETWORK));
    CHECK(!csl_enqueue_data(dst, big, 0, 1, 0, CSL_KEY_NETWORK));
    CHECK(!csl_enqueue_data(own, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    static const uint8_t ff[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    CHECK(!csl_enqueue_data(ff, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    CHECK(!csl_enqueue_broadcast(big, MAC_BCAST_MAX_PKT + 1, 1, 0, CSL_KEY_NETWORK));

    /* One job each for as many devices as there are jobs (more queues
     * than jobs are never used, src/csl.h CSL_NEIGHBORS), then the next
     * device is refused: the pool is full, with the broadcast's slot kept. */
    CHECK_EQ(CSL_NEIGHBORS, CSL_JOB_POOL + 1u);
    for (unsigned i = 0; i < CSL_JOB_POOL; i++) {
        dst[0] = (uint8_t)(i + 1);
        CHECK(csl_enqueue_data(dst, body, sizeof body, (uint16_t)i, 0, CSL_KEY_NETWORK));
    }
    CHECK_EQ(csl_free_jobs(), 0);
    dst[0] = 99;
    CHECK(!csl_enqueue_data(dst, body, sizeof body, 99, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_broadcast(body, sizeof body, 100, 0, CSL_KEY_NETWORK));
    /* Fill the pool. */
    dst[0] = 1;
    while (csl_free_jobs()) {
        CHECK(csl_enqueue_data(dst, body, sizeof body, 200, 0, CSL_KEY_NETWORK));
    }
    CHECK(!csl_enqueue_data(dst, body, sizeof body, 201, 0, CSL_KEY_NETWORK));
    csl_flush();
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);
    CHECK_EQ(csl_step(), UINT32_MAX);
    CHECK(!csl_busy());
}

static void test_two_devices(void) {
    reset();
    struct device a, b;
    add_device(&a, 0xA0, 100000, 0);
    add_device(&b, 0xB0, 600000, 0);
    for (uint16_t i = 0; i < 3; i++) {
        CHECK(csl_enqueue_data(a.eui, body, sizeof body, (uint16_t)(10 + i), 0, CSL_KEY_NETWORK));
        CHECK(csl_enqueue_data(b.eui, body, sizeof body, (uint16_t)(20 + i), 0, CSL_KEY_NETWORK));
    }
    run_until(now_us + 8000000);
    CHECK_EQ(a.heard, 3);
    CHECK_EQ(b.heard, 3);
    CHECK_EQ(n_reports, 6);
    for (unsigned i = 0; i < n_reports; i++) {
        CHECK_EQ(reports[i].outcome, CSL_DELIVERED);
    }
#if RADIO_FP_COALESCE
    /* #76: each device's second and third frames follow its first one's
     * ACK without a train. */
    CHECK_EQ(a.fp_taken, 2);
    CHECK_EQ(b.fp_taken, 2);
    unsigned follows = 0;
    for (unsigned i = 0; i < n_reports; i++) {
        follows += reports[i].follow;
        CHECK(!reports[i].follow || reports[i].wake_frames == 0);
    }
    CHECK_EQ(follows, 4);
#else
    /* With both anchors known the trains alternate: each device's sample
     * comes round before the other's next one. */
    CHECK(reports[2].anchored && reports[3].anchored);
    CHECK(memcmp(reports[2].dst, reports[3].dst, 8) != 0);
    CHECK(memcmp(reports[4].dst, reports[5].dst, 8) != 0);
#endif
}

/* Anchored trains keep covering the device's sample with a clock error and
 * long gaps between refreshes (freedo README.md:137-156: device clocks
 * within -6 to +18 ppm, refreshes mostly under 300 s; here -25 to +25 ppm
 * and gaps up to an hour). */
static void test_drift(void) {
    static const int      ppms[] = {-25, -6, 0, 18, 25};
    static const unsigned gaps[] = {1, 27, 300, 3600};
    for (unsigned p = 0; p < sizeof ppms / sizeof ppms[0]; p++) {
        reset();
        struct device d;
        add_device(&d, 0xA0, 777777, ppms[p]);
        CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
        run_until(now_us + 1500000);
        CHECK_EQ(d.heard, 1);
        for (unsigned k = 0; k < sizeof gaps / sizeof gaps[0]; k++) {
            run_until(now_us + (uint64_t)gaps[k] * 1000000u);
            unsigned first = n_sent, r0 = n_reports;
            CHECK(csl_enqueue_data(d.eui, body, sizeof body, (uint16_t)(2 + k), 0,
                                   CSL_KEY_NETWORK));
            run_until(now_us + 2500000);
            CHECK_EQ(n_reports, r0 + 1);
            CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
            CHECK(reports[r0].anchored);
            CHECK_EQ(reports[r0].attempt, 1);
            /* The guard grows with the age of the anchor: 40 ms plus 30 ppm
             * each side. */
            unsigned  wakes  = count_class(MAC_WAKEUP, first);
            long long expect = 2 * (CSL_SAMPLE_GUARD_US + 30ll * gaps[k]) / 3900;
            CHECK(wakes >= expect - 3 && wakes <= expect + 4);
        }
    }
}

/* Wake train phase (#91, src/csl_steer.h), with the bridge's step
 * (tx_setup_us = CSL_STEER_GAP_US) and its lag (the ACK's end stamp late
 * by the rest of CSL_STEER_LAG_US). For every train on an anchor, short or
 * wide: the firmware's predicted sample (the anchor placed by the last ACK,
 * its grid, plus the drift estimate times the age, the coordinator's own
 * arithmetic) lies CSL_STEER_PHASE_US after a multiple of the step from
 * the train's start, so on the air CSL_STEER_TARGET_US after a wake-up
 * frame's preamble start, exactly (the wide retry: CSL_STEER_RETRY_PHASE_US
 * and CSL_STEER_RETRY_TARGET_US); the train covers the whole guard each
 * side of the anchor's sample, with at most one wake-up frame more. Once
 * the estimate has taken a few errors, the device's own sample (its next
 * ACK's, the bench's convention: end less 320 us x phase) is there too,
 * within the phase unit of the two anchors and the estimate's error over
 * the age: within 650 us here (up to 600 s at 25 ppm), never in the dead
 * zone. */
static void test_phase(void) {
    static const int      ppms[] = {12, -5, 0, 25, -25};
    static const unsigned gaps[] = {2, 25, 60, 120, 120, 300, 90, 30, 600, 45, 120, 120};
    unsigned              trains = 0, late = 0;
    int64_t               worst  = 0;
    for (unsigned p = 0; p < sizeof ppms / sizeof ppms[0]; p++) {
        reset();
        tx_setup_us      = CSL_STEER_GAP_US;
        ack_stamp_lag_us = CSL_STEER_LAG_US - CSL_STEER_GAP_US;
        struct device d;
        add_device(&d, 0xA0, 777777, ppms[p]);
        CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
        run_until(now_us + 1500000);
        CHECK_EQ(d.heard, 1);
        uint32_t anchored0 = csl_stats()->anchored, no_drift0 = csl_stats()->no_drift;
        uint32_t wide0     = csl_stats()->wide;
        for (unsigned k = 0; k < sizeof gaps / sizeof gaps[0]; k++) {
            /* The anchor the last ACK placed, as csl.c anchor_put() does. */
            uint64_t stamp = ack.end_us;
            uint16_t phase = (uint16_t)(ack.frame[21] | ack.frame[22] << 8);
            uint64_t grid  = stamp - (uint64_t)phase * CSL_UNIT_US % CSL_PERIOD_US;
            int16_t  mppm  = 0;
            bool     est   = csl_drift_of(0, &mppm);
            run_until(now_us + (uint64_t)gaps[k] * 1000000u);
            bool wide = k == 6u; /* one miss first: the retry is wide */
            d.deaf    = wide;
            unsigned first = n_sent, r0 = n_reports;
            CHECK(csl_enqueue_data(d.eui, body, sizeof body, (uint16_t)(2 + k), 0,
                                   CSL_KEY_NETWORK));
            if (wide) {
                run_until(now_us + 1500000);
                CHECK_EQ(n_reports, r0 + 1);
                CHECK_EQ(reports[r0].outcome, CSL_NO_ACK);
                d.deaf = false;
                first  = n_sent;
                r0     = n_reports;
            }
            run_until(now_us + 4000000);
            CHECK_EQ(n_reports, r0 + 1);
            CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
            CHECK(reports[r0].anchored);
            CHECK_EQ(reports[r0].attempt, wide ? 2 : 1);
            const struct sent *data = &sent[n_sent - 1];
            uint64_t start  = sent[first].start_us - tx_setup_us; /* start_us */
            uint64_t sample = grid + (data->start_us - grid + CSL_PERIOD_US / 2u) / CSL_PERIOD_US
                                         * CSL_PERIOD_US;
            uint64_t age    = sample - stamp;
            uint32_t guard  = csl_guard_us(age, wide);
            int32_t  age_s  = (int32_t)(age / 1000000u);
            int64_t  pred   = (int64_t)sample + (est ? (int32_t)mppm * age_s / 1000 : 0);
            /* The wide retry aims at its own phase (#91, "Retry phase"). */
            uint32_t phase_want  = wide ? CSL_STEER_RETRY_PHASE_US : CSL_STEER_PHASE_US;
            uint32_t target_want = wide ? CSL_STEER_RETRY_TARGET_US : CSL_STEER_TARGET_US;
            CHECK_EQ(((pred - (int64_t)start) % CSL_STEER_STEP_US + CSL_STEER_STEP_US)
                         % CSL_STEER_STEP_US,
                     phase_want);
            /* On the air: after the frame's preamble start, the ACK's stamp
             * lag off the firmware's sample. */
            int64_t air = pred - (int64_t)ack_stamp_lag_us - (int64_t)sent[first].start_us;
            CHECK_EQ((air % CSL_STEER_STEP_US + CSL_STEER_STEP_US) % CSL_STEER_STEP_US,
                     target_want);
            /* The whole guard each side; one wake-up frame more at most. */
            CHECK(start <= sample - guard);
            CHECK(sample - guard - start < CSL_STEER_STEP_US);
            CHECK(data->start_us >= sample + guard);
            /* The wake window's end, from the rendezvous counts: each
             * frame sent at t with R says end - t in [320 R, 320 R + 320). */
            uint64_t lo = 0, hi = UINT64_MAX;
            for (unsigned i = first; i < n_sent; i++) {
                struct mac_wakeup wk;
                if (mac_parse_wakeup(sent[i].frame, sent[i].len, &wk) && wk.rendezvous > 0) {
                    uint64_t t = sent[i].start_us - tx_setup_us + (uint64_t)wk.rendezvous * CSL_UNIT_US;
                    lo = t > lo ? t : lo;
                    hi = t + CSL_UNIT_US < hi ? t + CSL_UNIT_US : hi;
                }
            }
            CHECK(lo <= sample + guard && sample + guard < hi); /* it ends at sample + guard */
            unsigned wakes = count_class(MAC_WAKEUP, first);
            CHECK(wakes <= 2u * guard / CSL_STEER_STEP_US + 3u);
            trains++;
            /* The device's own sample, by this train's ACK. */
            uint16_t ph   = (uint16_t)(ack.frame[21] | ack.frame[22] << 8);
            int64_t  real = (int64_t)(ack.end_us - ack_stamp_lag_us) - (int64_t)ph * CSL_UNIT_US;
            int64_t  x    = ((real - (int64_t)sent[first].start_us) % CSL_STEER_STEP_US
                         + CSL_STEER_STEP_US)
                        % CSL_STEER_STEP_US;
            /* Clear of the dead zone, 1250-1950 us, every time. */
            CHECK(x < 1250 || x >= 1950);
            if (k >= 3u) {
                int64_t dev = (x - (int64_t)target_want + 3 * (int64_t)CSL_STEER_STEP_US / 2)
                                  % CSL_STEER_STEP_US
                              - CSL_STEER_STEP_US / 2;
                dev   = dev < 0 ? -dev : dev;
                worst = dev > worst ? dev : worst;
                CHECK(dev < 650);
                late++;
            }
        }
        /* Every train on the anchor counted; only the first had no estimate
         * (an anchor 2 s old gives no error). */
        CHECK_EQ(csl_stats()->anchored - anchored0, sizeof gaps / sizeof gaps[0] + 1u);
        CHECK(csl_stats()->no_drift - no_drift0 <= 3u);
        CHECK_EQ(csl_stats()->wide - wide0, 1u);
    }
    printf("test_csl: phase: %u trains on the predicted phase; the device's sample within %lld us "
           "of the target in %u after the first three\n",
           trains,
           (long long)worst,
           late);
}

/* The drift estimate (#91) is the rate of the device's crystal: it is kept
 * over everything that moves only the device's grid, a forgotten anchor
 * (#42), an ACK after the full train (two misses), four misses in a row,
 * a moved grid, and refined by the errors after them; it starts afresh
 * only when an entry passes to another device. A no-ACK keeps it too. */
static int16_t estimate_after(struct device *d, unsigned n, unsigned gap_s, uint16_t *id) {
    for (unsigned k = 0; k < n; k++) {
        run_until(now_us + (uint64_t)gap_s * 1000000u);
        unsigned r0 = n_reports;
        CHECK(csl_enqueue_data(d->eui, body, sizeof body, (*id)++, 0, CSL_KEY_NETWORK));
        run_until(now_us + 4000000);
        CHECK_EQ(n_reports, r0 + 1);
        CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
    }
    int16_t mppm = 0;
    CHECK(csl_drift_of(0, &mppm));
    return mppm;
}

/* Run until there are n reports, at most 10 s. */
static void run_to_reports(unsigned n) {
    uint64_t limit = now_us + 10000000u;
    while (n_reports < n && now_us < limit) {
        run_until(now_us + 1000u);
    }
    CHECK_EQ(n_reports, n);
}

/* One datagram to d, whose first `deaf` attempts get no ACK; delivered at
 * the attempt after them. */
static const struct csl_report *
send_missing(struct device *d, unsigned deaf, unsigned gap_s, uint16_t *id) {
    run_until(now_us + (uint64_t)gap_s * 1000000u);
    unsigned r0 = n_reports;
    d->deaf     = deaf > 0u;
    CHECK(csl_enqueue_data(d->eui, body, sizeof body, (*id)++, 0, CSL_KEY_NETWORK));
    for (unsigned k = 0; k < deaf; k++) {
        run_to_reports(r0 + k + 1u);
        CHECK_EQ(reports[r0 + k].outcome, CSL_NO_ACK);
    }
    d->deaf = false;
    run_to_reports(r0 + deaf + 1u);
    CHECK_EQ(reports[r0 + deaf].outcome, CSL_DELIVERED);
    return &reports[r0 + deaf];
}

static void test_drift_reset(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 777777, 15);
    uint16_t id   = 1;
    int16_t  mppm = 0;
    CHECK(!csl_drift_of(0, &mppm)); /* no anchor */
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, id++, 0, CSL_KEY_NETWORK));
    run_until(now_us + 1500000);
    CHECK(!csl_drift_of(0, &mppm)); /* the first ACK: no error yet */
    CHECK(csl_drift_of(0, &mppm) == false && mppm == 0);
    mppm = estimate_after(&d, 3, 100, &id);
    CHECK(mppm > 13000 && mppm < 17000);
    CHECK(!csl_drift_of(1, &mppm) && !csl_drift_of(CSL_ANCHORS, &mppm));
    CHECK_EQ(csl_stats()->drift_kept, 0u);

    /* Forgotten (the device pairs again, #42): no anchor, so none shown;
     * the full train's ACK places one, and the estimate is back as it was
     * (no error over a dropped anchor), then refined. */
    int16_t kept = 0;
    csl_anchor_forget(d.eui);
    CHECK(!csl_drift_of(0, &kept));
    const struct csl_report *r = send_missing(&d, 0, 1, &id);
    CHECK(!r->anchored);
    CHECK(csl_anchor_known(d.eui));
    CHECK(csl_drift_of(0, &kept) && kept == mppm);
    CHECK_EQ(csl_stats()->drift_kept, 1u);
    mppm = estimate_after(&d, 2, 100, &id);
    CHECK(mppm > 13000 && mppm < 17000);

    /* One miss: the estimate stays (the wide retry uses it), and the wide
     * retry's ACK refines it as any on the anchor. */
    d.deaf      = true;
    unsigned r0 = n_reports;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, id++, 0, CSL_KEY_NETWORK));
    run_until(now_us + 1500000);
    CHECK_EQ(reports[r0].outcome, CSL_NO_ACK);
    CHECK(csl_drift_of(0, &kept) && kept == mppm);
    d.deaf = false;
    run_until(now_us + 4000000);
    CHECK_EQ(reports[r0 + 1].outcome, CSL_DELIVERED);
    CHECK(reports[r0 + 1].anchored);
    CHECK(csl_drift_of(0, &kept));
    CHECK_EQ(csl_stats()->drift_kept, 1u);

    /* Two misses on the anchor at the device's grid (the 17 misses of one
     * valve, run-1216d-psa): the full train finds it where its grid was,
     * and its error, within 30 ppm of the age, refines the estimate. Until
     * 2026-12-17 this reset it (02:13:45 of that run). */
    mppm = estimate_after(&d, 2, 100, &id);
    r    = send_missing(&d, 2, 100, &id);
    CHECK(!r->anchored);
    CHECK_EQ(r->anchor.kind, CSL_AERR_OK);
    CHECK(csl_drift_on_grid(r->anchor.err_us, r->anchor.age_ms));
    CHECK(csl_drift_of(0, &kept));
    CHECK(kept > 13000 && kept < 17000);
    CHECK_EQ(csl_stats()->drift_kept, 2u);

    /* The device restarts at another phase: short and wide trains miss,
     * the full train finds it 0.5 s off its grid: a moved grid, left out;
     * the estimate is kept as it was. */
    mppm = kept;
    d.first_sample_us += 500000;
    r = send_missing(&d, 2, 1, &id);
    CHECK(!r->anchored);
    CHECK_EQ(r->anchor.kind, CSL_AERR_OK);
    CHECK(!csl_drift_on_grid(r->anchor.err_us, r->anchor.age_ms));
    CHECK(csl_drift_of(0, &kept) && kept == mppm);
    CHECK_EQ(csl_stats()->drift_kept, 3u);
    /* The next short train is on the new grid, with the estimate. */
    r = send_missing(&d, 0, 100, &id);
    CHECK(r->anchored && r->attempt == 1u);
    mppm = estimate_after(&d, 2, 100, &id);
    CHECK(mppm > 13000 && mppm < 17000);

    /* A grid moved by 5 ms over a 100 s anchor, found by the full train
     * after two misses: 15 ppm x 100 s + 5 ms is within 100 ppm of the
     * age, but not within 30 ppm plus two units (csl_drift_on_grid()): a
     * move, the estimate unchanged. */
    d.first_sample_us += 5000;
    r = send_missing(&d, 2, 100, &id);
    CHECK(!r->anchored);
    CHECK_EQ(r->anchor.kind, CSL_AERR_OK);
    CHECK(r->anchor.age_ms >= 100000u);
    CHECK(r->anchor.err_us > 5000
          && (uint32_t)r->anchor.err_us < 100u * (r->anchor.age_ms / 1000u));
    CHECK(!csl_drift_on_grid(r->anchor.err_us, r->anchor.age_ms));
    CHECK(csl_drift_of(0, &kept) && kept == mppm);
    CHECK_EQ(csl_stats()->drift_kept, 4u);
    /* A grid moved by 10 ms over a 25 s anchor: inside the short train's
     * guard, delivered at once, but beyond 100 ppm of the age: a move, the
     * estimate unchanged (it was reset until 2026-12-17). */
    run_until(now_us + 25000000u);
    d.first_sample_us += 10000;
    r = send_missing(&d, 0, 0, &id);
    CHECK(r->anchored && r->attempt == 1u);
    CHECK_EQ(r->anchor.kind, CSL_AERR_OK);
    CHECK(r->anchor.age_ms >= 20000u && r->anchor.age_ms < 30000u);
    CHECK(r->anchor.err_us > 100 * (int32_t)(r->anchor.age_ms / 1000u));
    CHECK(csl_drift_of(0, &kept) && kept == mppm);
    CHECK_EQ(csl_stats()->drift_kept, 5u);

    /* Four misses in a row drop the anchor; when the device answers again
     * (a full train), the estimate is back. */
    d.deaf = true;
    for (unsigned k = 0; k < 2u; k++) {
        r0 = n_reports;
        CHECK(csl_enqueue_data(d.eui, body, sizeof body, id++, 0, CSL_KEY_NETWORK));
        run_until(now_us + 12000000);
        CHECK(n_reports > r0 && reports[n_reports - 1u].final);
    }
    CHECK(!csl_anchor_known(d.eui));
    CHECK(!csl_drift_of(0, &kept));
    r = send_missing(&d, 0, 1, &id);
    CHECK(!r->anchored);
    CHECK(csl_drift_of(0, &kept) && kept == mppm);
    CHECK_EQ(csl_stats()->drift_kept, 6u);

    /* With the table full, a new device takes the least recently
     * refreshed entry over, this one: no estimate for it. */
    uint8_t other[8] = {0xC0, 0, 0x33, 0x44, 0x55, 0xC5, 0x1B, 0x00};
    for (unsigned i = 1; i <= CSL_ANCHORS; i++) {
        now_us += 1000;
        other[1] = (uint8_t)i;
        csl_anchor_store(other, 100, now_us);
        CHECK(csl_drift_of(0, &mppm) == (i < CSL_ANCHORS));
    }
    CHECK(!csl_anchor_known(d.eui));
    CHECK_EQ(csl_stats()->drift_kept, 6u);
}

/* Regression of 02:13:45-02:22 of run-1216d-psa (#91), with the bridge's
 * step and lag (as test_phase()): valve B at -3.4 ppm, its estimate
 * built over 120 s anchors; a datagram misses on the short train and on
 * the wide retry and is delivered on the full train; the next datagram
 * comes 489 s later, misses on its first attempt (forced here: the 17
 * misses of that valve at normal phase are not explained) and goes on the
 * wide retry. On the bench the full train had reset the estimate, so both
 * attempts were steered to the bare grid, -3.4 ppm x 489 s = -1663 us off,
 * and both landed at the zone's edge (about 2100 us on the SDR; 1937 us by
 * this model): 3600 - 1663 = 1937 and 3600 - 1673 = 1927, in 1250-1950.
 * Now (a) the estimate is kept, so the first attempt is at its target,
 * and (b) the wide retry aims 1108 us later in the step, so even without
 * an estimate it lands at 650 - 1673 + 4058 = 3035 us. Part two: a device
 * with no estimate at all (its first anchor from a full train) at 489 s,
 * which only (b) helps. Positions in the bench's convention (the ACK's end
 * on the air less 320 us x its phase), after the first wake-up frame's
 * preamble start, modulo the step. */
static int32_t air_pos(uint64_t real, uint64_t frame_start) {
    int64_t x = ((int64_t)real - (int64_t)frame_start) % (int64_t)CSL_STEER_STEP_US;
    return (int32_t)(x < 0 ? x + (int64_t)CSL_STEER_STEP_US : x);
}

static bool in_zone(int32_t x) {
    return x >= (int32_t)CSL_STEER_ZONE_LO_US && x < (int32_t)CSL_STEER_ZONE_HI_US;
}

/* x's distance from target, modulo the step, centred on 0. */
static int32_t from_target(int32_t x, uint32_t target) {
    int32_t step = (int32_t)CSL_STEER_STEP_US;
    int32_t e    = ((x - (int32_t)target) % step + step + step / 2) % step - step / 2;
    return e;
}

/* The two attempts of a datagram to d: the first forced to miss, the wide
 * retry delivered; their on-air sample positions. */
static void miss_then_wide(struct device *d, uint16_t id, int32_t *x1, int32_t *x2) {
    unsigned first = n_sent, r0 = n_reports;
    d->deaf = true;
    CHECK(csl_enqueue_data(d->eui, body, sizeof body, id, 0, CSL_KEY_NETWORK));
    run_to_reports(r0 + 1u);
    CHECK_EQ(reports[r0].outcome, CSL_NO_ACK);
    CHECK(reports[r0].anchored);
    *x1     = air_pos(d->last_real_us, sent[first].start_us);
    d->deaf = false;
    first   = n_sent;
    run_to_reports(r0 + 2u);
    CHECK_EQ(reports[r0 + 1].outcome, CSL_DELIVERED);
    CHECK(reports[r0 + 1].anchored && reports[r0 + 1].attempt == 2u);
    CHECK(reports[r0 + 1].wake_frames >= WIDE_MIN);
    *x2 = air_pos(d->last_real_us, sent[first].start_us);
}

static void test_regression_0221(void) {
    reset();
    tx_setup_us      = CSL_STEER_GAP_US;
    ack_stamp_lag_us = CSL_STEER_LAG_US - CSL_STEER_GAP_US;
    struct device d;
    add_device(&d, 0xB0, 333333, -3);
    d.ppm10     = -4; /* -3.4 ppm */
    uint16_t id = 1;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, id++, 0, CSL_KEY_NETWORK));
    run_until(now_us + 1500000);
    int16_t est = estimate_after(&d, 6, 120, &id);
    CHECK(est > -4400 && est < -2400);

    /* 02:13:38-02:13:45: short train and wide retry miss, the full train
     * delivers. The estimate is kept. */
    uint32_t                 kept0 = csl_stats()->drift_kept;
    const struct csl_report *r     = send_missing(&d, 2, 120, &id);
    CHECK(!r->anchored);
    int16_t after = 0;
    CHECK(csl_drift_of(0, &after));
    CHECK(after > -4400 && after < -2400);
    CHECK_EQ(csl_stats()->drift_kept, kept0 + 1u);

    /* 489 s later. The drift the bench left unpredicted, on the old phase,
     * at the retry's sample 3 s later too: both in the zone. */
    run_until(now_us + 489000000u - 4000000u);
    int32_t before1 = (int32_t)CSL_STEER_TARGET_US - 34 * 489 / 10;
    int32_t before2 = (int32_t)CSL_STEER_TARGET_US - 34 * 492 / 10;
    CHECK(in_zone(before1) && in_zone(before2));
    int32_t  x1 = 0, x2 = 0;
    uint32_t wide0 = csl_stats()->wide;
    miss_then_wide(&d, id++, &x1, &x2);
    CHECK_EQ(csl_stats()->wide, wide0 + 1u);
    /* Now: each at its own target within the phase unit and the
     * estimate's error (1 ppm x 489 s), clear of the zone. */
    int32_t e1 = from_target(x1, CSL_STEER_TARGET_US),
            e2 = from_target(x2, CSL_STEER_RETRY_TARGET_US);
    CHECK(e1 > -900 && e1 < 900);
    CHECK(e2 > -900 && e2 < 900);
    CHECK(!in_zone(x1) && !in_zone(x2));
    /* The retry's change from the first attempt: 1108 us, within the
     * phase unit and the step's error. */
    int32_t d12 = from_target(x2 - x1, CSL_STEER_RETRY_D_US);
    CHECK(d12 > -400 && d12 < 400);
    printf("test_csl: 02:21:53 regression: before (no estimate, one phase) %d and %d us, "
           "now %d and %d us after a frame's preamble start\n",
           (int)before1,
           (int)before2,
           (int)x1,
           (int)x2);

    /* Part two: no estimate. A device whose only anchor is a full train's
     * (its first ACK), 489 s old, at -3.4 ppm: the first attempt goes to
     * the bare grid (the zone's edge), the wide retry 1108 us on, clear. */
    reset();
    tx_setup_us      = CSL_STEER_GAP_US;
    ack_stamp_lag_us = CSL_STEER_LAG_US - CSL_STEER_GAP_US;
    add_device(&d, 0xB0, 333333, -3);
    d.ppm10 = -4;
    id      = 1;
    r       = send_missing(&d, 0, 0, &id);
    CHECK(!r->anchored);
    CHECK(!csl_drift_of(0, &after));
    run_until(now_us + 489000000u);
    uint32_t nod0 = csl_stats()->no_drift;
    miss_then_wide(&d, id++, &x1, &x2);
    CHECK_EQ(csl_stats()->no_drift, nod0 + 2u);
    e1 = from_target(x1, CSL_STEER_TARGET_US);
    CHECK(e1 > -1663 - 400 && e1 < -1663 + 400); /* the drift, unpredicted */
    e2 = from_target(x2, CSL_STEER_RETRY_TARGET_US);
    CHECK(e2 > -1673 - 400 && e2 < -1673 + 400);
    CHECK(!in_zone(x2));
    CHECK(x2 >= (int32_t)CSL_STEER_ZONE_HI_US + 300);
    printf("test_csl: no estimate at 489 s, -3.4 ppm: first attempt %d us, wide retry %d us\n",
           (int)x1,
           (int)x2);
}

/* S2-1 (#68): the anchor error of every Enhanced ACK, against the drift of
 * the device's clock; and S2-2 (#69): each report's airtime is the charge
 * of the frames its attempt sent. The model device samples at
 * first + k x (1 s + ppm); the anchor sits up to one phase unit (320 us)
 * after a sample, so the error is k x ppm within a unit. */
static uint32_t charge_of(unsigned from, unsigned to) {
    uint32_t us = 0;
    for (unsigned i = from; i < to; i++) {
        us += AIRTIME_FRAME_US(sent[i].len);
    }
    return us;
}

static void test_anchor_error(void) {
    /* Past the 30 ppm the guard allows for (src/csl_guard.h): the 40 ms
     * base covers another 10 ppm over an hour (+-30 ppm only while the
     * floor was 10 ms, fa9331f). */
    static const int      ppms[] = {-40, -6, 0, 25, 40};
    static const unsigned gaps[] = {1, 27, 300, 3600};
    for (unsigned p = 0; p < sizeof ppms / sizeof ppms[0]; p++) {
        reset();
        struct device d;
        add_device(&d, 0xA0, 777777, ppms[p]);
        CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
        run_until(now_us + 1500000);
        CHECK_EQ(n_reports, 1);
        CHECK_EQ(reports[0].anchor.kind, CSL_AERR_FIRST); /* no anchor before it */
        CHECK_EQ(reports[0].air_us, charge_of(0, n_sent));
        uint64_t last_ack = ack.end_us;
        for (unsigned k = 0; k < sizeof gaps / sizeof gaps[0]; k++) {
            run_until(now_us + (uint64_t)gaps[k] * 1000000u);
            unsigned first = n_sent, r0 = n_reports;
            CHECK(csl_enqueue_data(d.eui, body, sizeof body, (uint16_t)(2 + k), 0,
                                   CSL_KEY_NETWORK));
            run_until(now_us + 2500000);
            CHECK_EQ(n_reports, r0 + 1);
            const struct csl_report *r = &reports[r0];
            CHECK_EQ(r->outcome, CSL_DELIVERED);
            CHECK_EQ(r->air_us, charge_of(first, n_sent));
            CHECK_EQ(r->anchor.kind, CSL_AERR_OK);
            CHECK_EQ(r->anchor.slot, 0);
            CHECK_EQ(r->anchor.age_ms, (uint32_t)((ack.end_us - last_ack) / 1000u));
            long long periods = (long long)((ack.end_us - last_ack + 500000u) / 1000000u);
            long long expect  = periods * ppms[p];
            long long got     = r->anchor.err_us;
            CHECK(got - expect > -330 && got - expect < 330);
            last_ack = ack.end_us;
        }
    }

    /* A device whose clock is off by more than the guard: the error still
     * shows, centred on 0 within half a period. */
    reset();
    struct device d;
    add_device(&d, 0xA0, 777777, -150);
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    run_until(now_us + 1500000);
    run_until(now_us + 2000000000u); /* 2000 s: -300 ms */
    unsigned r0 = n_reports;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    run_until(now_us + 10000000);
    for (unsigned i = r0; i < n_reports; i++) {
        if (reports[i].outcome == CSL_DELIVERED) {
            CHECK_EQ(reports[i].anchor.kind, CSL_AERR_OK);
            CHECK(reports[i].anchor.err_us < -290000 && reports[i].anchor.err_us > -320000);
        } else {
            CHECK_EQ(reports[i].anchor.kind, CSL_AERR_NONE);
        }
    }
    CHECK_EQ(reports[n_reports - 1].outcome, CSL_DELIVERED);

    /* An ACK whose end stamp is not its own: no error, counted as such. */
    reset();
    add_device(&d, 0xA0, 777777, 10);
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    run_until(now_us + 1500000);
    ack_no_stamp = true;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    run_until(now_us + 2500000);
    CHECK_EQ(n_reports, 2);
    CHECK_EQ(reports[1].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[1].anchor.kind, CSL_AERR_NO_STAMP);

    /* A broadcast and a busy listen carry no error; the busy one no airtime. */
    reset();
    add_device(&d, 0xA0, 777777, 0);
    CHECK(csl_enqueue_broadcast(body, sizeof body, 9, 0, CSL_KEY_NETWORK));
    run_until(now_us + 1500000);
    CHECK_EQ(n_reports, 1);
    CHECK_EQ(reports[0].anchor.kind, CSL_AERR_NONE);
    CHECK_EQ(reports[0].air_us, charge_of(0, n_sent));
    channel_busy = true;
    CHECK(csl_enqueue_broadcast(body, sizeof body, 10, 0, CSL_KEY_NETWORK));
    run_until(now_us + 50000);
    CHECK(n_reports >= 2);
    CHECK_EQ(reports[1].outcome, CSL_BUSY);
    CHECK_EQ(reports[1].air_us, 0);
}

/* Anchor errors beyond the guard (#89; fa9331f's test_anchor_error() kept
 * inside it): the ACK that ends the misses still gives the device's error
 * against the old anchor, whatever the train that found it.
 *   - Clock drift past the guard's 30 ppm: +-60 ppm over an hour puts the
 *     sample 216 ms off, past the short train's 40 ms + 108 ms, inside the
 *     wide retry's twice that. The retry's ACK: error = periods x ppm
 *     within a phase unit, the age the anchor's.
 *   - A grid moved past the wide guard: 120 ms each way, right after the
 *     anchor. Short train and wide retry miss, the full train's ACK gives
 *     the move; the next frame goes on a short train on the new anchor. */
static void anchor_device(struct device *d, uint16_t id);

static void test_anchor_error_beyond_guard(void) {
    static const int ppms[] = {-60, 60};
    for (unsigned p = 0; p < 2; p++) {
        reset();
        struct device d;
        add_device(&d, 0xA0, 777777, ppms[p]);
        anchor_device(&d, 1);
        uint64_t last_ack = ack.end_us;
        run_until(now_us + 3600000000ull);
        /* Past the short train's guard, inside the wide one's. */
        long long off   = 3600ll * ppms[p];
        uint32_t  guard = csl_guard_us(3600000000ull, false);
        CHECK(off * off > (long long)guard * guard);
        CHECK(off * off < 4ll * guard * guard);
        unsigned r0 = n_reports;
        CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
        run_until(now_us + 6000000);
        CHECK_EQ(n_reports, r0 + 2);
        CHECK_EQ(reports[r0].outcome, CSL_NO_ACK);
        CHECK(reports[r0].anchored);
        CHECK_EQ(reports[r0].anchor.kind, CSL_AERR_NONE);
        const struct csl_report *r = &reports[r0 + 1];
        CHECK_EQ(r->outcome, CSL_DELIVERED);
        CHECK_EQ(r->attempt, 2);
        CHECK(r->anchored);
        CHECK_EQ(r->anchor.kind, CSL_AERR_OK);
        CHECK_EQ(r->anchor.age_ms, (uint32_t)((ack.end_us - last_ack) / 1000u));
        long long periods = (long long)((ack.end_us - last_ack + 500000u) / 1000000u);
        long long got     = r->anchor.err_us;
        CHECK(got - periods * ppms[p] > -330 && got - periods * ppms[p] < 330);
    }

    static const int moves_ms[] = {-120, 120};
    for (unsigned m = 0; m < 2; m++) {
        reset();
        struct device d;
        add_device(&d, 0xA0, 777777, 0);
        anchor_device(&d, 1);
        long long move = moves_ms[m] * 1000ll;
        CHECK(move * move > 4ll * CSL_SAMPLE_GUARD_US * CSL_SAMPLE_GUARD_US + 100000000ll);
        d.first_sample_us = (uint64_t)((long long)d.first_sample_us + move);
        unsigned r0 = n_reports;
        CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
        run_until(now_us + 9000000);
        CHECK_EQ(n_reports, r0 + 3);
        CHECK_EQ(reports[r0].outcome, CSL_NO_ACK);
        CHECK_EQ(reports[r0 + 1].outcome, CSL_NO_ACK);
        CHECK(reports[r0].anchored && reports[r0 + 1].anchored);
        const struct csl_report *r = &reports[r0 + 2];
        CHECK_EQ(r->outcome, CSL_DELIVERED);
        CHECK_EQ(r->attempt, 3);
        CHECK(!r->anchored);
        CHECK_EQ(r->anchor.kind, CSL_AERR_OK);
        CHECK(r->anchor.err_us - move > -330 && r->anchor.err_us - move < 330);
        /* The new anchor holds: a short train, first attempt. */
        CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
        run_until(now_us + 3000000);
        CHECK_EQ(n_reports, r0 + 4);
        CHECK_EQ(reports[r0 + 3].outcome, CSL_DELIVERED);
        CHECK_EQ(reports[r0 + 3].attempt, 1);
        CHECK(reports[r0 + 3].anchored);
        CHECK(reports[r0 + 3].wake_frames <= SHORT_MAX + 1u);
        CHECK(reports[r0 + 3].anchor.err_us > -330 && reports[r0 + 3].anchor.err_us < 330);
    }
}

/* #67 (review of 6c58bde): csl_drop_pairing() and csl_drop_plain_broadcasts()
 * drop queued jobs, end a transaction that has sent nothing yet, and leave
 * one on the air to finish. */
static void test_drop_jobs(void) {
    static struct ccm_key pair;
    ccm_set_key(&pair, v_key2.p);
    reset();
    struct csl_config cfg = {.pan = TEST_PAN, .key = {&key, &pair}, .counter = 5, .counter_limit = UINT32_MAX};
    memcpy(cfg.own, own, 8);
    csl_init(&cfg);
    struct device d, e;
    add_device(&d, 0xA0, 600000, 0);
    add_device(&e, 0xB0, 300000, 0);
    /* Anchors for both, so their next frames wait for a sample. */
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(e.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    run_until(now_us + 3000000);
    CHECK_EQ(n_reports, 2);

    /* d: a pairing job set up and waiting for its sample, a network one
     * behind it; e: a pairing job queued; a plain and a pairing broadcast. */
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, CSL_JOB_PAIRING, CSL_KEY_PAIRING));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 4, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(e.eui, body, sizeof body, 5, CSL_JOB_PAIRING, CSL_KEY_PAIRING));
    CHECK(csl_enqueue_broadcast(body, sizeof body, 6, 0, CSL_KEY_NETWORK));
    unsigned sent0 = n_sent, r0 = n_reports;
    (void)csl_step(); /* sets one transaction up */
    CHECK(!csl_idle());
    CHECK_EQ(n_sent, sent0);
    CHECK_EQ(csl_pairing_jobs(), 2);
    CHECK_EQ(csl_drop_pairing(), 2);
    CHECK_EQ(csl_pairing_jobs(), 0);
    CHECK_EQ(csl_broadcasts_queued(), 1);
    CHECK_EQ(csl_drop_plain_broadcasts(), 1);
    CHECK_EQ(csl_broadcasts_queued(), 0);
    CHECK_EQ(n_reports, r0 + 3);
    for (unsigned i = r0; i < n_reports; i++) {
        CHECK_EQ(reports[i].outcome, CSL_ABANDONED);
        CHECK(reports[i].final);
        CHECK_EQ(reports[i].air_us, 0);
        CHECK(reports[i].id == 3 || reports[i].id == 5 || reports[i].id == 6);
    }
    CHECK_EQ(n_sent, sent0);
    /* The network job of d still goes, and nothing of the dropped ones. */
    run_until(now_us + 3000000);
    CHECK_EQ(n_reports, r0 + 4);
    CHECK_EQ(reports[r0 + 3].id, 4);
    CHECK_EQ(reports[r0 + 3].outcome, CSL_DELIVERED);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);

    /* A pairing broadcast on the air is left to finish. */
    CHECK(csl_enqueue_broadcast(body, sizeof body, 7, CSL_JOB_PAIRING, CSL_KEY_PAIRING));
    r0              = n_reports;
    unsigned sent1  = n_sent;
    for (unsigned k = 0; k < 100000u && n_sent == sent1; k++) {
        uint32_t w = csl_step();
        if (n_sent == sent1) {
            now_us += w == UINT32_MAX || w == 0u ? 100u : w;
        }
    }
    CHECK(n_sent > sent1); /* its train has started */
    CHECK(!csl_idle());
    CHECK_EQ(csl_drop_pairing(), 0);
    run_until(now_us + 1500000);
    CHECK_EQ(n_reports, r0 + 1);
    CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
}

static void test_pairing_flag(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    static struct ccm_key pair;
    ccm_set_key(&pair, v_key2.p);
    struct csl_config cfg = {.pan = TEST_PAN, .key = {&key, &pair}, .counter = 5, .counter_limit = UINT32_MAX};
    port_seed = 1;
    memcpy(cfg.own, own, 8);
    csl_init(&cfg);
    CHECK(csl_enqueue_broadcast(body, sizeof body, 1, CSL_JOB_PAIRING, CSL_KEY_PAIRING));
    run_until(now_us + 1200000);
    CHECK(n_sent > 200);
    for (unsigned i = 0; i < n_sent; i++) {
        CHECK_EQ(sent[i].flags, TXGATE_PAIRING);
    }
    uint8_t out[MAC_FRAME_MAX];
    size_t  n = 0;
    CHECK_EQ(mac_open(&pair, sent[n_sent - 1].frame, sent[n_sent - 1].len, out, sizeof out, &n),
             MAC_OPEN_OK);
    CHECK_EQ(mac_open(&key, sent[n_sent - 1].frame, sent[n_sent - 1].len, out, sizeof out, &n),
             MAC_OPEN_MIC);
}

/* #37: nothing starts at or above the counter reservation, and the limit
 * only moves up. */
static void test_counter_limit(void) {
    reset();
    struct csl_config cfg = {.pan = TEST_PAN, .key = {&key, NULL}, .counter = 1000, .counter_limit = 1000};
    port_seed = 1;
    memcpy(cfg.own, own, 8);
    csl_init(&cfg);
    uint8_t pkt[20] = {0x7B, 0x3B, 58, 1, 134};
    CHECK(csl_enqueue_broadcast(pkt, sizeof pkt, 9, 0, CSL_KEY_NETWORK));
    run_until(now_us + 3000000);
    CHECK_EQ(n_sent, 0);
    CHECK_EQ(n_reports, 0);
    CHECK_EQ(csl_counter(), 1000);

    csl_set_counter_limit(1001);
    CHECK_EQ(csl_counter_limit(), 1001);
    run_until(now_us + 1500000);
    CHECK(n_sent > 0);
    CHECK_EQ(n_reports, 1);
    CHECK_EQ(reports[0].outcome, CSL_DELIVERED);
    CHECK_EQ(csl_counter(), 1001);

    /* Used up again: the next one waits; a lower limit changes nothing. */
    unsigned before = n_sent;
    CHECK(csl_enqueue_broadcast(pkt, sizeof pkt, 9, 0, CSL_KEY_NETWORK));
    csl_set_counter_limit(500);
    CHECK_EQ(csl_counter_limit(), 1001);
    run_until(now_us + 3000000);
    CHECK_EQ(n_sent, before);
    CHECK_EQ(csl_counter(), 1001);
    csl_set_counter_limit(1002);
    run_until(now_us + 1500000);
    CHECK(n_sent > before);
    CHECK_EQ(csl_counter(), 1002);
}

/* #19: the pairing-window Router Advertisement pair: the network-key copy
 * with Frame Pending (59 e8), then the pairing-key copy (49 e8), with
 * consecutive seq and counter (freedo docs/PROTOCOL.md:668-672). */
static void test_ra_pair(void) {
    reset();
    static struct ccm_key pair;
    ccm_set_key(&pair, v_key2.p);
    struct csl_config cfg = {.pan = TEST_PAN, .key = {&key, &pair}, .counter = 70, .counter_limit = UINT32_MAX};
    port_seed = 9;
    memcpy(cfg.own, own, 8);
    csl_init(&cfg);
    uint8_t pkt[84] = {0x7B, 0x3B, 58, 1, 134};
    CHECK_EQ(csl_broadcasts_queued(), 0);
    CHECK(csl_room_for_broadcasts(2));
    CHECK(csl_enqueue_broadcast(
        pkt, sizeof pkt, 0xFFFF, CSL_JOB_PAIRING | CSL_JOB_PENDING, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_broadcast(pkt, sizeof pkt, 0xFFFF, CSL_JOB_PAIRING, CSL_KEY_PAIRING));
    CHECK_EQ(csl_broadcasts_queued(), 2);
    run_until(now_us + 2600000);
    CHECK_EQ(csl_broadcasts_queued(), 0);
    CHECK_EQ(n_reports, 2);
    const struct sent *b[2] = {NULL, NULL};
    unsigned           nb = 0;
    for (unsigned i = 0; i < n_sent; i++) {
        if (mac_classify(sent[i].frame, sent[i].len) == MAC_BROADCAST && nb < 2) {
            b[nb++] = &sent[i];
        }
    }
    CHECK_EQ(nb, 2);
    if (nb == 2) {
        CHECK_EQ(b[0]->frame[0], 0x59);
        CHECK_EQ(b[1]->frame[0], 0x49);
        CHECK_EQ(b[1]->frame[2], (uint8_t)(b[0]->frame[2] + 1));
        uint8_t out[MAC_FRAME_MAX];
        size_t  n = 0, n2 = 0;
        CHECK_EQ(mac_open(&key, b[0]->frame, b[0]->len, out, sizeof out, &n), MAC_OPEN_OK);
        uint16_t c0 = (uint16_t)(b[0]->frame[14] | b[0]->frame[15] << 8);
        CHECK_EQ(mac_open(&pair, b[1]->frame, b[1]->len, out, sizeof out, &n2), MAC_OPEN_OK);
        uint16_t c1 = (uint16_t)(b[1]->frame[14] | b[1]->frame[15] << 8);
        CHECK_EQ(c0, 70);
        CHECK_EQ(c1, 71);
        CHECK_EQ(n, n2);
        CHECK_MEM(out + 2, pkt, sizeof pkt);
        CHECK_EQ(b[0]->flags, TXGATE_PAIRING);
        CHECK_EQ(b[1]->flags, TXGATE_PAIRING);
    }
    /* Not enough room for two: the caller queues neither. */
    reset();
    uint8_t dst[8] = {0, 1, 2, 3, 4, 0xC5, 0x1B, 0x00};
    while (csl_enqueue_data(dst, body, sizeof body, 1, 0, CSL_KEY_NETWORK)) {
    }
    CHECK(!csl_room_for_broadcasts(2));
    CHECK(csl_room_for_broadcasts(1));
}

/* #19: the beacon takes the next seq and counter; a transaction that then
 * finds the channel busy does not hand that counter out again, and nothing
 * is taken at the reservation limit. */
static void test_take_seq_counter(void) {
    reset();
    struct csl_config cfg = {.pan = TEST_PAN, .key = {&key, NULL}, .counter = 300, .counter_limit = 303};
    port_seed = 0x20;
    memcpy(cfg.own, own, 8);
    csl_init(&cfg);
    CHECK_EQ(csl_step(), UINT32_MAX); /* the radio task's idle pass seeds */
    uint8_t  seq = 0;
    uint32_t ctr = 0;
    CHECK(csl_take_seq_counter(&seq, &ctr));
    CHECK_EQ(seq, 0x20);
    CHECK_EQ(ctr, 300);
    CHECK_EQ(csl_counter(), 301);

    /* A broadcast seals with 301, the beacon takes 302 during its listen,
     * the listen finds the channel busy: the retry must not reuse 302. */
    uint8_t pkt[20] = {0x7B, 0x3B, 58, 1, 134};
    CHECK(csl_enqueue_broadcast(pkt, sizeof pkt, 9, 0, CSL_KEY_NETWORK));
    channel_busy = true;
    CHECK_EQ(csl_step(), CSL_LBT_LISTEN_US); /* sealed with 301, listening now */
    CHECK(csl_take_seq_counter(&seq, &ctr));
    CHECK_EQ(seq, 0x22);
    CHECK_EQ(ctr, 302);
    run_until(now_us + 30000); /* listen, busy */
    CHECK(n_reports >= 1);
    CHECK_EQ(reports[0].outcome, CSL_BUSY);
    CHECK_EQ(csl_counter(), 303);
    CHECK(!csl_take_seq_counter(&seq, &ctr)); /* at the limit */
    CHECK_EQ(csl_counter(), 303);
    channel_busy = false;
    csl_set_counter_limit(400);
    run_until(now_us + 1500000);
    const struct sent *b = &sent[n_sent - 1];
    CHECK_EQ(mac_classify(b->frame, b->len), MAC_BROADCAST);
    CHECK_EQ(b->frame[14] | b->frame[15] << 8, 303);
}

/* csl_quiet_for(), the beacon's gate (#19 review L2): quiet only while no
 * transaction holds the air and the waiting one's listen is far enough
 * away; csl_busy() is the same at 10 ms. */
static void test_quiet_for(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 300000, 0);
    CHECK(csl_quiet_for(UINT32_MAX)); /* idle, nothing queued */
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    CHECK(csl_quiet_for(UINT32_MAX)); /* idle: no listen is set up before csl_step() */
    run_until(now_us + 1500000);      /* bootstrap; the ACK gives an anchor */
    CHECK(csl_anchor_known(d.eui));
    CHECK(csl_quiet_for(UINT32_MAX));

    /* The next job waits for the device's sample, its listen far ahead. */
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    uint32_t to_listen = csl_step();
    CHECK(to_listen > 100000u && to_listen < CSL_PERIOD_US);
    CHECK(csl_quiet_for(to_listen));
    CHECK(!csl_quiet_for(to_listen + 1u));
    CHECK(!csl_busy());
    now_us += to_listen - 15000u; /* the listen 15 ms away: still quiet for the beacon */
    CHECK(csl_quiet_for(15000u));
    CHECK(!csl_busy());
    now_us += 1; /* 14.999 ms: a beacon now could shorten it */
    CHECK(!csl_quiet_for(15000u));
    CHECK(!csl_busy());
    now_us += 5000u; /* under 10 ms: the bus is reserved as well */
    CHECK(!csl_quiet_for(15000u));
    CHECK(csl_busy());

    /* Listening, then sending the train: never quiet. */
    unsigned before = listens;
    CHECK_EQ(csl_step(), 9999u); /* still waiting for the listen */
    now_us += 9999u;
    (void)csl_step();
    CHECK_EQ(listens, before + 1u);
    CHECK(!csl_quiet_for(0));
    CHECK(csl_busy());
    run_until(now_us + 200000);
    CHECK_EQ(d.heard, 2);
    CHECK(csl_quiet_for(UINT32_MAX));
    CHECK(!csl_busy());

    /* A broadcast listens within the backoff, at most 3.84 ms away (once
     * Toff has passed in a PSA build). */
    now_us += PSA_TOFF_US;
    next_random = 6;
    uint8_t pkt[20] = {0x7B, 0x3B, 58, 1, 134};
    CHECK(csl_enqueue_broadcast(pkt, sizeof pkt, 9, 0, CSL_KEY_NETWORK));
    CHECK_EQ(csl_step(), 6u * CSL_LBT_SLOT_US);
    CHECK(!csl_quiet_for(15000u));
    CHECK(csl_quiet_for(6u * CSL_LBT_SLOT_US));
}

/* --- Flash work and the coordinator (#22 bench finding) ------------------------
 * The radio task loop (src/radio.c radio_task_run()) as far as flash work
 * goes: on every pass the hold is set if work is due, csl_step() runs,
 * then the work runs if the gate allows it. The work takes work_us with no
 * csl_step(), as a sector erase does on the bridge (frames are still
 * received during it, but nothing in the coordinator moves). frame_on_idle:
 * the worst case for the hold, a frame arriving (which blocks flash work)
 * on the first pass after every transaction. The loop sleeps at most
 * 100 ms, and 1 ms while a frame arrives. */
struct loop_sim {
    bool (*gate)(void); /* the moment for flash work */
    bool (*due)(void);  /* flash work wanted */
    void (*done)(void); /* after one piece of work */
    void (*refill)(void);
    void (*after_step)(void); /* right after csl_step(): a lower-priority task gets the CPU */
    bool     use_hold, frame_on_idle;
    uint32_t work_us;
    uint64_t first_work_us; /* when the first piece started (0: never) */
    unsigned works, at_limit;
};

static void run_loop(struct loop_sim *s, uint64_t until_us) {
    bool was_idle = csl_idle();
    for (unsigned guard = 0; guard < 4000000 && now_us < until_us; guard++) {
        if (ack.pending && now_us >= ack.end_us) {
            ack.pending = false;
            /* ack_no_stamp: the end edge was missed, the stamp is an old one. */
            (void)csl_on_frame(ack.frame, MAC_ACK_LEN, ack.crc_ok, ack_no_stamp ? 1u : ack.end_us);
        }
        if (s->refill) {
            s->refill();
        }
        csl_hold(s->use_hold && s->due());
        uint32_t wait = csl_step();
        if (s->after_step) {
            s->after_step();
        }
        s->at_limit += csl_counter() >= csl_counter_limit();
        bool idle  = csl_idle();
        bool frame = s->frame_on_idle && idle && !was_idle;
        was_idle   = idle;
        if (s->due() && !frame && s->gate()) {
            if (s->works++ == 0) {
                s->first_work_us = now_us;
            }
            now_us += s->work_us;
            s->done();
            csl_hold(s->use_hold && s->due());
            continue;
        }
        if (wait == 0) {
            continue;
        }
        uint64_t next = now_us + (wait < 100000u ? wait : 100000u);
        if (frame && next > now_us + 1000u) {
            next = now_us + 1000u;
        }
        if (ack.pending && ack.end_us < next) {
            next = ack.end_us;
        }
        now_us = next < until_us ? next : until_us;
    }
}

static bool gate_old(void) { /* before the fix: quiet() in src/radio.c */
    return !csl_busy();
}

static bool erase_pending;
static bool erase_due(void) {
    return erase_pending;
}
static void erase_done(void) {
    erase_pending = false;
}

/* The first Data frame sent since `from`, and the wake-up frames before it. */
static const struct sent *data_after(unsigned from, unsigned *wakes) {
    *wakes = 0;
    for (unsigned i = from; i < n_sent; i++) {
        enum mac_class c = mac_classify(sent[i].frame, sent[i].len);
        if (c == MAC_WAKEUP) {
            (*wakes)++;
        } else if (c == MAC_DATA || c == MAC_DATA_PENDING) {
            return &sent[i];
        }
    }
    return NULL;
}

/* A job waits in ST_WAIT for an anchored device's sample, its listen
 * WAIT_AHEAD_US away (csl_busy() false), when a 150 ms sector erase becomes
 * due (the bench's longest cycle was 151 ms): the erase ends 5 ms after the
 * sample, inside the train. */
#define WAIT_AHEAD_US (150000u - CSL_LBT_LISTEN_US - CSL_SAMPLE_GUARD_US - 5000u)
_Static_assert(WAIT_AHEAD_US > 10000u, "csl_busy() is false that far ahead");
static struct device *setup_waiting_job(struct device *d) {
    reset();
    add_device(d, 0xA0, 300000, 0);
    CHECK(csl_enqueue_data(d->eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    run_until(now_us + 1500000); /* bootstrap; the ACK gives an anchor */
    CHECK(csl_anchor_known(d->eui));
    CHECK(csl_enqueue_data(d->eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    uint32_t to_listen = csl_step();
    CHECK(to_listen > WAIT_AHEAD_US + 20000u);
    now_us += to_listen - WAIT_AHEAD_US;
    CHECK(!csl_busy());
    erase_pending = true;
    return d;
}

static void test_flash_waits_for_idle(void) {
    struct device   d;
    struct loop_sim s = {.due = erase_due, .done = erase_done, .work_us = 150000u};

    /* The old gate: the erase runs in ST_WAIT and holds the task past the
     * train's start. On the bench (#22, before stage S4) the short train
     * then started late, after the sample: 4 wake-up frames, no ACK. Since
     * S4 the port judges the listen begun there, shorter than CCA_MIN_US,
     * busy (src/radio_csl.c, #90): nothing goes late, the train is
     * deferred to a later sample, whole, at the cost of a deferral. */
    setup_waiting_job(&d);
    unsigned first = n_sent, r0 = n_reports, wakes = 0;
    s.gate     = gate_old;
    s.use_hold = false;
    run_loop(&s, now_us + 6000000);
    CHECK_EQ(s.works, 1);
    CHECK_EQ(busy_short, 1);
    CHECK(n_reports >= r0 + 2u);
    CHECK_EQ(reports[r0].outcome, CSL_BUSY);
    CHECK_EQ(reports[r0].attempt, 0);
    CHECK(data_after(first, &wakes) != NULL);
    CHECK(wakes >= SHORT_MIN && wakes <= SHORT_MAX); /* the deferred train, whole */
    CHECK_EQ(reports[n_reports - 1].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[n_reports - 1].attempt, 1);

    /* The fix: the erase waits for csl_idle(), after the transaction; the
     * train is whole and delivered at the first attempt. */
    setup_waiting_job(&d);
    first = n_sent;
    r0    = n_reports;
    CHECK(!csl_idle());
    s = (struct loop_sim){.gate     = csl_idle,
                          .due      = erase_due,
                          .done     = erase_done,
                          .use_hold = true,
                          .work_us  = 150000u};
    run_loop(&s, now_us + 3000000);
    CHECK_EQ(s.works, 1);
    const struct sent *data = data_after(first, &wakes);
    CHECK(data != NULL);
    CHECK(wakes >= SHORT_MIN && wakes <= SHORT_MAX);
    CHECK_EQ(n_reports, r0 + 1u);
    CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[r0].attempt, 1);
    CHECK(reports[r0].anchored);
    CHECK(data && s.first_work_us > data->end_us);
    CHECK_EQ(d.heard, 2);

    /* The longest wait for idle: a whole bootstrap train (about 1 s) and
     * its ACK window; nothing in the coordinator is cut short. */
    reset();
    add_device(&d, 0xA0, 300000, 0);
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    CHECK(csl_step() < CSL_LBT_MAX_US);
    uint64_t t0   = now_us;
    erase_pending = true;
    s             = (struct loop_sim){.gate     = csl_idle,
                                      .due      = erase_due,
                                      .done     = erase_done,
                                      .use_hold = true,
                                      .work_us  = 240000u};
    run_loop(&s, now_us + 3000000);
    CHECK_EQ(n_reports, 1);
    CHECK_EQ(reports[0].outcome, CSL_DELIVERED);
    CHECK(count_class(MAC_WAKEUP, 0) > 240);
    CHECK(s.first_work_us - t0 < CSL_LBT_MAX_US + CSL_BOOTSTRAP_US + CSL_ACK_WINDOW_US);
}

/* csl_hold(): no new transaction while on; the one in flight runs to its
 * end as usual; idle stays idle; beacons still get their seq and counter. */
static void test_hold(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 300000, 0);
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    csl_hold(true);
    CHECK_EQ(csl_step(), UINT32_MAX);
    CHECK(csl_idle());
    CHECK(csl_quiet_for(UINT32_MAX));
    run_until(now_us + 3000000);
    CHECK_EQ(n_sent, 0);
    CHECK_EQ(csl_counter(), 1000);
    CHECK(csl_idle());
    uint8_t  seq = 0;
    uint32_t ctr = 0;
    CHECK(csl_take_seq_counter(&seq, &ctr)); /* the beacon is not held */
    CHECK_EQ(ctr, 1000);

    /* Released: job 1 starts; held again while it waits: it still goes out
     * whole and is delivered, and job 2 waits. */
    csl_hold(false);
    CHECK(csl_step() < CSL_LBT_MAX_US);
    CHECK(!csl_idle());
    csl_hold(true);
    run_until(now_us + 3000000);
    CHECK_EQ(n_reports, 1);
    CHECK_EQ(reports[0].outcome, CSL_DELIVERED);
    CHECK(count_class(MAC_WAKEUP, 0) > 240);
    CHECK(csl_idle());
    CHECK_EQ(d.heard, 1);
    unsigned before = n_sent;
    run_until(now_us + 2000000);
    CHECK_EQ(n_sent, before);

    csl_hold(false);
    run_until(now_us + 1500000);
    CHECK_EQ(n_reports, 2);
    CHECK_EQ(reports[1].outcome, CSL_DELIVERED);
    CHECK_EQ(d.heard, 2);

    /* csl_init() (a new key) clears it. */
    csl_hold(true);
    reset();
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    CHECK(csl_step() < CSL_LBT_MAX_US);
}

/* The counter reservation under continuous downlink traffic (#37, #22):
 * two devices with a queue that never empties, a frame arriving on the
 * first pass after every transaction, and the reservation's write taking
 * a whole sector erase (240 ms). Scaled down: extend once fewer than
 * CTR_LOW counters remain, CTR_AHEAD ahead (store.h: 2048, 4096). The
 * hold makes the coordinator idle after the transaction in flight, so the
 * write comes before the counter reaches the limit, and no train is late. */
#define CTR_LOW   2u
#define CTR_AHEAD 6u
static struct device *traffic_dev[2];
static unsigned       traffic_n;

static bool ctr_due(void) {
    return csl_counter_limit() - csl_counter() < CTR_LOW;
}
static void ctr_extend(void) {
    csl_set_counter_limit(csl_counter() + CTR_AHEAD);
}
static void traffic_refill(void) {
    while (csl_free_jobs() > CSL_JOB_POOL - 4u) {
        struct device *d = traffic_dev[traffic_n % 2u];
        CHECK(csl_enqueue_data(d->eui, body, sizeof body, (uint16_t)traffic_n, 0, CSL_KEY_NETWORK));
        traffic_n++;
    }
}

static void test_counter_reservation_under_traffic(void) {
    struct device a, b;
    for (int hold = 1; hold >= 0; hold--) {
        reset();
        struct csl_config cfg = {.pan           = TEST_PAN,
                                 .key           = {&key, NULL},
                                 .counter       = 1000,
                                 .counter_limit = 1000 + CTR_AHEAD};
        port_seed               = 1;
        memcpy(cfg.own, own, 8);
        csl_init(&cfg);
        traffic_dev[0]    = add_device(&a, 0xA0, 100000, 0);
        traffic_dev[1]    = add_device(&b, 0xB0, 600000, 0);
        traffic_n         = 0;
        struct loop_sim s = {.gate          = csl_idle,
                             .due           = ctr_due,
                             .done          = ctr_extend,
                             .refill        = traffic_refill,
                             .use_hold      = hold != 0,
                             .frame_on_idle = true,
                             .work_us       = 240000u};
        run_loop(&s, now_us + 30000000);
        if (hold) {
            printf("test_csl: reservation under traffic: %u writes, %u reports, counter %lu\n",
                   s.works,
                   n_reports,
                   (unsigned long)csl_counter());
            CHECK_EQ(s.at_limit, 0); /* never at the limit */
            CHECK(s.works >= 8);
            CHECK(n_reports >= 40);
            for (unsigned i = 0; i < n_reports; i++) {
                CHECK_EQ(reports[i].outcome, CSL_DELIVERED);
                CHECK_EQ(reports[i].attempt, 1);
            }
        } else {
            /* Without the hold the next job starts on the pass after each
             * transaction, and the write waits until the limit stops the
             * coordinator. */
            CHECK(s.at_limit > 0);
        }
    }
}

/* The update's flash windows (#24, src/fwupd.h): the update task posts its
 * next operation as soon as the last one is done, but it runs at a lower
 * priority than the radio task, so the post lands after the radio task's
 * next csl_step() (in its xTaskNotifyWait()). Every operation is taken as
 * the longest, a sector erase with its blank check (250 ms); two devices
 * with a queue that never empties, and a frame arriving on the first pass
 * after every transaction. The coordinator gets one transaction between
 * two operations: every downlink is delivered at its first attempt with a
 * whole train, and the update still moves on. Without the hold, operations
 * would wait for gaps in a queue that never empties. */
static bool upd_posted;
static bool upd_due(void) {
    return upd_posted;
}
static void upd_done(void) {
    upd_posted = false;
}
static void upd_repost(void) {
    upd_posted = true;
}

static void test_update_windows_under_traffic(void) {
    struct device a, b;
    for (int hold = 1; hold >= 0; hold--) {
        reset();
        traffic_dev[0]    = add_device(&a, 0xA0, 100000, 0);
        traffic_dev[1]    = add_device(&b, 0xB0, 600000, 0);
        traffic_n         = 0;
        upd_posted        = true;
        struct loop_sim s = {.gate          = csl_idle,
                             .due           = upd_due,
                             .done          = upd_done,
                             .refill        = traffic_refill,
                             .after_step    = upd_repost,
                             .use_hold      = hold != 0,
                             .frame_on_idle = true,
                             .work_us       = 250000u};
        unsigned first = n_sent;
        run_loop(&s, now_us + 60000000);
        if (hold) {
            unsigned short_trains = 0, wakes = 0;
            for (unsigned i = first; i < n_sent; i++) {
                enum mac_class c = mac_classify(sent[i].frame, sent[i].len);
                if (c == MAC_WAKEUP) {
                    wakes++;
                } else if (c == MAC_DATA || c == MAC_DATA_PENDING) {
                    short_trains += wakes >= SHORT_MIN && wakes <= SHORT_MAX;
                    wakes = 0;
                }
            }
            printf("test_csl: update windows under traffic: %u operations of 250 ms, %u downlinks "
                   "delivered, %u with a short train of %u-%u wake-up frames\n",
                   s.works,
                   n_reports,
                   short_trains,
                   SHORT_MIN,
                   SHORT_MAX);
            CHECK(s.works >= 50);
            CHECK(n_reports >= 50);
            for (unsigned i = 0; i < n_reports; i++) {
                CHECK_EQ(reports[i].outcome, CSL_DELIVERED);
                CHECK_EQ(reports[i].attempt, 1);
            }
            CHECK(short_trains + 2u >= n_reports); /* the bootstrap trains are long */
            CHECK_EQ(s.at_limit, 0);
        } else {
            /* The gate alone: an operation starts only in the gaps the
             * queue leaves, and with a frame on the first idle pass there
             * are none. */
            CHECK(s.works < 5);
        }
    }
}

/* --- MAC sequence numbers (#66) ---------------------------------------------- */
/* Take seqs as beacons do until the next one is target (0 is skipped). */
static void seq_advance_to(uint8_t target) {
    uint8_t  before = target == 1 ? 0xFF : (uint8_t)(target - 1u), seq = 0;
    uint32_t ctr    = 0;
    for (unsigned i = 0; i < 300 && seq != before; i++) {
        CHECK(csl_take_seq_counter(&seq, &ctr));
    }
    CHECK_EQ(seq, before);
}

/* Queue one frame for d and run until it is done. */
static void seq_send(struct device *d, uint16_t id) {
    CHECK(csl_enqueue_data(d->eui, body, sizeof body, id, 0, CSL_KEY_NETWORK));
    run_until(now_us + 2500000);
    CHECK(csl_idle());
}

static uint8_t seq_broadcast(void) {
    uint8_t pkt[20] = {0x7B, 0x3B, 58, 1, 134};
    CHECK(csl_enqueue_broadcast(pkt, sizeof pkt, 9, 0, CSL_KEY_NETWORK));
    run_until(now_us + 1500000);
    CHECK(csl_idle());
    const struct sent *b = &sent[n_sent - 1];
    CHECK_EQ(mac_classify(b->frame, b->len), MAC_BROADCAST);
    return b->frame[2];
}

/* Every wake-up frame of the last train carries the seq of its frame. */
static void check_train_seq(unsigned from) {
    const struct sent *last = &sent[n_sent - 1];
    for (unsigned i = from; i + 1u < n_sent; i++) {
        if (mac_classify(sent[i].frame, sent[i].len) == MAC_WAKEUP) {
            CHECK_EQ(sent[i].frame[1], last->frame[2]);
        }
    }
}

/* Re-key or reboot with the given random start, as the radio task does
 * it: an idle csl_step() follows csl_init() before any frame. */
static void csl_restart_seed(uint8_t seed) {
    struct csl_config cfg = {.pan = TEST_PAN, .key = {&key, NULL}, .counter = csl_counter(), .counter_limit = UINT32_MAX};
    memcpy(cfg.own, own, 8);
    port_seed = seed;
    csl_init(&cfg);
    if (seed_ready) {
        CHECK_EQ(csl_step(), UINT32_MAX);
    }
}

/* R1: a random start after every csl_init() (boot and re-key), never 0,
 * and never a wait in the caller. */
static void test_seq_start(void) {
    reset();
    uint8_t  seq = 0;
    uint32_t ctr = 0;
    CHECK_EQ(seed_asks, 0); /* asked by an idle csl_step(), not at init */
    CHECK_EQ(csl_step(), UINT32_MAX);
    CHECK_EQ(seed_asks, 1);
    CHECK(csl_take_seq_counter(&seq, &ctr));
    CHECK_EQ(seq, 0x40);
    CHECK_EQ(seed_asks, 1);
    CHECK(csl_take_seq_counter(&seq, &ctr));
    CHECK_EQ(seq, 0x41);
    CHECK_EQ(seed_asks, 1);

    /* Re-key: a new start, not the old counter and not 0. */
    csl_restart_seed(0x9C);
    CHECK(csl_take_seq_counter(&seq, &ctr));
    CHECK_EQ(seq, 0x9C);
    csl_restart_seed(0x9C + 0x31);
    CHECK(csl_take_seq_counter(&seq, &ctr));
    CHECK_EQ(seq, 0xCD);

    /* A start of 0 is 1; 0xFF is followed by 1. */
    csl_restart_seed(0);
    CHECK(csl_take_seq_counter(&seq, &ctr));
    CHECK_EQ(seq, 1);
    csl_restart_seed(0xFF);
    CHECK(csl_take_seq_counter(&seq, &ctr));
    CHECK_EQ(seq, 0xFF);
    CHECK(csl_take_seq_counter(&seq, &ctr));
    CHECK_EQ(seq, 1);
    /* Over many wraps, 0 never goes out. */
    for (unsigned i = 0; i < 1000; i++) {
        CHECK(csl_take_seq_counter(&seq, &ctr));
        CHECK(seq != 0);
    }

    /* No seed yet: the beacon's take never asks the port (the DRBG), it
     * seeds from the backoff source at once. */
    seed_ready = false;
    csl_restart_seed(0x10);
    unsigned asks = seed_asks;
    next_random   = 0x12345678u;
    CHECK(csl_take_seq_counter(&seq, &ctr));
    CHECK_EQ(seq, 0x12 ^ 0x34 ^ 0x56 ^ 0x78);
    CHECK_EQ(seed_asks, asks);
    seed_ready = true;
    CHECK_EQ(csl_step(), UINT32_MAX);
    CHECK_EQ(seed_asks, asks); /* seeded: not asked again */
    CHECK(csl_take_seq_counter(&seq, &ctr));
    CHECK_EQ(seq, (0x12 ^ 0x34 ^ 0x56 ^ 0x78) + 1);

    /* A transaction waits for the seed, which arrives. */
    seed_ready = false;
    csl_restart_seed(0x77);
    asks       = seed_asks;
    n_sent     = 0;
    uint64_t t0 = now_us;
    uint8_t  pkt[20] = {0x7B, 0x3B, 58, 1, 134};
    CHECK(csl_enqueue_broadcast(pkt, sizeof pkt, 9, 0, CSL_KEY_NETWORK));
    run_until(t0 + 500000);
    CHECK_EQ(n_sent, 0);
    CHECK(csl_idle());
    CHECK(seed_asks > asks + 10u); /* asked again every CSL_SEQ_SEED_RETRY_US */
    seed_ready = true;
    run_until(t0 + 2000000);
    CHECK(n_sent > 0);
    CHECK(sent[0].start_us < t0 + 500000 + CSL_SEQ_SEED_RETRY_US + CSL_LBT_MAX_US + 1000u);
    CHECK_EQ(sent[n_sent - 1].frame[2], 0x77);

    /* The seed never comes: after CSL_SEQ_SEED_WAIT_US the backoff source. */
    seed_ready = false;
    csl_restart_seed(0x10);
    n_sent      = 0;
    next_random = 0x01020304u;
    t0          = now_us;
    CHECK(csl_enqueue_broadcast(pkt, sizeof pkt, 9, 0, CSL_KEY_NETWORK));
    run_until(t0 + CSL_SEQ_SEED_WAIT_US + 1500000);
    CHECK(n_sent > 0);
    CHECK(sent[0].start_us >= t0 + CSL_SEQ_SEED_WAIT_US);
    CHECK_EQ(sent[n_sent - 1].frame[2], 0x01 ^ 0x02 ^ 0x03 ^ 0x04);
    seed_ready = true;
}

/* The bench finding, reproduced by the simulated device: a restart at the
 * start of the last boot (as our counter at 0 did) loses frames that the
 * device ACKs; a random start does not (with this start). */
static void test_seq_restart(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    for (uint16_t i = 0; i < 5; i++) {
        seq_send(&d, i);
    }
    CHECK_EQ(d.took, 5);
    CHECK_EQ(d.last_seq, 0x44);

    csl_restart_seed(0x40); /* the old firmware: the same start every boot */
    for (uint16_t i = 0; i < 6; i++) {
        seq_send(&d, (uint16_t)(10 + i));
    }
    CHECK_EQ(d.bad_dups, 5); /* 40-44 ACKed and dropped, 45 taken */
    CHECK_EQ(d.took, 6);
    for (unsigned i = n_reports - 6; i < n_reports; i++) {
        CHECK_EQ(reports[i].outcome, CSL_DELIVERED); /* we cannot tell */
    }

    csl_restart_seed(0xB3);
    for (uint16_t i = 0; i < 6; i++) {
        seq_send(&d, (uint16_t)(20 + i));
    }
    CHECK_EQ(d.bad_dups, 5);
    CHECK_EQ(d.took, 12);
}

/* R2: a new frame skips its device's last 6 ACKed seqs and the recent
 * broadcasts; the wake-up train carries the seq it takes. */
static void test_seq_skip_history(void) {
    reset();
    struct device d, e;
    add_device(&d, 0xA0, 250000, 0);
    add_device(&e, 0xB0, 700000, 0);
    for (uint16_t i = 0; i < 6; i++) {
        seq_send(&d, i);
    }
    CHECK_EQ(d.took, 6); /* 40-45 */

    /* Round the counter: 40 comes up for d, which holds 40-45. */
    seq_advance_to(0x40);
    unsigned first = n_sent;
    seq_send(&d, 6);
    CHECK_EQ(d.last_seq, 0x46);
    check_train_seq(first);
    CHECK_EQ(d.bad_dups, 0);

    /* e holds none of them: it takes the next seq as it comes. */
    seq_advance_to(0x41);
    seq_send(&e, 7);
    CHECK_EQ(e.last_seq, 0x41);
    CHECK_EQ(e.bad_dups, 0);

    /* A broadcast prefers a seq that no device holds: 42-46 are d's. */
    CHECK_EQ(seq_broadcast(), 0x47);
    /* Then 12 more: the broadcast set holds the last 12 (48-53). */
    for (unsigned i = 0; i < 12; i++) {
        CHECK_EQ(seq_broadcast(), 0x48 + i);
    }
    /* 47 left the broadcast set and every device's history (6 deep). */
    seq_advance_to(0x47);
    seq_send(&e, 8);
    CHECK_EQ(e.last_seq, 0x47);
    /* 48-53 are skipped for any device: next is 54. */
    first = n_sent;
    seq_send(&e, 9);
    CHECK_EQ(e.last_seq, 0x54);
    check_train_seq(first);
    CHECK_EQ(e.bad_dups, 0);
    CHECK_EQ(d.bad_dups, 0);

    /* A broadcast with every seq of its search held takes the first one
     * that only devices hold. Six devices hold 36 seqs in a row. */
    reset();
    static struct device six[6];
    for (unsigned i = 0; i < 6; i++) {
        add_device(&six[i], (uint8_t)(0x10 + 2u * i), 100000u + 150000u * i, 0);
        for (uint16_t k = 0; k < 6; k++) {
            seq_send(&six[i], k);
        }
        CHECK_EQ(six[i].took, 6);
    }
    seq_advance_to(0x40); /* 40-63 held */
    CHECK_EQ(seq_broadcast(), 0x40);
    uint8_t  seq = 0;
    uint32_t ctr = 0;
    CHECK(csl_take_seq_counter(&seq, &ctr));
    CHECK_EQ(seq, 0x40 + CSL_SEQ_BCAST_SEARCH);
}

/* Retries keep their seq; a retry the device drops as a duplicate is still
 * ACKed, and that ACK records the seq. */
static void test_seq_retry(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    d.deaf = true; /* takes the first attempt, the ACK is lost */
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    run_until(now_us + 1500000);
    CHECK_EQ(n_reports, 1);
    CHECK_EQ(reports[0].outcome, CSL_NO_ACK);
    d.deaf = false;
    run_until(now_us + 4000000);
    CHECK_EQ(n_reports, 2);
    CHECK_EQ(reports[1].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[1].attempt, 2);
    CHECK_EQ(reports[0].seq, 0x40);
    CHECK_EQ(reports[1].seq, 0x40);
    CHECK_EQ(d.took, 1);
    CHECK_EQ(d.retry_dups, 1);
    seq_advance_to(0x40);
    seq_send(&d, 2);
    CHECK_EQ(d.last_seq, 0x41);
    CHECK_EQ(d.bad_dups, 0);
}

/* The history stays with its device when the anchor goes (forgotten, or
 * four misses), and an entry is evicted only for a new device when all
 * CSL_ANCHORS are taken: one without an anchor first, then the least
 * recently refreshed. */
static void test_seq_history_keeps(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    for (uint16_t i = 0; i < 3; i++) {
        seq_send(&d, i);
    }
    csl_anchor_forget(d.eui);
    CHECK(!csl_anchor_known(d.eui));
    seq_advance_to(0x40);
    seq_send(&d, 3);
    CHECK_EQ(d.last_seq, 0x43);
    CHECK(csl_anchor_known(d.eui));

    /* Lost: misses drop the anchor (two jobs of three attempts). Their
     * seqs, 44 and 45, enter the history too: unanswered, they may have
     * been taken (#66 review L2; here they were not). */
    d.lost = true;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 4, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 5, 0, CSL_KEY_NETWORK));
    run_until(now_us + 20000000);
    CHECK(csl_idle());
    CHECK(!csl_anchor_known(d.eui));
    d.lost = false;
    seq_advance_to(0x40);
    seq_send(&d, 6);
    CHECK_EQ(d.last_seq, 0x46);
    CHECK_EQ(d.bad_dups, 0);

    /* Eviction order, on the table alone. */
    reset();
    uint8_t eui[CSL_ANCHORS + 2][8];
    for (unsigned i = 0; i < CSL_ANCHORS + 2u; i++) {
        uint8_t e[8] = {(uint8_t)i, (uint8_t)(i >> 8), 0x77, 0x44, 0x55, 0xC5, 0x1B, 0x00};
        memcpy(eui[i], e, 8);
    }
    for (unsigned i = 0; i < CSL_ANCHORS; i++) {
        now_us += 1000;
        csl_anchor_store(eui[i], 0, now_us);
    }
    csl_anchor_forget(eui[5]);
    now_us += 1000;
    csl_anchor_store(eui[CSL_ANCHORS], 0, now_us); /* takes 5's entry, not 0's */
    CHECK(csl_anchor_known(eui[0]));
    CHECK(csl_anchor_known(eui[CSL_ANCHORS]));
    now_us += 1000;
    csl_anchor_store(eui[CSL_ANCHORS + 1], 0, now_us); /* all anchored: 0, the oldest */
    CHECK(!csl_anchor_known(eui[0]));
    CHECK(csl_anchor_known(eui[1]));
    CHECK(csl_anchor_known(eui[CSL_ANCHORS + 1]));
}

/* #66 review L2, N2: a seq that may have been taken without an ACK to
 * show it is skipped as one that was ACKed: every ACK lost, a damaged ACK,
 * a Data frame or broadcast whose send failed part way. Without it, each
 * case below has the device drop a new frame (bad_dups). */
static void test_seq_unconfirmed(void) {
    /* A device not in the table takes the frame, its three ACKs are lost:
     * it gets an entry (without an anchor) for the seq. */
    reset();
    struct device d, e;
    add_device(&d, 0xA0, 250000, 0);
    d.deaf = true;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    run_until(now_us + 8000000);
    CHECK(csl_idle());
    CHECK_EQ(n_reports, CSL_ATTEMPTS);
    CHECK_EQ(reports[n_reports - 1].outcome, CSL_NO_ACK);
    CHECK(reports[n_reports - 1].final);
    CHECK_EQ(d.took, 1);
    CHECK_EQ(d.retry_dups, CSL_ATTEMPTS - 1u);
    CHECK(!csl_anchor_known(d.eui));
    d.deaf = false;
    seq_advance_to(0x40);
    seq_send(&d, 2);
    CHECK_EQ(d.last_seq, 0x41);
    CHECK_EQ(d.bad_dups, 0);
    CHECK(csl_anchor_known(d.eui)); /* the entry took the anchor */

    /* A device in the table, its ACKs damaged (CSL_BAD_ACK). */
    d.bad_ack = true;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    run_until(now_us + 8000000);
    CHECK_EQ(reports[n_reports - 1].outcome, CSL_BAD_ACK);
    CHECK(reports[n_reports - 1].final);
    CHECK_EQ(d.last_seq, 0x42);
    d.bad_ack = false;
    seq_advance_to(0x42);
    seq_send(&d, 4);
    CHECK_EQ(d.last_seq, 0x43);
    CHECK_EQ(d.bad_dups, 0);

    /* The Data frame's send fails part way, every attempt. */
    fail_frame = true;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 5, 0, CSL_KEY_NETWORK));
    run_until(now_us + 8000000);
    CHECK_EQ(reports[n_reports - 1].outcome, CSL_TX_FAILED);
    CHECK(reports[n_reports - 1].final);
    CHECK_EQ(d.last_seq, 0x44);
    fail_frame = false;
    seq_advance_to(0x44);
    seq_send(&d, 6);
    CHECK_EQ(d.last_seq, 0x45);
    CHECK_EQ(d.bad_dups, 0);

    /* A broadcast's send fails part way, every attempt (N2): it enters the
     * broadcast set, so a unicast to any device skips it. */
    add_device(&e, 0xB0, 700000, 0);
    fail_frame      = true;
    uint8_t pkt[20] = {0x7B, 0x3B, 58, 1, 134};
    CHECK(csl_enqueue_broadcast(pkt, sizeof pkt, 9, 0, CSL_KEY_NETWORK));
    run_until(now_us + 8000000);
    CHECK(csl_idle());
    CHECK_EQ(reports[n_reports - 1].outcome, CSL_TX_FAILED);
    CHECK(reports[n_reports - 1].final);
    uint8_t bseq = sent[n_sent - 1].frame[2];
    CHECK_EQ(bseq, 0x46);
    CHECK_EQ(e.hist[0], bseq);
    fail_frame = false;
    seq_advance_to(bseq);
    seq_send(&e, 7);
    CHECK_EQ(e.last_seq, 0x47);
    CHECK_EQ(e.bad_dups, 0);

    /* A full table: nothing is evicted for an unconfirmed seq. */
    reset();
    uint8_t eui[CSL_ANCHORS][8];
    for (unsigned i = 0; i < CSL_ANCHORS; i++) {
        uint8_t x[8] = {(uint8_t)i, 0x01, 0x77, 0x44, 0x55, 0xC5, 0x1B, 0x00};
        memcpy(eui[i], x, 8);
        now_us += 1000;
        csl_anchor_store(eui[i], 0, now_us);
    }
    add_device(&d, 0xA0, 250000, 0);
    d.deaf = true;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    run_until(now_us + 8000000);
    CHECK_EQ(reports[n_reports - 1].outcome, CSL_NO_ACK);
    for (unsigned i = 0; i < CSL_ANCHORS; i++) {
        CHECK(csl_anchor_known(eui[i]));
    }
}

/* fw-reviewer M1 of #65: each queue keeps its device's index in the anchor
 * table, so that schedule() needs no scan. The index follows the table: an
 * entry evicted while its old device has frames queued, an anchor placed
 * while the device's queue waits, an entry that passes to a device with
 * frames queued. And anchors far older than the 32-bit fast paths of the
 * guard (143 s) and of the period count (71 minutes). */
static void test_anchor_index(void) {
    /* X anchored, then 63 newer anchors fill the table. */
    reset();
    static struct device x, y;
    add_device(&x, 0xA0, 250000, 0);
    seq_send(&x, 1);
    CHECK(csl_anchor_known(x.eui));
    uint8_t eui[CSL_ANCHORS + 1][8];
    for (unsigned i = 0; i < CSL_ANCHORS + 1u; i++) {
        uint8_t e[8] = {(uint8_t)i, 0x02, 0x77, 0x44, 0x55, 0xC5, 0x1B, 0x00};
        memcpy(eui[i], e, 8);
    }
    for (unsigned i = 0; i + 1u < CSL_ANCHORS; i++) {
        now_us += 1000;
        csl_anchor_store(eui[i], 0, now_us);
    }
    CHECK(csl_anchor_known(x.eui));

    /* Two frames for X queued; then a new device takes X's entry (the
     * least recently refreshed), with an anchor half a period off X's
     * grid. X's frames must not use it: the first goes on the full train,
     * and its ACK places X's anchor again (another entry, bound to X's
     * queue while the second frame waits), so the second goes short. */
    CHECK(csl_enqueue_data(x.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(x.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    uint64_t s   = dev_last_sample(&x, now_us);
    uint64_t off = s + 500000u <= now_us ? s + 500000u : s - 500000u;
    csl_anchor_store(eui[CSL_ANCHORS], 0, off);
    CHECK(!csl_anchor_known(x.eui));
    CHECK(csl_anchor_known(eui[CSL_ANCHORS]));
    unsigned first = n_sent, r0 = n_reports;
#if RADIO_FP_COALESCE
    /* #76: the second frame would follow the first without a train; here
     * X sleeps after its ACK, so it falls back to the train on X's new
     * anchor, which this test is about. */
    x.fp_listen_us = 0;
#endif
    run_until(now_us + 1500000);
#if RADIO_FP_COALESCE
    /* And the follow-up's miss (r1: the trained attempt's report). */
    CHECK_EQ(n_reports, r0 + 2);
    CHECK_EQ(reports[r0 + 1].id, 3);
    CHECK(reports[r0 + 1].follow);
    CHECK_EQ(reports[r0 + 1].outcome, CSL_NO_ACK);
    CHECK(!reports[r0 + 1].final);
    unsigned r1 = r0 + 2, a1 = 2;
#else
    CHECK_EQ(n_reports, r0 + 1);
    unsigned r1 = r0 + 1, a1 = 1;
#endif
    CHECK_EQ(reports[r0].id, 2);
    CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[r0].attempt, 1);
    CHECK(!reports[r0].anchored);
    CHECK(count_class(MAC_WAKEUP, first) > 240);
    CHECK(csl_anchor_known(x.eui));
    first = n_sent;
    run_until(now_us + 1500000);
    CHECK_EQ(n_reports, r1 + 1);
    CHECK_EQ(reports[r1].id, 3);
    CHECK_EQ(reports[r1].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[r1].attempt, a1);
    CHECK(reports[r1].anchored);
    CHECK(count_class(MAC_WAKEUP, first) < 30);
    CHECK_EQ(x.heard, 3);

    /* Y has no entry when its frame is queued; its anchor is stored while
     * the frame waits: the frame goes on that anchor's short train. */
    reset();
    add_device(&y, 0xB0, 640000, 0);
    CHECK(csl_enqueue_data(y.eui, body, sizeof body, 4, 0, CSL_KEY_NETWORK));
    uint64_t back = now_us - dev_last_sample(&y, now_us);
    csl_anchor_store(y.eui, (uint16_t)(back / CSL_UNIT_US), now_us);
    first = n_sent;
    run_until(now_us + 1500000);
    CHECK_EQ(n_reports, 1);
    CHECK_EQ(reports[0].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[0].attempt, 1);
    CHECK(reports[0].anchored);
    CHECK(count_class(MAC_WAKEUP, first) < 30);

    /* The anchor 75 minutes old: both slow paths, the same short train
     * (40 ms plus 30 ppm of 4500 s each side, about 89 frames). */
    run_until(now_us + 4500000000ull);
    first = n_sent;
    CHECK(csl_enqueue_data(y.eui, body, sizeof body, 5, 0, CSL_KEY_NETWORK));
    run_until(now_us + 2500000);
    CHECK_EQ(n_reports, 2);
    CHECK_EQ(reports[1].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[1].attempt, 1);
    CHECK(reports[1].anchored);
    unsigned wakes = count_class(MAC_WAKEUP, first);
    CHECK(wakes >= 2 * (CSL_SAMPLE_GUARD_US + 30 * 4500) / 3900 - 3
          && wakes <= 2 * (CSL_SAMPLE_GUARD_US + 30 * 4500) / 3900 + 4);
    CHECK_EQ(y.heard, 2);
}

/* Many devices, broadcasts and beacons, the counter round many times, and
 * devices that miss frames now and then: no device ever drops a new frame
 * (only retries of frames it took). */
static uint32_t lcg_state = 12345u;
static uint32_t lcg(void) {
    lcg_state = lcg_state * 1664525u + 1013904223u;
    return lcg_state >> 8;
}

static void test_seq_many_devices(void) {
    reset();
    static struct device many[CSL_ANCHORS];
    for (unsigned i = 0; i < CSL_ANCHORS; i++) {
        add_device(&many[i], (uint8_t)(2u * i + 1u), (i * 15625u + 1234u) % 1000000u, (int)(i % 7u) * 10 - 30);
        many[i].eui[2] = (uint8_t)i;
    }
    uint32_t ctr0 = csl_counter();
    unsigned broadcasts = 0;
    for (unsigned round = 0; round < 400; round++) {
        for (unsigned i = 0; i < CSL_ANCHORS; i++) {
            many[i].lost = lcg() % 16u == 0; /* for this round only */
        }
        unsigned k = 1u + lcg() % 6u;
        for (unsigned i = 0; i < k && csl_free_jobs() > 0; i++) {
            struct device *d = &many[lcg() % CSL_ANCHORS];
            CHECK(csl_enqueue_data(d->eui, body, sizeof body, (uint16_t)(round * 8u + i), 0, CSL_KEY_NETWORK));
        }
        if (lcg() % 6u == 0) {
            uint8_t pkt[20] = {0x7B, 0x3B, 58, 1, 134};
            CHECK(csl_enqueue_broadcast(pkt, sizeof pkt, 9, 0, CSL_KEY_NETWORK));
            broadcasts++;
        }
        for (unsigned i = lcg() % 64u; i > 0; i--) {
            uint8_t  seq = 0;
            uint32_t ctr = 0;
            CHECK(csl_take_seq_counter(&seq, &ctr));
        }
        for (unsigned t = 0; t < 40 && !(csl_idle() && csl_free_jobs() == CSL_JOB_POOL); t++) {
            run_until(now_us + 1000000);
        }
    }
    unsigned took = 0, retry_dups = 0, bad_dups = 0;
    for (unsigned i = 0; i < CSL_ANCHORS; i++) {
        took += many[i].took;
        retry_dups += many[i].retry_dups;
        bad_dups += many[i].bad_dups;
    }
    printf("test_csl: seq, %u devices: %u frames taken, %u broadcasts, %lu seqs and counters "
           "(%lu wraps), %u retries dropped as duplicates, %u new frames dropped\n",
           (unsigned)CSL_ANCHORS,
           took,
           broadcasts,
           (unsigned long)(csl_counter() - ctr0),
           (unsigned long)((csl_counter() - ctr0) / 255u),
           retry_dups,
           bad_dups);
    CHECK_EQ(bad_dups, 0);
    CHECK(took > 1000);
    CHECK(csl_counter() - ctr0 > 255u * 40u);
}


/* --- Airtime admission (row 46, src/csl.h "Airtime admission") --------------- */
#define COST_WAKE   AIRTIME_FRAME_US(MAC_WAKE_LEN)
#define COST_FRAME  AIRTIME_FRAME_US(MAC_FRAME_MAX)
/* The span admission charges a fresh short train: the guard each side and
 * the phase's shift at its most (#91, src/csl.c schedule()). */
#define SHORT_SPAN (2u * CSL_SAMPLE_GUARD_US + CSL_STEER_STEP_US - 1u)
/* And a fresh wide retry: twice the guard each side. */
#define WIDE_SPAN (2u * CSL_WIDE_GUARD_FACTOR * CSL_SAMPLE_GUARD_US + CSL_STEER_STEP_US - 1u)
#if RADIO_PSA
/* Charged by span (src/csl.c train_cost(), #80): what the train can hold,
 * at most PSA_TON_PLAN_US, plus PSA_SETUP_US per frame. */
static uint32_t cost_of(uint32_t span) {
    uint32_t held = span + 2u * COST_WAKE + COST_FRAME + CSL_PSA_SLACK_US;
    return (held > PSA_TON_PLAN_US ? PSA_TON_PLAN_US : held)
           + (span / CSL_WAKE_AIR_US + 2u) * PSA_SETUP_US;
}
#define COST_FULL  cost_of(1000000u)
#define COST_SHORT cost_of(SHORT_SPAN)
#define COST_WIDE  cost_of(WIDE_SPAN)
#else
#define COST_FULL   ((1000000u / CSL_WAKE_AIR_US + 2u) * COST_WAKE + COST_FRAME)
#define COST_SHORT  ((SHORT_SPAN / CSL_WAKE_AIR_US + 2u) * COST_WAKE + COST_FRAME)
#define COST_WIDE   ((WIDE_SPAN / CSL_WAKE_AIR_US + 2u) * COST_WAKE + COST_FRAME)
#endif
/* A short train on an anchor up to a minute old: 30 ppm of drift adds up
 * to 1.8 ms each side, one or two wake-up frames more. */
#define SHORT_SLACK (2u * COST_WAKE)

/* A device with an anchor placed by a delivered frame. */
static void anchor_device(struct device *d, uint16_t id) {
    CHECK(csl_enqueue_data(d->eui, body, sizeof body, id, 0, CSL_KEY_NETWORK));
    run_until(now_us + 2500000);
    CHECK(csl_anchor_known(d->eui));
}

/* The estimate is an upper bound of what a train charges: a full train, a
 * short one and a wide retry (#89), against the charges of the frames
 * sent. The bound takes a frame of MAC_FRAME_MAX bytes; with this train's
 * own frame in its place (this_bound()) it stays an upper bound, and over
 * the charge by at most what it rounds up (BOUND_SLACK): in a PSA build
 * the two wake-up frames over the span and their PSA_SETUP_US,
 * CSL_PSA_SLACK_US and a step of the phase's shift; in a 1 % build the
 * two frames and those it counts at the frames' airtime alone, without
 * the gaps between them (TX_SETUP_US here). fa9331f's check of the short
 * train left the frame out and took 70 % of the rest. */
static uint32_t this_bound(uint32_t cost, unsigned first) {
    return cost - COST_FRAME + AIRTIME_FRAME_US(sent[data_index(first)].len);
}
#if RADIO_PSA
#define BOUND_SLACK(span) (2u * (COST_WAKE + PSA_SETUP_US) + CSL_PSA_SLACK_US + CSL_STEER_STEP_US)
#else
#define BOUND_SLACK(span) \
    (((span) / CSL_WAKE_AIR_US - (span) / (CSL_WAKE_AIR_US + TX_SETUP_US) + 2u) * COST_WAKE)
#endif

static void test_airtime_cost_bound(void) {
#if RADIO_PSA
    CHECK_EQ(COST_FULL, PSA_TON_PLAN_US + 273u * PSA_SETUP_US);
    CHECK_EQ(COST_SHORT, 84057u + 2u * 3803u + 22318u + CSL_PSA_SLACK_US + 24u * PSA_SETUP_US);
    CHECK_EQ(COST_WIDE, 164057u + 2u * 3803u + 22318u + CSL_PSA_SLACK_US + 46u * PSA_SETUP_US);
#else
    CHECK_EQ(COST_FULL, 273u * 3803u + 22318u);
    CHECK_EQ(COST_SHORT, 24u * 3803u + 22318u);
    CHECK_EQ(COST_WIDE, 46u * 3803u + 22318u);
#endif
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    air_track = true;
    anchor_device(&d, 1);
    CHECK(air_used <= COST_FULL);
    CHECK(air_used > COST_FULL * 85u / 100u);
    uint32_t before = air_used;
    unsigned s0     = n_sent;
    anchor_device(&d, 2);
    CHECK_EQ(reports[1].attempt, 1);
    CHECK(reports[1].anchored);
    uint32_t got = air_used - before, bound = this_bound(COST_SHORT, s0);
    CHECK(got <= bound);
    CHECK(got + BOUND_SLACK(SHORT_SPAN) >= bound);
    uint32_t short_below = bound - got;

    /* The wide retry after a miss. */
    d.deaf      = true;
    unsigned r0 = n_reports;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    run_until(now_us + 1500000);
    CHECK_EQ(n_reports, r0 + 1u);
    d.deaf = false;
    before = air_used;
    s0     = n_sent;
    run_until(now_us + 4000000);
    CHECK_EQ(n_reports, r0 + 2u);
    CHECK_EQ(reports[r0 + 1].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[r0 + 1].attempt, 2);
    CHECK(reports[r0 + 1].anchored);
    got   = air_used - before;
    bound = this_bound(COST_WIDE, s0);
    CHECK(got <= bound);
    CHECK(got + BOUND_SLACK(WIDE_SPAN) >= bound);
    printf("test_csl: cost bound: a short train and a wide retry charged %u and %u us below their "
           "bounds (at most %u and %u)\n",
           (unsigned)short_below,
           (unsigned)(bound - got),
           (unsigned)BOUND_SLACK(SHORT_SPAN),
           (unsigned)BOUND_SLACK(WIDE_SPAN));
}

/* Each threshold: what fits starts, what does not waits with its attempts
 * unchanged and no report, its queue looked at again within
 * CSL_AIRTIME_RECHECK_US, and other devices' jobs go meanwhile. */
static void test_airtime_admission(void) {
    reset();
    struct device a, b;
    add_device(&a, 0xA0, 250000, 0);
    add_device(&b, 0xB0, 700000, 0);
    anchor_device(&a, 1);
    unsigned r0 = n_reports, s0 = n_sent;

    /* A short train on the anchor: up to 27 s. */
    air_used = AIRTIME_ADMIT_HIGH_US - COST_SHORT + 1u;
    CHECK(csl_enqueue_data(a.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    uint32_t wait = csl_step();
    CHECK(wait > CSL_AIRTIME_RECHECK_US - 1000u && wait <= CSL_AIRTIME_RECHECK_US);
    CHECK(csl_idle());
    CHECK_EQ(csl_airtime_waiting(), 1);
    run_until(now_us + 25000000);
    CHECK_EQ(n_sent, s0);
    CHECK_EQ(n_reports, r0);
    air_used = AIRTIME_ADMIT_HIGH_US - COST_SHORT - SHORT_SLACK;
    run_until(now_us + 12000000);
    CHECK_EQ(n_reports, r0 + 1);
    CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[r0].attempt, 1);
    CHECK(reports[r0].anchored);
    CHECK_EQ(csl_airtime_waiting(), 0);

    /* A full train to a device without an anchor: up to 24 s. While it
     * waits, a short train to another device goes. */
    r0       = n_reports;
    air_used = AIRTIME_ADMIT_LOW_US - COST_FULL + 1u;
    CHECK(csl_enqueue_data(b.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    run_until(now_us + 3000000);
    CHECK_EQ(n_reports, r0);
    CHECK_EQ(csl_airtime_waiting(), 1);
    CHECK(csl_enqueue_data(a.eui, body, sizeof body, 4, 0, CSL_KEY_NETWORK));
    run_until(now_us + 3000000);
    CHECK_EQ(n_reports, r0 + 1);
    CHECK_EQ(reports[r0].id, 4);
    CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
    CHECK_EQ(b.heard, 0);
    air_used = AIRTIME_ADMIT_LOW_US - COST_FULL;
    run_until(now_us + 12000000);
    CHECK_EQ(n_reports, r0 + 2);
    CHECK_EQ(reports[r0 + 1].id, 3);
    CHECK_EQ(reports[r0 + 1].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[r0 + 1].attempt, 1);
    CHECK(!reports[r0 + 1].anchored);

    /* A Router Advertisement outside pairing: up to 24 s. */
    r0       = n_reports;
    air_used = AIRTIME_ADMIT_LOW_US - COST_FULL + 1u;
    CHECK(csl_enqueue_broadcast(body, sizeof body, 5, 0, CSL_KEY_NETWORK));
    run_until(now_us + 5000000);
    CHECK_EQ(n_reports, r0);
    air_used = AIRTIME_ADMIT_LOW_US - COST_FULL;
    run_until(now_us + 12000000);
    CHECK_EQ(n_reports, r0 + 1);
    CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);

    /* Pairing (a d/pair on the full train; under the network key here, so
     * that the simulated device reads it): up to 27 s. */
    csl_anchor_forget(b.eui);
    r0       = n_reports;
    air_used = AIRTIME_ADMIT_HIGH_US - COST_FULL + 1u;
    CHECK(csl_enqueue_data(b.eui, body, sizeof body, 6, CSL_JOB_PAIRING, CSL_KEY_NETWORK));
    run_until(now_us + 5000000);
    CHECK_EQ(n_reports, r0);
    air_used = AIRTIME_ADMIT_HIGH_US - COST_FULL;
    run_until(now_us + 12000000);
    CHECK_EQ(n_reports, r0 + 1);
    CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
    CHECK(!reports[r0].anchored);
}

/* A pairing window's advertisement pair is admitted as one (27 s for
 * both); once the first copy has started, the second is not held back,
 * and other transactions count its cost until it starts. */
static void test_airtime_pair(void) {
    reset();
    static struct ccm_key pair;
    ccm_set_key(&pair, v_key2.p);
    struct csl_config cfg = {.pan = TEST_PAN, .key = {&key, &pair}, .counter = 70, .counter_limit = UINT32_MAX};
    memcpy(cfg.own, own, 8);
    csl_init(&cfg);
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    anchor_device(&d, 1);
    unsigned r0 = n_reports;
    uint8_t  pkt[84] = {0x7B, 0x3B, 58, 1, 134};

    /* Room for one copy, not two: neither goes. */
    air_used = AIRTIME_ADMIT_HIGH_US - 2u * COST_FULL + 1u;
    CHECK(csl_enqueue_broadcast(
        pkt, sizeof pkt, 0xFFFF, CSL_JOB_PAIRING | CSL_JOB_PENDING, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_broadcast(pkt, sizeof pkt, 0xFFFF, CSL_JOB_PAIRING, CSL_KEY_PAIRING));
    run_until(now_us + 5000000);
    CHECK_EQ(n_reports, r0);
    CHECK_EQ(csl_broadcasts_queued(), 2);

    /* Room for both: the first goes; then the hour fills (another
     * transmitter's frames in this simulation) so that the second alone
     * would not fit: it goes all the same, and a short train queued
     * meanwhile waits behind its reserve. */
    air_used = AIRTIME_ADMIT_HIGH_US - 2u * COST_FULL;
    for (unsigned guard = 0; guard < 400 && n_reports == r0; guard++) {
        run_until(now_us + 50000);
    }
    CHECK_EQ(n_reports, r0 + 1);
    CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
    CHECK_EQ(csl_broadcasts_queued(), 1);
    air_used = AIRTIME_ADMIT_HIGH_US - COST_FULL - COST_SHORT + 1u;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    uint32_t heard = d.heard;
    run_until(now_us + 3000000);
    CHECK_EQ(n_reports, r0 + 2);
    CHECK_EQ(reports[r0 + 1].id, 0xFFFF);
    CHECK_EQ(reports[r0 + 1].outcome, CSL_DELIVERED);
    CHECK_EQ(d.heard, heard);
    CHECK_EQ(csl_airtime_waiting(), 1);
    /* With the copy sent, nothing is reserved any more. */
    air_used = AIRTIME_ADMIT_HIGH_US - COST_SHORT - SHORT_SLACK;
    run_until(now_us + 12000000);
    CHECK_EQ(n_reports, r0 + 3);
    CHECK_EQ(reports[r0 + 2].outcome, CSL_DELIVERED);
    CHECK_EQ(d.heard, heard + 1);
}

/* A job that waits for airtime is dropped once it has waited
 * CSL_AIRTIME_LIFETIME_US since it was queued, at the first look after
 * that, with the rest of its datagram; nothing is sent, no attempt
 * counted, the pool is free again. */
static void test_airtime_expiry(void) {
    reset();
    struct device d, e;
    add_device(&d, 0xA0, 250000, 0);
    add_device(&e, 0xB0, 500000, 0);
    air_used = AIRTIME_BUDGET_US;
    uint64_t t0 = now_us;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, CSL_JOB_MORE, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_broadcast(body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    run_until(t0 + 85000000);
    CHECK_EQ(n_sent, 0);
    CHECK_EQ(n_reports, 0);
    CHECK_EQ(csl_airtime_waiting(), 2);
    /* Queued later: its own lifetime. */
    CHECK(csl_enqueue_data(e.eui, body, sizeof body, 4, 0, CSL_KEY_NETWORK));
    run_until(t0 + CSL_AIRTIME_LIFETIME_US + CSL_AIRTIME_RECHECK_US + 1100000);
    CHECK_EQ(n_sent, 0);
    CHECK_EQ(n_reports, 4);
    for (unsigned i = 0; i < 4 && i < n_reports; i++) {
        CHECK(reports[i].final);
        CHECK_EQ(reports[i].attempt, 0);
        CHECK_EQ(reports[i].wake_frames, 0);
        CHECK(reports[i].id != 4);
        if (reports[i].id == 1 && i + 1 < n_reports && reports[i + 1].id == 1) {
            CHECK_EQ(reports[i].outcome, CSL_NO_AIRTIME);
            CHECK_EQ(reports[i + 1].outcome, CSL_ABANDONED);
        }
    }
    CHECK_EQ(csl_airtime_waiting(), 1);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL - 1);
    run_until(t0 + 85000000 + CSL_AIRTIME_LIFETIME_US + CSL_AIRTIME_RECHECK_US + 1100000);
    CHECK_EQ(n_reports, 5);
    CHECK_EQ(reports[4].id, 4);
    CHECK_EQ(reports[4].outcome, CSL_NO_AIRTIME);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);
    CHECK_EQ(csl_airtime_waiting(), 0);
    CHECK_EQ(n_sent, 0);
}

/* Under load, with every frame charged: the hour never passes 27 s, every
 * train that starts is whole (its Data frame follows a wake-up frame with
 * rendezvous 0), and what does not fit waits and then expires. */
static void test_airtime_ceiling(void) {
    reset();
    static struct device devs[4];
    for (unsigned i = 0; i < 4; i++) {
        add_device(&devs[i], (uint8_t)(0xA0 + 0x10 * i), 150000 + 200000 * i, 0);
    }
    anchor_device(&devs[0], 1);
    anchor_device(&devs[1], 2);
    air_track = true;
    air_used  = AIRTIME_ADMIT_LOW_US - 3000000u;
    unsigned r0 = n_reports, s0 = n_sent;
    for (uint16_t k = 0; k < 40; k++) {
        CHECK(csl_enqueue_data(devs[k % 4].eui, body, sizeof body, (uint16_t)(10 + k), 0,
                               CSL_KEY_NETWORK));
        if (k % 8 == 0) {
            CHECK(csl_enqueue_broadcast(body, sizeof body, (uint16_t)(100 + k), 0,
                                        CSL_KEY_NETWORK));
        }
    }
    run_until(now_us + 400000000);
    CHECK(air_used <= AIRTIME_ADMIT_HIGH_US);
    unsigned delivered = 0, expired = 0, other = 0;
    for (unsigned i = r0; i < n_reports; i++) {
        if (reports[i].outcome == CSL_DELIVERED) {
            delivered++;
        } else if (reports[i].outcome == CSL_NO_AIRTIME) {
            expired++;
        } else {
            other++;
        }
    }
    CHECK(delivered > 10);
    CHECK(expired > 0);
    CHECK_EQ(other, 0);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);
    for (unsigned i = s0 + 1; i < n_sent; i++) {
        enum mac_class c = mac_classify(sent[i].frame, sent[i].len);
        if (c == MAC_DATA || c == MAC_DATA_PENDING || c == MAC_BROADCAST) {
#if RADIO_FP_COALESCE
            /* #76: a follow-up comes right after a Data frame with Frame
             * Pending to the same device, without a train. */
            if (mac_classify(sent[i - 1].frame, sent[i - 1].len) == MAC_DATA_PENDING
                && memcmp(sent[i - 1].frame + 3, sent[i].frame + 3, 8) == 0
                && sent[i].start_us <= sent[i - 1].end_us + CSL_FP_WINDOW_US) {
                continue;
            }
#endif
            struct mac_wakeup w;
            CHECK(mac_parse_wakeup(sent[i - 1].frame, sent[i - 1].len, &w));
            CHECK_EQ(w.rendezvous, 0);
        }
    }
    printf("test_csl: airtime ceiling: %u delivered, %u expired, %lu ms charged\n",
           delivered, expired, (unsigned long)(air_used / 1000u));
}

/* Where a train put the predicted sample (src/csl_steer.h): (fw - start)
 * modulo the step, with start the coordinator's start_us (its first
 * frame's check, TX_SETUP_US before the frame) and fw the grid point of
 * the anchor nearest the train's Data frame, sent[data]. The anchor is
 * the one the Enhanced ACK ending at stamp with phase placed; the device
 * has no drift estimate, so the prediction is that grid. */
static uint32_t train_phase(unsigned first, unsigned data, uint64_t stamp, uint16_t phase) {
    uint64_t grid  = stamp - (uint64_t)phase * CSL_UNIT_US % CSL_PERIOD_US;
    uint64_t fw    = grid + (sent[data].start_us - grid + CSL_PERIOD_US / 2u) / CSL_PERIOD_US * CSL_PERIOD_US;
    uint64_t start = sent[first].start_us - TX_SETUP_US;
    return (uint32_t)((fw - start) % CSL_STEER_STEP_US);
}

/* After one missed ACK, attempt 2 goes on the anchor with twice the guard
 * (about 44 wake-up frames, not 248): a device whose sample moved 60 ms,
 * outside the 40 ms guard but inside 80 ms, is found there, whether it
 * moved earlier (before the short train) or later (after its Data frame);
 * the ACK refreshes the anchor, and the next frame has the normal guard
 * again. Since #91 the retry aims at its own phase (src/csl_steer.h
 * CSL_STEER_RETRY_PHASE_US), the first attempt and the next frame at the
 * normal one. (fa9331f's 10 ms guard left only the early case, #89.) */
static void test_wide_retry(void) {
    static const int shifts[] = {-1, 1};
    for (unsigned k = 0; k < 2; k++) {
        reset();
        struct device d;
        add_device(&d, 0xA0, 250000, 0);
        anchor_device(&d, 1);
        uint64_t stamp = ack.end_us;
        uint16_t phase = (uint16_t)(ack.frame[21] | ack.frame[22] << 8);
        if (shifts[k] < 0) {
            d.first_sample_us -= 3u * CSL_SAMPLE_GUARD_US / 2u; /* before the train */
        } else {
            d.first_sample_us += 3u * CSL_SAMPLE_GUARD_US / 2u; /* after its Data frame */
        }
        unsigned r0 = n_reports, s0 = n_sent;
        CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
        run_until(now_us + 6000000);
        CHECK_EQ(n_reports, r0 + 2);
        CHECK_EQ(reports[r0].outcome, CSL_NO_ACK);
        CHECK(reports[r0].anchored);
        CHECK(reports[r0].wake_frames >= SHORT_MIN && reports[r0].wake_frames <= SHORT_MAX + 1u);
        CHECK_EQ(reports[r0 + 1].outcome, CSL_DELIVERED);
        CHECK_EQ(reports[r0 + 1].attempt, 2);
        CHECK(reports[r0 + 1].anchored);
        CHECK(reports[r0 + 1].wake_frames >= WIDE_MIN && reports[r0 + 1].wake_frames <= WIDE_MAX);
        /* Each attempt on its phase, on the anchor's grid. */
        unsigned d1 = data_index(s0), d2 = data_index(d1 + 1u);
        CHECK(d2 < n_sent);
        if (d2 >= n_sent) {
            continue;
        }
        CHECK_EQ(train_phase(s0, d1, stamp, phase), CSL_STEER_PHASE_US);
        CHECK_EQ(train_phase(d1 + 1u, d2, stamp, phase), CSL_STEER_RETRY_PHASE_US);
        /* The retry's train covers twice the guard each side of the
         * anchor's sample, so the moved sample (60 ms off) is inside it. */
        uint64_t sample = dev_last_sample(&d, sent[d2].start_us);
        CHECK(sample > sent[d1 + 1u].start_us && sample < sent[d2].start_us);
        CHECK(csl_anchor_known(d.eui));
        stamp = ack.end_us;
        phase = (uint16_t)(ack.frame[21] | ack.frame[22] << 8);
        unsigned s1 = n_sent;
        CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
        run_until(now_us + 3000000);
        CHECK_EQ(n_reports, r0 + 3);
        CHECK_EQ(reports[r0 + 2].outcome, CSL_DELIVERED);
        CHECK_EQ(reports[r0 + 2].attempt, 1);
        CHECK(reports[r0 + 2].wake_frames >= SHORT_MIN && reports[r0 + 2].wake_frames <= SHORT_MAX + 1u);
        unsigned d3 = data_index(s1);
        CHECK(d3 < n_sent);
        if (d3 < n_sent) {
            CHECK_EQ(train_phase(s1, d3, stamp, phase), CSL_STEER_PHASE_US);
        }
    }
}


/* --- The driver's refusals and the listen's verdicts (#90) ------------------
 * The stub port answers as src/radio_csl.c over src/cc110l.c does
 * (tests/host/drv_model.h), so that these reach the coordinator. */

/* The radio task held off right after the fifth wake-up frame of a short
 * train. 6 ms, past Tdisregard: the driver takes the next frame as a new
 * transmission within Toff of the last one's charged end. A PSA build
 * refuses it (CC_TX_TOFF): the attempt ends as failed with the five frames
 * it sent and their airtime only, and the retry on the same anchor, 2 s
 * later (CSL_RETRY_GAP_US), is delivered. A 1 % build sends it and counts
 * a close start; the device still hears the train. 4 ms, under
 * Tdisregard less PSA_SETUP_US: the train goes on in both modes, and a PSA
 * build charges the gap with the frame after it (span charging, G7). */
static void test_toff_refusal(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    anchor_device(&d, 1);
    unsigned r0 = n_reports, s0 = n_sent;
    stall_at    = s0 + 5u;
    stall_us    = PSA_TDISREGARD_US + 1000u;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    run_until(now_us + 4000000);
    CHECK_EQ(drv.ton, 0);
    CHECK_EQ(drv.busy, 0);
    CHECK(n_sent > s0 + 6u);
    if (n_sent <= s0 + 6u) {
        return;
    }
    /* The next frame's check, past Tdisregard after the fifth's charged
     * end. */
    CHECK(sent[s0 + 5u].start_us - TX_SETUP_US >= charged_end(&sent[s0 + 4u]) + PSA_TDISREGARD_US);
#if RADIO_PSA
    CHECK_EQ(drv.toff, 1);
    CHECK_EQ(n_reports, r0 + 2);
    CHECK_EQ(reports[r0].outcome, CSL_TX_FAILED);
    CHECK(!reports[r0].final);
    CHECK_EQ(reports[r0].attempt, 1);
    CHECK_EQ(reports[r0].wake_frames, 5);
    CHECK_EQ(reports[r0].air_us, charge_of(s0, s0 + 5u));
    CHECK_EQ(reports[r0 + 1].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[r0 + 1].attempt, 2);
    CHECK(reports[r0 + 1].anchored);
    CHECK(sent[s0 + 5u].start_us - TX_SETUP_US >= charged_end(&sent[s0 + 4u]) + PSA_TOFF_US);
#else
    CHECK_EQ(drv.toff, 0);
    CHECK_EQ(drv.close, 1);
    CHECK_EQ(n_reports, r0 + 1);
    CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[r0].attempt, 1);
#endif
    CHECK_EQ(d.heard, 2);

    reset();
    add_device(&d, 0xA0, 250000, 0);
    anchor_device(&d, 1);
    r0        = n_reports;
    s0        = n_sent;
    stall_at  = s0 + 5u;
    stall_us  = 4000u;
    air_track = true;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    run_until(now_us + 3000000);
    CHECK_EQ(drv.toff + drv.ton + drv.busy + drv.close, 0);
    CHECK_EQ(n_reports, r0 + 1);
    CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[r0].attempt, 1);
#if RADIO_PSA
    CHECK(air_used >= charge_of(s0, n_sent) + stall_us - 200u);
#else
    CHECK_EQ(air_used, charge_of(s0, n_sent));
#endif
}

/* The listen's verdicts other than a packet or the RSSI (src/radio_csl.c
 * csl_port_listen_busy(), src/cca.h): a listen begun at the train's start
 * (the task came back late: shorter than CCA_MIN_US), a gap in its
 * samples, a failed read, and an Enhanced ACK of ours on the air during
 * it. Each is a busy listen: nothing sent, no attempt, no frame counter
 * used, a deferral; the next listen is clear and the frame goes on the
 * first attempt (in a PSA build after Toff from the ACK). */
static void test_listen_verdicts(void) {
    for (unsigned k = 0; k < 4; k++) {
        reset();
        struct device d;
        add_device(&d, 0xA0, 250000, 0);
        unsigned r0 = n_reports, l0 = listens;
        uint32_t ctr = csl_counter(), def0 = csl_stats()->deferrals;
        next_random  = 3; /* backoff 3 x 640 us before the listen */
        CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
        (void)csl_step();           /* set up */
        uint32_t wait = csl_step(); /* the time to its listen */
        CHECK(!csl_idle());
        CHECK_EQ(wait, 3u * CSL_LBT_SLOT_US);
        CHECK_EQ(listens, l0);
        now_us += wait;
        if (k == 0) {
            now_us += CSL_LBT_LISTEN_US; /* the task comes back at the train's start */
        } else if (k == 1) {
            listen_gap_us = CCA_GAP_MAX_US + 60u;
        } else if (k == 2) {
            listen_read_fail = true;
        }
        uint32_t to_start = csl_step(); /* the listen begins */
        CHECK_EQ(listens, l0 + 1u);
        uint64_t ack_end = listen_at + CSL_LBT_LISTEN_US / 2u;
        if (k == 3) {
            own_ack_ends(ack_end);
        }
        CHECK_EQ(to_start, k == 0 ? 0u : CSL_LBT_LISTEN_US);
        now_us += to_start;
        (void)csl_step(); /* the verdict */
        CHECK_EQ(n_sent, 0);
        CHECK_EQ(n_reports, r0 + 1u);
        CHECK_EQ(reports[r0].outcome, CSL_BUSY);
        CHECK_EQ(reports[r0].attempt, 0);
        CHECK(!reports[r0].final);
        CHECK_EQ(csl_counter(), ctr);
        CHECK_EQ(csl_stats()->deferrals, def0 + 1u);
        CHECK_EQ(busy_short, k == 0 ? 1u : 0u);
        CHECK_EQ(busy_gap, k == 1 || k == 2 ? 1u : 0u);
        CHECK_EQ(busy_pkt, k == 3 ? 1u : 0u);
        listen_gap_us    = 0;
        listen_read_fail = false;
        run_until(now_us + 3000000);
        CHECK_EQ(reports[n_reports - 1].outcome, CSL_DELIVERED);
        CHECK_EQ(reports[n_reports - 1].attempt, 1);
        CHECK_EQ(busy_short + busy_gap + busy_pkt, 1u);
        CHECK_EQ(d.heard, 1);
#if RADIO_PSA
        if (k == 3) {
            CHECK(listen_at >= ack_end + PSA_TOFF_US);
        }
#endif
    }
}

/* --- Polite access (stage S4, #78-#82; src/psa.h) ----------------------------- */
/* The first frame of every train is sent with CSL_SEND_CCA, in the step of
 * the listen's verdict; a busy last sample is a busy listen: nothing sent,
 * no attempt, no counter used (#78, G9). */
static void test_first_frame_cca(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    final_busy = true;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    run_until(now_us + 100000);
    CHECK_EQ(n_sent, 0);
    CHECK(cca_sends >= 1);
    CHECK(n_reports >= 1);
    CHECK_EQ(reports[0].outcome, CSL_BUSY);
    CHECK(!reports[0].final);
    CHECK_EQ(reports[0].wake_frames, 0);
    CHECK_EQ(csl_counter(), 1000);
    final_busy = false;
    unsigned c0 = cca_sends;
    run_until(now_us + 1500000);
    CHECK_EQ(d.heard, 1);
    CHECK_EQ(d.last_counter, 1000);
    CHECK_EQ(reports[n_reports - 1].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[n_reports - 1].attempt, 1);
    CHECK_EQ(cca_sends, c0 + 1u); /* one per train: its first frame */
    /* The verdict and the first frame in one step: the first wake-up frame
     * starts right after the listen ends (the simulation's 250 us of
     * setup). */
    CHECK_EQ(sent[0].start_us - TX_SETUP_US, listen_at + CSL_LBT_LISTEN_US);
    /* A 1 % build never asks for Toff. */
    if (!RADIO_PSA) {
        CHECK_EQ(free_at_asks, 0);
    }
}

/* After a busy listen the next one comes after a random deferral (#79,
 * G3): on an anchor one of the device's next CSL_DEFER_PERIODS samples,
 * else 1 to CSL_DEFER_SLOTS times 20 ms; the backoff before the listen
 * stays; no attempt is counted. Every value is reached. */
static void test_deferral(void) {
    unsigned seen_p[CSL_DEFER_PERIODS] = {0}, seen_s[CSL_DEFER_SLOTS] = {0};
    for (uint32_t r = 0; r < 16u; r++) {
        for (int anchored = 0; anchored < 2; anchored++) {
            reset();
            struct device d;
            add_device(&d, 0xA0, 250000, 0);
            if (anchored) {
                anchor_device(&d, 1);
            }
            unsigned r0 = n_reports, l0 = listens;
            uint32_t s0 = csl_stats()->deferrals;
            next_random  = r;
            channel_busy = true;
            CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
            for (unsigned guard = 0; guard < 100000 && n_reports == r0; guard++) {
                run_until(now_us + 100);
            }
            CHECK_EQ(n_reports, r0 + 1);
            CHECK_EQ(reports[r0].outcome, CSL_BUSY);
            CHECK_EQ(reports[r0].attempt, 0);
            CHECK_EQ(csl_stats()->deferrals, s0 + 1u);
            uint64_t busy_at = now_us;
            CHECK_EQ(listens, l0 + 1u);
            for (unsigned guard = 0; guard < 100000 && listens == l0 + 1u; guard++) {
                run_until(now_us + 100);
            }
            CHECK_EQ(listens, l0 + 2u);
            uint64_t gap = listen_at - busy_at;
            if (anchored) {
                /* The busy listen ended at the train's start, sample - guard;
                 * the next one is (1 + r % 4) samples later. */
                uint64_t want = (1u + r % CSL_DEFER_PERIODS) * (uint64_t)CSL_PERIOD_US - CSL_LBT_LISTEN_US;
                CHECK(gap + 2000u >= want && gap <= want + 2000u);
                seen_p[r % CSL_DEFER_PERIODS]++;
            } else {
                uint64_t want = (1u + r % CSL_DEFER_SLOTS) * (uint64_t)CSL_LBT_RETRY_US
                                + (r % CSL_LBT_SLOTS) * CSL_LBT_SLOT_US;
                CHECK(gap + 100u >= want && gap <= want); /* busy_at: up to 100 us late */
                seen_s[r % CSL_DEFER_SLOTS]++;
            }
            channel_busy = false;
            run_until(now_us + 6000000);
            CHECK_EQ(reports[n_reports - 1].outcome, CSL_DELIVERED);
            CHECK_EQ(reports[n_reports - 1].attempt, 1);
        }
    }
    for (unsigned i = 0; i < CSL_DEFER_PERIODS; i++) {
        CHECK(seen_p[i] > 0);
    }
    for (unsigned i = 0; i < CSL_DEFER_SLOTS; i++) {
        CHECK(seen_s[i] > 0);
    }
}

#if RADIO_PSA
/* Toff (#81, G4): no listen within PSA_TOFF_US of our last transmission:
 * the two copies of a pairing window's advertisement are at least that
 * far apart, and a transaction set up before an Enhanced ACK of ours (the
 * driver's charged end, here own_ack_ends()) waits for it, with no attempt. */
static void test_toff(void) {
    reset();
    static struct ccm_key pair;
    ccm_set_key(&pair, v_key2.p);
    struct csl_config cfg = {.pan = TEST_PAN, .key = {&key, &pair}, .counter = 70, .counter_limit = UINT32_MAX};
    memcpy(cfg.own, own, 8);
    csl_init(&cfg);
    uint8_t pkt[84] = {0x7B, 0x3B, 58, 1, 134};
    CHECK(csl_enqueue_broadcast(
        pkt, sizeof pkt, 0xFFFF, CSL_JOB_PAIRING | CSL_JOB_PENDING, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_broadcast(pkt, sizeof pkt, 0xFFFF, CSL_JOB_PAIRING, CSL_KEY_PAIRING));
    run_until(now_us + 3000000);
    CHECK_EQ(n_reports, 2);
    unsigned first2 = n_sent;
    for (unsigned i = 1; i < n_sent; i++) {
        if (mac_classify(sent[i - 1].frame, sent[i - 1].len) == MAC_BROADCAST) {
            first2 = i;
            break;
        }
    }
    CHECK(first2 < n_sent);
    if (first2 < n_sent) {
        CHECK(sent[first2].start_us - TX_SETUP_US >= charged_end(&sent[first2 - 1]) + PSA_TOFF_US);
        CHECK(listen_at >= charged_end(&sent[first2 - 1]) + PSA_TOFF_US);
    }

    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    anchor_device(&d, 1);
    now_us += PSA_TOFF_US;
    unsigned r0 = n_reports;
    uint32_t w0 = csl_stats()->toff_waits;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    (void)csl_step();           /* set up */
    uint32_t wait = csl_step(); /* the time to its listen */
    CHECK(wait > 1000u && !csl_idle());
    uint64_t ack_end = now_us + wait - 500u; /* an ACK of ours ends 0.5 ms before the listen */
    own_ack_ends(ack_end);
    unsigned l0      = listens;
    run_until(now_us + 3000000);
    CHECK_EQ(csl_stats()->toff_waits, w0 + 1u);
    CHECK_EQ(n_reports, r0 + 1);
    CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[r0].attempt, 1);
    CHECK_EQ(listens, l0 + 1u);
    CHECK(listen_at >= ack_end + PSA_TOFF_US);
}

/* csl_step() calls and the virtual time they took until the next report
 * (with ACKs delivered as in run_until()); max: give up after that many. */
static unsigned steps_to_report(unsigned max) {
    unsigned r0 = n_reports, steps = 0;
    while (n_reports == r0 && steps < max) {
        if (ack.pending && now_us >= ack.end_us) {
            ack.pending = false;
            (void)csl_on_frame(ack.frame, MAC_ACK_LEN, ack.crc_ok, ack.end_us);
        }
        uint32_t wait = csl_step();
        steps++;
        uint64_t next = now_us + (wait == UINT32_MAX ? 1000000u : wait);
        if (ack.pending && ack.end_us < next) {
            next = ack.end_us > now_us ? ack.end_us : now_us;
        }
        now_us = next;
    }
    return steps;
}

/* Toff with a clock that runs between csl_step()'s now and the port's
 * answer, as on the bridge (bench 2026-12-16, docs/radio-runtime.md: a
 * port that answered "now plus nothing left" put every listen off for
 * ever, 27,000 "listens moved for toff" a minute and no downlink). With no
 * transmission of ours within PSA_TOFF_US, queued downlinks go out within
 * a bounded number of steps and no listen is moved for Toff; our own
 * trains are kept PSA_TOFF_US apart by the schedule alone; only an
 * Enhanced ACK of ours between set up and listen moves one, once. */
static void test_toff_clock_runs(void) {
    CHECK_EQ(csl_tx_free_at(123456u, 0u), 0u);
    CHECK_EQ(csl_tx_free_at(123456u, 7u), 123463u);

    reset();
    clock_creep_us = 3u;
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    uint32_t w0 = csl_stats()->toff_waits;
    /* Nothing sent yet: the first train (a full one, ~250 wake-up frames). */
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    unsigned steps = steps_to_report(2000u);
    CHECK(steps < 2000u);
    CHECK_EQ(n_reports, 1);
    if (n_reports != 1) {
        return; /* listens put off for ever: the rest cannot run */
    }
    CHECK_EQ(reports[0].outcome, CSL_DELIVERED);
    CHECK_EQ(csl_stats()->toff_waits, w0);
    CHECK(csl_anchor_known(d.eui));

    /* Ten downlinks queued at once (the bench's case), anchored trains:
     * all go out, each train PSA_TOFF_US or more after the last frame. */
    for (uint16_t id = 2; id < 12; id++) {
        CHECK(csl_enqueue_data(d.eui, body, sizeof body, id, 0, CSL_KEY_NETWORK));
    }
    unsigned s0 = n_sent;
    for (unsigned k = 0; k < 10; k++) {
        steps = steps_to_report(500u);
        CHECK(steps < 500u);
        if (steps >= 500u) {
            return;
        }
        CHECK_EQ(reports[n_reports - 1].outcome, CSL_DELIVERED);
    }
    CHECK_EQ(n_reports, 11);
    CHECK_EQ(csl_stats()->toff_waits, w0);
    for (unsigned i = s0 + 1; i < n_sent; i++) {
        if (mac_classify(sent[i - 1].frame, sent[i - 1].len) == MAC_DATA) {
            /* From the charged end, at the driver's check before the STX. */
            CHECK(sent[i].start_us - TX_SETUP_US >= charged_end(&sent[i - 1]) + PSA_TOFF_US);
        }
    }

    /* Our last frame long past, a second idle: no move either. */
    now_us += 1000000u;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 12, 0, CSL_KEY_NETWORK));
    CHECK(steps_to_report(500u) < 500u);
    CHECK_EQ(reports[n_reports - 1].outcome, CSL_DELIVERED);
    CHECK_EQ(csl_stats()->toff_waits, w0);

    /* An Enhanced ACK of ours just before the listen: moved once, then sent. */
    now_us += 1000000u;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 13, 0, CSL_KEY_NETWORK));
    (void)csl_step();           /* set up */
    uint32_t wait = csl_step(); /* the time to its listen */
    CHECK(wait > 1000u && !csl_idle());
    uint64_t ack_end = now_us + wait - 500u;
    own_ack_ends(ack_end);
    CHECK(steps_to_report(500u) < 500u);
    CHECK_EQ(reports[n_reports - 1].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[n_reports - 1].attempt, 1);
    CHECK_EQ(csl_stats()->toff_waits, w0 + 1u);
    CHECK(listen_at >= ack_end + PSA_TOFF_US);
}

/* Ton (#82, G5): from the first wake-up frame's start to the frame's end at
 * most PSA_TON_PLAN_US, for full trains and broadcasts of every length up
 * to MAC_FRAME_MAX (and by the driver's measure, which refuses a frame past
 * PSA_TON_US, #90), and for an anchored train whose guard reached half a
 * period (an anchor hours old), which stays centred on the sample and is
 * still taken. */
static void test_ton_cap(void) {
    uint8_t  big[MAC_BCAST_MAX_PKT] = {0x7B, 0x3B, 58, 1, 134};
    unsigned lens = 0;
    for (size_t len = 1; len <= MAC_DATA_MAX_DGRAM; len += 8) {
        for (int bcast = 0; bcast < 2; bcast++) {
            reset();
            struct device d;
            add_device(&d, 0xA0, 250000, 0);
            uint32_t c0 = csl_stats()->capped;
            if (bcast) {
                size_t bl = len + 8u < MAC_BCAST_MAX_PKT ? len + 8u : MAC_BCAST_MAX_PKT;
                CHECK(csl_enqueue_broadcast(big, bl, 3, 0, CSL_KEY_NETWORK));
            } else {
                CHECK(csl_enqueue_data(d.eui, big, len, 3, 0, CSL_KEY_NETWORK));
            }
            run_until(now_us + 2500000);
            CHECK(n_sent > 200);
            if (n_sent == 0) {
                continue;
            }
            const struct sent *last = &sent[n_sent - 1];
            CHECK(last->len >= 20);
            CHECK(last->end_us - sent[0].start_us <= PSA_TON_PLAN_US);
            CHECK(last->start_us - sent[0].start_us >= CSL_PSA_SPAN_MAX_US(last->len));
            CHECK_EQ(csl_stats()->capped, c0 + 1u);
            CHECK_EQ(reports[n_reports - 1].outcome, CSL_DELIVERED);
            /* By the driver's measure (#90): no Ton refusal, the
             * transmission within the plan and close to it. */
            CHECK_EQ(drv.ton, 0);
            CHECK(drv.ton_max_us <= PSA_TON_PLAN_US);
            CHECK(drv.ton_max_us > PSA_TON_PLAN_US - CSL_PSA_SLACK_US - CSL_STEER_STEP_US);
            lens++;
        }
    }
    CHECK(lens > 20);
    /* The longest frame there is. */
    CHECK(CSL_PSA_SPAN_MAX_US(MAC_FRAME_MAX) + 2u * AIRTIME_FRAME_US(MAC_WAKE_LEN)
              + AIRTIME_FRAME_US(MAC_FRAME_MAX) + CSL_PSA_SLACK_US
          == PSA_TON_PLAN_US);

    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    anchor_device(&d, 1);
    uint64_t stamp = ack.end_us;
    uint64_t grid  = stamp - (uint64_t)(ack.frame[21] | ack.frame[22] << 8) * CSL_UNIT_US % CSL_PERIOD_US;
    now_us += 5ull * 3600u * 1000000u; /* 30 ppm of 5 h: the guard is at its cap */
    unsigned r0 = n_reports, s0 = n_sent;
    uint32_t c0 = csl_stats()->capped;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    run_until(now_us + 3000000);
    CHECK_EQ(n_reports, r0 + 1);
    CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
    CHECK(reports[r0].anchored);
    CHECK_EQ(csl_stats()->capped, c0 + 1u);
    const struct sent *last = &sent[n_sent - 1];
    CHECK(last->end_us - sent[s0].start_us <= PSA_TON_PLAN_US);
    /* Centred within a step: the sample lies half the cut span after the
     * train's start, moved by the phase's shift (#91), which may be later
     * here: never earlier than the uncut train would start. */
    uint64_t sample = dev_last_sample(&d, last->start_us);
    long long off   = (long long)(sample - sent[s0].start_us)
                    - (long long)(CSL_PSA_SPAN_MAX_US(last->len) / 2u);
    CHECK(off > -(long long)CSL_STEER_STEP_US - (long long)TX_SETUP_US - 1000
          && off < (long long)CSL_STEER_STEP_US + 1000);
    /* On the phase: the anchor's sample (no drift estimate after one ACK)
     * CSL_STEER_PHASE_US after a multiple of the step from start_us. */
    uint64_t fw = grid + (last->start_us - grid + CSL_PERIOD_US / 2u) / CSL_PERIOD_US * CSL_PERIOD_US;
    uint64_t start = sent[s0].start_us - TX_SETUP_US;
    CHECK(fw > start && fw - start > CSL_PSA_SPAN_MAX_US(last->len) / 2u - CSL_STEER_STEP_US);
    CHECK_EQ((fw - start) % CSL_STEER_STEP_US, CSL_STEER_PHASE_US);
    /* Not before the uncut train (the guard and up to a step's shift). */
    CHECK(start + CSL_STEER_STEP_US > fw - csl_guard_us(fw - stamp, false));
}
#endif

/* --- Frame Pending coalescing (#76, src/csl.h) --------------------------------
 * Built with RADIO_FP_COALESCE=1 (test_csl_fp, test_csl_fp_psa, and test_csl
 * and test_csl_psa by default) and without (test_csl_nofp, test_csl_nofp_psa,
 * and every program under `make test RADIO_FP_COALESCE=0`): without, no frame
 * ever goes without a train, whatever the device does. */

#if RADIO_FP_COALESCE
/* Run in 100 us steps until n reports have come (or max_us has passed). */
static void run_fine_to_reports(unsigned n, uint64_t max_us) {
    uint64_t end = now_us + max_us;
    while (n_reports < n && now_us < end) {
        run_until(now_us + 100u);
    }
}

/* The Enhanced ACK's end for a Data frame s, as deliver_ack() puts it. */
static uint64_t ack_end_of(const struct sent *s) {
    return s->end_us + ACK_TURN_US + (4u + 4u + 1u + MAC_ACK_LEN + 2u) * BYTE_US;
}

#endif

/* Frame Pending only while another frame for the same device waits; with
 * the option off no frame follows without a train, with it on the frame
 * behind follows the ACK. */
static void test_fp_when_queued(void) {
    reset();
    struct device a, b;
    add_device(&a, 0xA0, 250000, 0);
    add_device(&b, 0xB0, 700000, 0);
    a.fp_listen_us = CSL_FP_WINDOW_US; /* would take a follow-up in either build */
    b.fp_listen_us = CSL_FP_WINDOW_US;
    /* One frame each for two devices: no Frame Pending, no follow-up. */
    CHECK(csl_enqueue_data(a.eui, body, sizeof body, 1, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(b.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    run_until(now_us + 3000000);
    CHECK_EQ(n_reports, 2);
    CHECK_EQ(count_class(MAC_DATA, 0), 2);
    CHECK_EQ(count_class(MAC_DATA_PENDING, 0), 0);
    CHECK_EQ(a.fp_taken + b.fp_taken, 0);
#if RADIO_FP_COALESCE
    CHECK_EQ(csl_stats()->fp_pairs, 0);
    CHECK(!reports[0].follow && !reports[1].follow);
#endif
    /* Two for a: the first carries Frame Pending. */
    unsigned s0 = n_sent, r0 = n_reports;
    CHECK(csl_enqueue_data(a.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(a.eui, body, sizeof body, 4, 0, CSL_KEY_NETWORK));
    run_until(now_us + 3000000);
    CHECK_EQ(n_reports, r0 + 2);
    unsigned i1 = data_index(s0), i2 = data_index(i1 + 1u);
    CHECK(i2 < n_sent);
    if (i2 >= n_sent) {
        return;
    }
    CHECK_EQ(mac_classify(sent[i1].frame, sent[i1].len), MAC_DATA_PENDING);
    CHECK_EQ(mac_classify(sent[i2].frame, sent[i2].len), MAC_DATA);
    CHECK_EQ(reports[r0 + 1].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[r0 + 1].attempt, 1);
#if RADIO_FP_COALESCE
    CHECK_EQ(i2, i1 + 1u); /* no wake-up frame between */
    CHECK(reports[r0 + 1].follow);
    CHECK_EQ(reports[r0 + 1].wake_frames, 0);
    CHECK_EQ(a.fp_taken, 1);
    CHECK_EQ(csl_stats()->fp_pairs, 1);
    CHECK_EQ(csl_stats()->fp_ok, 1);
    CHECK_EQ(csl_stats()->fp_miss, 0);
#else
    /* Option off: behind its own train, although the device listened. */
    struct mac_wakeup w;
    CHECK(mac_parse_wakeup(sent[i2 - 1].frame, sent[i2 - 1].len, &w));
    CHECK_EQ(w.rendezvous, 0);
    CHECK(reports[r0 + 1].anchored);
    CHECK_EQ(a.fp_taken, 0);
    /* And never in a stream of frames to one device. */
    for (uint16_t id = 10; id < 20; id++) {
        CHECK(csl_enqueue_data(a.eui, body, sizeof body, id, 0, CSL_KEY_NETWORK));
    }
    unsigned s1 = n_sent;
    run_until(now_us + 20000000);
    for (unsigned i = s1 + 1u; i < n_sent; i++) {
        enum mac_class c = mac_classify(sent[i].frame, sent[i].len);
        if (c == MAC_DATA || c == MAC_DATA_PENDING) {
            CHECK(mac_parse_wakeup(sent[i - 1].frame, sent[i - 1].len, &w));
            CHECK_EQ(w.rendezvous, 0);
        }
    }
    CHECK_EQ(a.fp_taken, 0);
    CHECK_EQ(n_reports, r0 + 12);
#endif
}

#if RADIO_FP_COALESCE
/* The follow-up: right after the ACK (settle, listen, frame; in a PSA
 * build within Toff of our Data frame, as part of the dialogue, owner
 * decision 2026-12-17); a listen with the last sample before it; its
 * report; the anchor left as the trained ACK placed it. */
static void test_fp_follow(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    anchor_device(&d, 1);
    unsigned s0 = n_sent, r0 = n_reports, l0 = listens, c0 = cca_sends;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    run_until(now_us + 1500000);
    CHECK_EQ(n_reports, r0 + 2);
    unsigned i1 = data_index(s0), i2 = data_index(i1 + 1u);
    CHECK_EQ(i2, i1 + 1u);
    if (i2 != i1 + 1u || n_reports != r0 + 2) {
        return;
    }
    uint64_t ack_end = ack_end_of(&sent[i1]);
    uint64_t data_at = sent[i2].start_us - TX_SETUP_US; /* the port's call */
    CHECK_EQ(listens, l0 + 2);
    CHECK_EQ(cca_sends, c0 + 2); /* the train's first frame, the follow-up */
    CHECK_EQ(listen_at + CSL_FP_LISTEN_US, data_at);
    CHECK(listen_at >= ack_end + CSL_FP_SETTLE_US);
    CHECK_EQ(listen_at, ack_end + CSL_FP_SETTLE_US);
#if RADIO_PSA
    /* About 1.5 ms after the device's ACK, within Toff of our Data frame:
     * the driver let it go for the dialogue, marked as the follow-up. */
    CHECK_EQ(data_at - ack_end, CSL_FP_SETTLE_US + CSL_FP_LISTEN_US);
    CHECK(data_at < charged_end(&sent[i1]) + PSA_TOFF_US);
    CHECK(sent[i2].followup && sent[i2].in_dlg);
    CHECK(!sent[i1].followup && !sent[i1].in_dlg);
    CHECK_EQ(drv.dlg_followups, 1);
    CHECK_EQ(drv.toff, 0);
    CHECK(fp_free_asks >= 3u); /* fp_try(), the listen's start, its verdict */
#endif
    CHECK(data_at + CSL_FP_LISTEN_US <= ack_end + CSL_FP_WINDOW_US);
    const struct csl_report *f = &reports[r0 + 1];
    CHECK_EQ(f->id, 3);
    CHECK_EQ(f->outcome, CSL_DELIVERED);
    CHECK(f->final && f->follow && !f->anchored);
    CHECK_EQ(f->attempt, 1);
    CHECK_EQ(f->wake_frames, 0);
    CHECK_EQ(f->follow_us, data_at - ack_end);
    CHECK_EQ(f->anchor.kind, CSL_AERR_NONE);
    CHECK_EQ(f->air_us, AIRTIME_FRAME_US(sent[i2].len));
    CHECK(!reports[r0].follow && reports[r0].anchored);
    CHECK_EQ(d.fp_taken, 1);
    CHECK_EQ(d.took, 3);
    CHECK_EQ(d.bad_dups, 0);
    /* Seq and counter as any frame: the next ones. */
    CHECK_EQ(sent[i2].frame[2], (uint8_t)(sent[i1].frame[2] + 1u));
    CHECK_EQ(csl_counter(), 1003);
    CHECK_EQ(csl_stats()->fp_pairs, 1);
    CHECK_EQ(csl_stats()->fp_ok, 1);
    /* The anchor stays usable: the next frame's short train is taken. */
    CHECK(csl_anchor_known(d.eui));
    r0 = n_reports;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 4, 0, CSL_KEY_NETWORK));
    run_until(now_us + 2000000);
    CHECK_EQ(n_reports, r0 + 1);
    CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
    CHECK(reports[r0].anchored && !reports[r0].follow);
    CHECK_EQ(reports[r0].attempt, 1);
}

/* A device that sleeps despite Frame Pending: the follow-up gets no ACK and
 * the frame goes behind a train at once, with its seq, as attempt 2, with
 * no anchor miss; its three trained attempts are all still there. */
static void test_fp_fallback(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    d.fp_listen_us = 0;
    anchor_device(&d, 1);
    uint32_t wide0 = csl_stats()->wide;
    unsigned s0 = n_sent, r0 = n_reports;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    run_until(now_us + 3000000);
    CHECK_EQ(n_reports, r0 + 3);
    if (n_reports != r0 + 3) {
        return;
    }
    CHECK_EQ(reports[r0].outcome, CSL_DELIVERED);
    const struct csl_report *m = &reports[r0 + 1], *t = &reports[r0 + 2];
    CHECK_EQ(m->id, 3);
    CHECK(m->follow && !m->final);
    CHECK_EQ(m->outcome, CSL_NO_ACK);
    CHECK_EQ(m->attempt, 1);
    CHECK_EQ(t->id, 3);
    CHECK_EQ(t->outcome, CSL_DELIVERED);
    CHECK(!t->follow && t->anchored);
    CHECK_EQ(t->attempt, 2);
    CHECK_EQ(csl_stats()->wide, wide0); /* the follow-up's miss is no anchor miss */
    unsigned i1 = data_index(s0), i2 = data_index(i1 + 1u), i3 = data_index(i2 + 1u);
    CHECK(i3 < n_sent);
    if (i3 >= n_sent) {
        return;
    }
    CHECK_EQ(i2, i1 + 1u);
    CHECK(i3 > i2 + 1u); /* behind a train */
    CHECK_EQ(sent[i3].frame[2], sent[i2].frame[2]); /* same seq */
    /* No retry gap: the train goes on the device's next sample. */
    CHECK(sent[i3].start_us - sent[i2].end_us < CSL_RETRY_GAP_US);
    CHECK_EQ(csl_stats()->fp_pairs, 1);
    CHECK_EQ(csl_stats()->fp_ok, 0);
    CHECK_EQ(csl_stats()->fp_miss, 1);
    CHECK_EQ(csl_stats()->fp_no_ack, 1);
    CHECK_EQ(d.took, 3);
    CHECK_EQ(d.bad_dups, 0);

    /* Deaf after the pair's first frame: the follow-up and three trained
     * attempts, then the frame is dropped. */
    r0 = n_reports;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 4, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 5, 0, CSL_KEY_NETWORK));
    run_fine_to_reports(r0 + 2u, 3000000u); /* 4 delivered, 5's follow-up missed */
    CHECK_EQ(n_reports, r0 + 2);
    CHECK(reports[r0 + 1].follow);
    d.deaf = true;
    run_until(now_us + 20000000);
    CHECK_EQ(n_reports, r0 + 2 + CSL_ATTEMPTS);
    const struct csl_report *last = &reports[n_reports - 1];
    CHECK_EQ(last->id, 5);
    CHECK(last->final && !last->follow);
    CHECK_EQ(last->outcome, CSL_NO_ACK);
    CHECK_EQ(last->attempt, CSL_ATTEMPTS + 1u);
    CHECK_EQ(csl_free_jobs(), CSL_JOB_POOL);
}

/* The second of two frames queued back to back, while the first waits for
 * its listen: the first is sealed again with Frame Pending, same seq and
 * counter, and the second follows. Too close to the listen: not resealed. */
static void test_fp_reseal(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    anchor_device(&d, 1);
    /* The device's next sample 600 ms ahead. */
    now_us = dev_last_sample(&d, now_us) + 400000u;
    unsigned s0 = n_sent, r0 = n_reports;
    uint32_t ctr = csl_counter();
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    (void)csl_step();
    uint32_t wait = csl_step();
    CHECK(wait > CSL_FP_RESEAL_US && !csl_idle());
    CHECK_EQ(csl_counter(), ctr + 1u);
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    CHECK_EQ(csl_stats()->fp_resealed, 1);
    CHECK_EQ(csl_counter(), ctr + 1u);
    run_until(now_us + 1500000);
    CHECK_EQ(n_reports, r0 + 2);
    unsigned i1 = data_index(s0), i2 = data_index(i1 + 1u);
    CHECK_EQ(i2, i1 + 1u);
    if (i2 != i1 + 1u) {
        return;
    }
    uint8_t         pt[MAC_FRAME_MAX];
    struct mac_data m;
    CHECK_EQ(mac_open_data(&key, sent[i1].frame, sent[i1].len, pt, sizeof pt, &m), MAC_OPEN_OK);
    CHECK(m.pending);
    CHECK_EQ(m.counter, ctr);
    CHECK(reports[r0 + 1].follow);
    CHECK_EQ(reports[r0 + 1].outcome, CSL_DELIVERED);
    CHECK_EQ(csl_counter(), ctr + 2u);

    /* Within CSL_FP_RESEAL_US of the listen: left as it is. */
    now_us = dev_last_sample(&d, now_us) + 400000u;
    s0 = n_sent;
    r0 = n_reports;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 4, 0, CSL_KEY_NETWORK));
    (void)csl_step();
    wait = csl_step();
    CHECK(wait > CSL_FP_RESEAL_US);
    now_us += wait - CSL_FP_RESEAL_US + 1u;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 5, 0, CSL_KEY_NETWORK));
    CHECK_EQ(csl_stats()->fp_resealed, 1);
    run_until(now_us + 3000000);
    CHECK_EQ(n_reports, r0 + 2);
    i1 = data_index(s0);
    i2 = data_index(i1 + 1u);
    CHECK(i2 < n_sent && i2 > i1 + 1u); /* behind its own train */
    CHECK_EQ(mac_classify(sent[i1].frame, sent[i1].len), MAC_DATA);
    CHECK(!reports[r0 + 1].follow);
}

/* Toff and the follow-up. PSA: a frame of ours outside the dialogue (an
 * Enhanced ACK to another device, a beacon: own_ack_ends()) after the
 * device's ACK moves Toff past the follow-up's listen, which the dialogue
 * does not lift: not sent then (busy), the frame goes behind a train, and
 * nothing of ours starts within Toff of that frame. 1 %: no Toff, but our
 * ACK on the air during the follow-up's listen makes it busy. */
static void test_fp_toff(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    anchor_device(&d, 1);
    unsigned r0 = n_reports, s0 = n_sent;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    run_fine_to_reports(r0 + 1u, 1500000u);
    CHECK_EQ(n_reports, r0 + 1);
    CHECK(!csl_idle()); /* the follow-up is set up */
#if RADIO_PSA
    uint64_t our_ack = now_us + 20000u;
#else
    uint64_t our_ack = now_us + CSL_FP_SETTLE_US + 300u; /* inside its listen */
#endif
    own_ack_ends(our_ack);
    run_until(now_us + 3000000);
    CHECK_EQ(csl_stats()->fp_pairs, 1);
    CHECK_EQ(csl_stats()->fp_miss, 1);
    CHECK_EQ(csl_stats()->fp_busy, 1);
#if !RADIO_PSA
    /* The busy listen's report (not logged by the port, not final). */
    CHECK_EQ(n_reports, r0 + 3);
    CHECK_EQ(reports[r0 + 1].outcome, CSL_BUSY);
    CHECK(reports[r0 + 1].follow && !reports[r0 + 1].final);
    CHECK_EQ(reports[r0 + 1].follow_us, 0);
    CHECK_EQ(busy_pkt, 1);
    r0++;
#else
    CHECK_EQ(csl_stats()->toff_waits, 1);
#endif
    CHECK_EQ(n_reports, r0 + 2);
    CHECK_EQ(reports[r0 + 1].id, 3);
    CHECK_EQ(reports[r0 + 1].outcome, CSL_DELIVERED);
    CHECK(!reports[r0 + 1].follow && reports[r0 + 1].anchored);
    CHECK_EQ(reports[r0 + 1].attempt, 1); /* a busy listen is no attempt */
    unsigned i1 = data_index(s0);
    for (unsigned i = i1 + 1u; i < n_sent; i++) {
#if RADIO_PSA
        CHECK(sent[i].start_us - TX_SETUP_US >= our_ack + PSA_TOFF_US);
#else
        CHECK(sent[i].start_us > our_ack);
#endif
    }
}

#if RADIO_PSA
/* Every frame of ours from sent[from] on keeps Toff from the frame before
 * (or continues it, a train), but a follow-up the dialogue let go: within
 * Toff, marked as the follow-up, right behind our Data frame with Frame
 * Pending to the same device. */
static void check_toff_kept(unsigned from) {
    for (unsigned i = from + 1u; i < n_sent; i++) {
        uint64_t at  = sent[i].start_us - TX_SETUP_US;
        uint64_t end = charged_end(&sent[i - 1u]);
        uint64_t gap = at > end ? at - end : 0u;
        if (sent[i].in_dlg) {
            CHECK(sent[i].followup);
            CHECK(gap < PSA_TOFF_US);
            CHECK_EQ(mac_classify(sent[i - 1u].frame, sent[i - 1u].len), MAC_DATA_PENDING);
            CHECK(memcmp(sent[i].frame + 3, sent[i - 1u].frame + 3, 8) == 0);
        } else {
            CHECK(gap < PSA_TDISREGARD_US - PSA_SETUP_US || gap >= PSA_TOFF_US);
        }
    }
}

/* The dialogue reading for the follow-up (owner decision 2026-12-17):
 *   - a pair for one device and a frame for another queued with it: the
 *     follow-up goes within Toff, every other frame keeps Toff, nothing is
 *     refused by the driver;
 *   - the device's next frame after the follow-up's ACK gets our ACK in
 *     the dialogue (modelled: drv_own_ack_in_dialogue()); the next frame
 *     for the device goes behind a train, PSA_TOFF_US after that ACK;
 *   - a dialogue that would pass PSA_TON_DLG_US: the follow-up is not let
 *     go within Toff, it waits for Toff as before the decision. */
static void test_fp_dialogue(void) {
    reset();
    struct device d, e;
    add_device(&d, 0xA0, 250000, 0);
    add_device(&e, 0xB0, 600000, 0);
    anchor_device(&d, 1);
    anchor_device(&e, 2);
    unsigned s0 = n_sent, r0 = n_reports;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 4, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(e.eui, body, sizeof body, 5, 0, CSL_KEY_NETWORK));
    run_until(now_us + 4000000);
    CHECK_EQ(n_reports, r0 + 3);
    for (unsigned i = r0; i < n_reports; i++) {
        CHECK_EQ(reports[i].outcome, CSL_DELIVERED);
        CHECK_EQ(reports[i].follow, reports[i].id == 4);
    }
    CHECK_EQ(csl_stats()->fp_ok, 1);
    CHECK_EQ(drv.dlg_followups, 1);
    CHECK_EQ(drv.toff + drv.ton + drv.busy, 0);
    check_toff_kept(s0);

    /* Our ACK to the device's next frame, 20 ms after its ACK to the
     * follow-up, continues the dialogue; nothing else of ours within Toff
     * of it. */
    reset();
    add_device(&d, 0xA0, 250000, 0);
    anchor_device(&d, 1);
    s0 = n_sent;
    r0 = n_reports;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    run_fine_to_reports(r0 + 2u, 2000000u);
    CHECK_EQ(n_reports, r0 + 2);
    CHECK(reports[r0 + 1].follow);
    CHECK_EQ(drv.dlg_followups, 1);
    unsigned last  = n_sent;
    uint64_t start = drv.dlg_start_us;
    uint64_t our   = now_us + 20000u;
    drv_own_ack_in_dialogue(&drv, our);
    CHECK(drv.dlg_valid && drv.dlg_start_us == start);
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 4, 0, CSL_KEY_NETWORK));
    run_until(now_us + 3000000);
    CHECK_EQ(n_reports, r0 + 3);
    CHECK_EQ(reports[r0 + 2].outcome, CSL_DELIVERED);
    CHECK(!reports[r0 + 2].follow && reports[r0 + 2].anchored);
    CHECK(last < n_sent);
    for (unsigned i = last; i < n_sent; i++) {
        CHECK(!sent[i].in_dlg);
        CHECK(sent[i].start_us - TX_SETUP_US >= our + PSA_TOFF_US);
    }
    CHECK_EQ(drv.toff, 0);
    check_toff_kept(s0);

    /* A dialogue at its 4 s: the follow-up waits for Toff. Up to the first
     * frame's ACK, without the step that would set the follow-up up. */
    reset();
    add_device(&d, 0xA0, 250000, 0);
    anchor_device(&d, 1);
    s0 = n_sent;
    r0 = n_reports;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    while (!(ack.pending && now_us >= ack.end_us) && now_us < 20000000u + 5000000u) {
        uint32_t wait = csl_step();
        uint64_t next = wait == UINT32_MAX ? now_us + 1000u : now_us + (wait ? wait : 0u);
        if (ack.pending && ack.end_us < next) {
            next = ack.end_us;
        }
        now_us = next;
    }
    CHECK(ack.pending);
    ack.pending = false;
    CHECK(csl_on_frame(ack.frame, MAC_ACK_LEN, ack.crc_ok, ack.end_us));
    CHECK_EQ(n_reports, r0 + 1);
    /* The dialogue began (say, the device's uplinks before) so long ago
     * that a frame keyed within the slack would pass 4 s. */
    drv.dlg_start_us = now_us + CC110L_FOLLOWUP_SLACK_US + PSA_SETUP_US
                       + AIRTIME_FRAME_US(MAC_FRAME_MAX) - PSA_TON_DLG_US;
    run_until(now_us + 3000000);
    CHECK_EQ(n_reports, r0 + 2);
    unsigned i1 = data_index(s0), i2 = data_index(i1 + 1u);
    CHECK_EQ(i2, i1 + 1u);
    if (i2 == i1 + 1u && n_reports == r0 + 2) {
        CHECK(reports[r0 + 1].follow);
        CHECK_EQ(reports[r0 + 1].outcome, CSL_DELIVERED);
        CHECK(sent[i2].followup && !sent[i2].in_dlg);
        CHECK(sent[i2].start_us - TX_SETUP_US >= charged_end(&sent[i1]) + PSA_TOFF_US);
    }
    CHECK_EQ(drv.dlg_followups, 0);
    CHECK_EQ(drv.toff, 0);
    check_toff_kept(s0);
}
#endif

/* Held past its window (flash work, csl_hold()): the follow-up counts as
 * late and the frame goes behind a train. While it may still go, the
 * coordinator is not idle (no flash work before it); afterwards it is. */
static void test_fp_late(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    anchor_device(&d, 1);
    unsigned r0 = n_reports;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, 0, CSL_KEY_NETWORK));
    /* Up to the ACK's arrival, without the step that would set the
     * follow-up up. */
    while (!(ack.pending && now_us >= ack.end_us) && now_us < 20000000u + 5000000u) {
        uint32_t wait = csl_step();
        uint64_t next = wait == UINT32_MAX ? now_us + 1000u : now_us + (wait ? wait : 0u);
        if (ack.pending && ack.end_us < next) {
            next = ack.end_us;
        }
        now_us = next;
    }
    CHECK(ack.pending);
    ack.pending = false;
    CHECK(csl_on_frame(ack.frame, MAC_ACK_LEN, ack.crc_ok, ack.end_us));
    CHECK_EQ(n_reports, r0 + 1);
    uint64_t ack_end = ack.end_us;
    csl_hold(true);
    CHECK(!csl_idle() && csl_busy() && !csl_quiet_for(1000u));
    CHECK_EQ(csl_step(), UINT32_MAX);
    now_us = ack_end + CSL_FP_WINDOW_US - 1u;
    CHECK(!csl_idle());
    now_us = ack_end + CSL_FP_WINDOW_US;
    CHECK(csl_idle() && !csl_busy());
    csl_hold(false);
    run_until(now_us + 3000000);
    CHECK_EQ(csl_stats()->fp_miss, 1);
    CHECK_EQ(csl_stats()->fp_late, 1);
    CHECK_EQ(n_reports, r0 + 2);
    CHECK(!reports[r0 + 1].follow && reports[r0 + 1].anchored);
    CHECK_EQ(reports[r0 + 1].outcome, CSL_DELIVERED);
    CHECK_EQ(reports[r0 + 1].attempt, 1);
}

/* At most CSL_FP_CHAIN_MAX follow-ups in a row; a pairing job neither
 * follows nor is followed. */
static void test_fp_chain_and_pairing(void) {
    reset();
    struct device d;
    add_device(&d, 0xA0, 250000, 0);
    anchor_device(&d, 1);
    unsigned r0 = n_reports;
    for (uint16_t id = 2; id < 2u + CSL_FP_CHAIN_MAX + 2u; id++) {
        CHECK(csl_enqueue_data(d.eui, body, sizeof body, id, 0, CSL_KEY_NETWORK));
    }
    run_until(now_us + 5000000);
    CHECK_EQ(n_reports, r0 + CSL_FP_CHAIN_MAX + 2u);
    unsigned follows = 0;
    for (unsigned i = r0; i < n_reports; i++) {
        CHECK_EQ(reports[i].outcome, CSL_DELIVERED);
        follows += reports[i].follow;
    }
    CHECK_EQ(follows, CSL_FP_CHAIN_MAX);
    CHECK(!reports[n_reports - 1].follow);
    CHECK_EQ(csl_stats()->fp_pairs, CSL_FP_CHAIN_MAX + 1u);
    CHECK_EQ(csl_stats()->fp_ok, CSL_FP_CHAIN_MAX);
    CHECK_EQ(csl_stats()->fp_chain_cut, 1);

    reset();
    add_device(&d, 0xA0, 250000, 0);
    anchor_device(&d, 1);
    r0 = n_reports;
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 2, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 3, CSL_JOB_PAIRING, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_data(d.eui, body, sizeof body, 4, 0, CSL_KEY_NETWORK));
    run_until(now_us + 6000000);
    CHECK_EQ(n_reports, r0 + 3);
    for (unsigned i = r0; i < n_reports; i++) {
        CHECK_EQ(reports[i].outcome, CSL_DELIVERED);
        CHECK(!reports[i].follow);
    }
    CHECK_EQ(csl_stats()->fp_pairs, 0);
    CHECK_EQ(d.fp_taken, 0);
}
#endif

int main(void) {
    ccm_set_key(&key, v_key.p);
    test_bootstrap_then_anchored();
    test_frame_pending();
    test_no_ack_retries();
    test_anchor_miss_falls_back();
    test_anchor_forget();
    test_bad_ack();
    test_listen_busy();
    test_tx_failure_and_no_key();
    test_broadcast();
    test_limits();
    test_two_devices();
    test_drift();
    test_phase();
    test_drift_reset();
    test_regression_0221();
    test_anchor_error();
    test_anchor_error_beyond_guard();
    test_drop_jobs();
    test_pairing_flag();
    test_counter_limit();
    test_ra_pair();
    test_take_seq_counter();
    test_quiet_for();
    test_flash_waits_for_idle();
    test_hold();
    test_counter_reservation_under_traffic();
    test_update_windows_under_traffic();
    test_seq_start();
    test_seq_restart();
    test_seq_skip_history();
    test_seq_retry();
    test_seq_history_keeps();
    test_seq_unconfirmed();
    test_seq_many_devices();
    test_anchor_index();
    test_airtime_cost_bound();
    test_airtime_admission();
    test_airtime_pair();
    test_airtime_expiry();
    test_airtime_ceiling();
    test_wide_retry();
    test_first_frame_cca();
    test_deferral();
    test_toff_refusal();
    test_listen_verdicts();
#if RADIO_PSA
    test_toff();
    test_toff_clock_runs();
    test_ton_cap();
#endif
    test_fp_when_queued();
#if RADIO_FP_COALESCE
    test_fp_follow();
    test_fp_fallback();
    test_fp_reseal();
    test_fp_toff();
#if RADIO_PSA
    test_fp_dialogue();
#endif
    test_fp_late();
    test_fp_chain_and_pairing();
#endif
    return TEST_REPORT(TEST_NAME);
}
