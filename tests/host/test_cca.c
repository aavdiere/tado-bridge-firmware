/* Host tests for the listen's verdict from RSSI samples, src/cca.c (stage
 * S4, #78, #83; docs/polite-access-plan.md G1, G6). The channel is a model
 * of the CC110L's RSSI register: every T2 = 59.7 us it takes the mean power
 * of the last 59.7 us (TI DN505 SWRA114D Equation 8 with our registers;
 * cc110l.txt:2123-2127), and a read returns the last update. The carrier
 * of the CCA interval test of EN 300 220-2 V3.3.1 5.6.2.4.1 (Table 60,
 * Figure 17): on, then off for T every 10 T or more, T from 120 us; here
 * the plan's case, on 1.2 ms in every 1.32 ms (G1). */
#include "cca.h"

#include "pair.h"
#include "psa.h"

#include "test.h"

#include <math.h>
#include <stdint.h>

#define T2_US     59.7
#define ON_DBM    (-60.0)
#define OFF_DBM   (-100.0)
#define THR_DBM   PSA_CCA_BUSY_DBM
#define LISTEN_US 3968u /* src/csl.h CSL_LBT_LISTEN_US */

static uint32_t rnd_state = 0x13579bdfu;

static uint32_t rnd(void) {
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 17;
    rnd_state ^= rnd_state << 5;
    return rnd_state;
}

/* The carrier: on except for off_us at the end of every period_us, shifted
 * by phase_us. period_us 0: always off_dbm. */
struct carrier {
    double period_us, off_us, phase_us, on_dbm, off_dbm;
};

static double level_at(const struct carrier *c, double t) {
    if (c->period_us <= 0.0) {
        return c->off_dbm;
    }
    double x = fmod(t + c->phase_us, c->period_us);
    if (x < 0.0) {
        x += c->period_us;
    }
    return x >= c->period_us - c->off_us ? c->off_dbm : c->on_dbm;
}

/* The register at t: the mean power over the T2 window that ended at the
 * last update at or before t, in dBm, as the chip's raw byte. */
static uint8_t reg_at(const struct carrier *c, double t) {
    double upd = floor(t / T2_US) * T2_US;
    double mw  = 0.0;
    for (int k = 0; k < 60; k++) {
        double s = upd - T2_US + (k + 0.5) * T2_US / 60.0;
        mw += pow(10.0, level_at(c, s) / 10.0) / 60.0;
    }
    double dbm = 10.0 * log10(mw);
    long   raw = lround((dbm + 74.0) * 2.0); /* cc110l.txt:2130-2144, offset 74 dB */
    if (raw > 127) {
        raw = 127;
    }
    if (raw < -128) {
        raw = -128;
    }
    return (uint8_t)(int8_t)raw;
}

/* A listen from t0 for len_us, a sample every gap_min..gap_max us (a read
 * takes some of it). The verdict at its end. */
static enum cca_verdict
listen(const struct carrier *c, uint32_t t0, uint32_t len_us, uint32_t gap_min, uint32_t gap_max) {
    struct cca k;
    cca_begin(&k, t0, THR_DBM);
    uint32_t t = t0;
    for (;;) {
        uint8_t raw = reg_at(c, (double)t);
        cca_sample(&k, t, true, cca_rssi_x2(raw));
        if (t - t0 >= len_us) {
            break;
        }
        uint32_t step = gap_min + (gap_max > gap_min ? rnd() % (gap_max - gap_min + 1u) : 0u);
        t += step;
        if (t - t0 > len_us) {
            t = t0 + len_us;
        }
    }
    return cca_verdict(&k, t);
}

/* The plan's case (G1): on 1.2 ms of every 1.32 ms; the listen is busy
 * whatever the phase, for the coordinator's listen (samples 40-50 us
 * apart, src/radio_csl.c LBT_SAMPLE_US plus a read) and for the listen
 * before the Enhanced ACK (240 us, samples 5-8 us apart,
 * src/cc110l.c ack_listen_from_isr()). */
static void test_pulsed_carrier(void) {
    struct carrier c = {.period_us = 1320.0, .off_us = 120.0, .on_dbm = ON_DBM, .off_dbm = OFF_DBM};
    unsigned       busy = 0, n = 0;
    for (unsigned ph = 0; ph < 1320; ph += 3) {
        c.phase_us = ph;
        n++;
        busy += listen(&c, 100000u, LISTEN_US, 40u, 50u) == CCA_BUSY_RSSI;
    }
    CHECK_EQ(busy, n);
    busy = n = 0;
    for (unsigned ph = 0; ph < 1320; ph++) {
        c.phase_us = ph;
        n++;
        busy += listen(&c, 100250u, 240u, 5u, 8u) == CCA_BUSY_RSSI;
    }
    CHECK_EQ(busy, n);
    /* The test's longer off times (T from 120 us up, every 10 T): busy at
     * every phase while T is short enough for the ACK's 240 us listen to
     * see an update of the carrier (T <= 120 us; a longer T fits a whole
     * 240 us listen into the off time only from T = 240 + 2 x 59.7 us,
     * and the coordinator's 3.968 ms listen still sees it). */
    for (double t = 120.0; t <= 360.0; t += 20.0) {
        c.period_us = 10.0 * t;
        c.off_us    = t;
        busy = n = 0;
        for (unsigned ph = 0; ph < (unsigned)c.period_us; ph += 7) {
            c.phase_us = ph;
            n++;
            busy += listen(&c, 100000u, LISTEN_US, 40u, 50u) == CCA_BUSY_RSSI;
        }
        CHECK_EQ(busy, n);
    }
}

/* A quiet channel is clear; just under the threshold is clear, at it busy. */
static void test_levels(void) {
    struct carrier q = {.period_us = 0.0, .off_dbm = OFF_DBM};
    CHECK_EQ(listen(&q, 5000u, LISTEN_US, 40u, 50u), CCA_CLEAR);
    CHECK_EQ(listen(&q, 5250u, 240u, 5u, 8u), CCA_CLEAR);
    q.off_dbm = THR_DBM - 0.5;
    CHECK_EQ(listen(&q, 5000u, LISTEN_US, 40u, 50u), CCA_CLEAR);
    q.off_dbm = THR_DBM;
    CHECK_EQ(listen(&q, 5000u, LISTEN_US, 40u, 50u), CCA_BUSY_RSSI);
    /* The 1 % mode's -85 dBm and the PSA mode's -88 dBm (G2, #84). */
    CHECK_EQ(PSA_CCA_BUSY_DBM, RADIO_PSA ? -88 : -85);
}

/* Gaps, failed reads, no sample, a late verdict. */
static void test_gaps(void) {
    struct carrier q = {.period_us = 0.0, .off_dbm = OFF_DBM};
    CHECK_EQ(listen(&q, 7000u, LISTEN_US, CCA_GAP_MAX_US, CCA_GAP_MAX_US), CCA_CLEAR);
    CHECK_EQ(listen(&q, 7000u, LISTEN_US, CCA_GAP_MAX_US + 1u, CCA_GAP_MAX_US + 1u), CCA_BUSY_GAP);
    /* The old listen: a sample at the start, one in between, one at the
     * end. The pulsed carrier can fall between them; now it is a gap. */
    struct cca k;
    cca_begin(&k, 0u, THR_DBM);
    cca_sample(&k, 0u, true, 2 * -100);
    cca_sample(&k, 2000u, true, 2 * -100);
    cca_sample(&k, LISTEN_US, true, 2 * -100);
    CHECK_EQ(cca_verdict(&k, LISTEN_US), CCA_BUSY_GAP);
    /* The first sample too late after the start. */
    cca_begin(&k, 0u, THR_DBM);
    cca_sample(&k, CCA_GAP_MAX_US + 1u, true, 2 * -100);
    CHECK_EQ(cca_verdict(&k, CCA_GAP_MAX_US + 1u), CCA_BUSY_GAP);
    /* No sample at all. */
    cca_begin(&k, 0u, THR_DBM);
    CHECK_EQ(cca_verdict(&k, 10u), CCA_BUSY_GAP);
    /* The verdict too late after the last sample. */
    cca_begin(&k, 0u, THR_DBM);
    cca_sample(&k, 10u, true, 2 * -100);
    cca_sample(&k, 100u, true, 2 * -100);
    CHECK_EQ(cca_verdict(&k, 100u + CCA_GAP_MAX_US), CCA_CLEAR);
    CHECK_EQ(cca_verdict(&k, 101u + CCA_GAP_MAX_US), CCA_BUSY_GAP);
    /* A failed read wins over everything. */
    cca_sample(&k, 120u, false, 0);
    CHECK_EQ(cca_verdict(&k, 200u), CCA_BUSY_READ);
    /* Across the 32-bit clock wrap. */
    cca_begin(&k, UINT32_MAX - 30u, THR_DBM);
    cca_sample(&k, UINT32_MAX - 5u, true, 2 * -100);
    cca_sample(&k, 40u, true, 2 * -100);
    cca_sample(&k, 120u, true, 2 * -100);
    CHECK_EQ(cca_verdict(&k, 128u), CCA_BUSY_SHORT); /* 159 us */
    CHECK_EQ(cca_verdict(&k, 129u), CCA_CLEAR);
    CHECK_EQ(k.max_x2, 2 * -100);
    /* The RSSI conversion (cc110l.txt:2130-2144). */
    CHECK_EQ(cca_rssi_x2(0x00), -148);
    CHECK_EQ(cca_rssi_x2(0x80), -128 - 148);
    CHECK_EQ(cca_rssi_x2(0xCC), -52 - 148);
}

/* The minimum CCA interval (CCA_MIN_US, 160 us): a quiet listen with no
 * gap is busy until 160 us after its start, clear from then on. */
static void test_min_listen(void) {
    struct cca k;
    cca_begin(&k, 1000u, THR_DBM);
    for (uint32_t t = 1000u; t < 1000u + CCA_MIN_US; t += 40u) { /* up to 1120 */
        cca_sample(&k, t, true, 2 * -100);
    }
    CHECK_EQ(cca_verdict(&k, 1000u + CCA_MIN_US - 1u), CCA_BUSY_SHORT);
    CHECK_EQ(cca_verdict(&k, 1000u + CCA_MIN_US), CCA_CLEAR);
    /* A gap still wins over a short listen: no sample at all. */
    cca_begin(&k, 0u, THR_DBM);
    CHECK_EQ(cca_verdict(&k, 0u), CCA_BUSY_GAP);
    /* Every planned listen is longer (src/csl.h, src/cc110l.c, src/pair.h). */
    CHECK(LISTEN_US >= 10u * CCA_MIN_US);
    CHECK(PAIR_BEACON_TX_AT_US - PAIR_BEACON_CCA_SETTLE_US >= 10u * CCA_MIN_US);
}

/* The coordinator's listen as src/radio_csl.c runs it: csl_port_listen_begin()
 * (the first sample), lbt_listen_spin() for the hint csl_step() returned
 * (a sample every LBT_SAMPLE_US 40 us plus a read of about 8 us), then
 * csl_port_listen_busy() (one more sample, the verdict) about step_us later.
 * late_us: how late csl_step() reached ST_WAIT after the listen's planned
 * start; the hint is the time left to the train's start, 0 when reached at
 * or after it (fw-reviewer M1 on d4da8be). */
static enum cca_verdict coordinator_listen(uint32_t late_us, uint32_t step_us) {
    const uint32_t t0   = 50000u;
    uint32_t       t    = t0 + late_us;
    uint32_t       hint = late_us >= LISTEN_US ? 0u : LISTEN_US - late_us;
    struct cca     k;
    cca_begin(&k, t, THR_DBM);
    cca_sample(&k, t, true, 2 * -100);
    uint32_t end = t + hint;
    while (hint != 0u && t < end) {
        uint32_t left = end - t;
        t += left < 40u ? left : 40u;
        t += 8u;
        cca_sample(&k, t, true, 2 * -100);
    }
    t += step_us;
    cca_sample(&k, t, true, 2 * -100);
    return cca_verdict(&k, t);
}

static void test_coordinator_late(void) {
    /* On time, and late by up to 3.8 ms: clear on a quiet channel. */
    for (uint32_t late = 0; late + CCA_MIN_US <= LISTEN_US; late += 7u) {
        CHECK_EQ(coordinator_listen(late, 20u), CCA_CLEAR);
    }
    /* Reached at or after the train's start (hint 0): the verdict comes in
     * the next csl_step(), tens of microseconds after the first sample. */
    CHECK_EQ(coordinator_listen(LISTEN_US, 20u), CCA_BUSY_SHORT);
    CHECK_EQ(coordinator_listen(LISTEN_US + 5000u, 60u), CCA_BUSY_SHORT);
    /* Late so that less than 160 us are left: busy, whatever the hint. */
    for (uint32_t left = 1u; left + 30u < CCA_MIN_US; left++) {
        CHECK_EQ(coordinator_listen(LISTEN_US - left, 20u), CCA_BUSY_SHORT);
    }
}

/* The PSA build's beacon spin (src/radio_pair.c beacon_answer()), entered
 * entry_us after the request's end: from PAIR_BEACON_CCA_SETTLE_US a sample
 * every PAIR_BEACON_SAMPLE_US plus a read of about 8 us, up to
 * PAIR_BEACON_TX_AT_US, then the last sample and the verdict. *verdict_el:
 * when the verdict came, from the request's end. Returns the verdict, or
 * CCA_BUSY_GAP for "no listen" (!cca_on). */
static enum cca_verdict beacon_listen(uint32_t entry_us, uint32_t *verdict_el) {
    struct cca k;
    bool       on = false;
    uint32_t   el = entry_us;
    while (el < PAIR_BEACON_TX_AT_US) {
        uint32_t left = PAIR_BEACON_TX_AT_US - el;
        if (el >= PAIR_BEACON_CCA_SETTLE_US) {
            el += 8u; /* the stable read */
            if (!on) {
                cca_begin(&k, el, THR_DBM);
                on = true;
            }
            cca_sample(&k, el, true, 2 * -100);
        }
        el += left > PAIR_BEACON_SAMPLE_US ? PAIR_BEACON_SAMPLE_US : left;
    }
    el += 8u;
    *verdict_el = el;
    if (!on) {
        return CCA_BUSY_GAP;
    }
    cca_sample(&k, el, true, 2 * -100);
    return cca_verdict(&k, el);
}

static void test_beacon_late(void) {
    uint32_t clear_n = 0, short_n = 0;
    for (uint32_t entry = 0; entry < PAIR_BEACON_TX_AT_US + 200u; entry++) {
        uint32_t         at = 0;
        enum cca_verdict v  = beacon_listen(entry, &at);
        if (v == CCA_CLEAR) {
            clear_n++;
            /* The beacon's timing is unchanged: the verdict at its moment,
             * the preamble about 0.15 ms + 75 us later inside 2.4-7.4 ms. */
            CHECK(at >= PAIR_BEACON_TX_AT_US && at <= PAIR_BEACON_TX_AT_US + 60u);
            CHECK(at + 150u + 75u >= PAIR_BEACON_START_MIN_US);
            CHECK(at + 150u + 75u <= PAIR_BEACON_START_MAX_US);
            CHECK(entry + CCA_MIN_US <= PAIR_BEACON_TX_AT_US + 60u);
        } else {
            /* Entered late (fw-reviewer M1 on d4da8be): less than 160 us
             * of listen left before the beacon's moment, so busy, no beacon;
             * never a beacon later than its moment to make up the listen. */
            CHECK(entry + CCA_MIN_US > PAIR_BEACON_TX_AT_US);
            short_n += v == CCA_BUSY_SHORT;
        }
    }
    CHECK(clear_n >= PAIR_BEACON_TX_AT_US - CCA_MIN_US);
    CHECK(short_n > 0u);
    /* On time: about 3.2 ms of the channel seen. */
    uint32_t at = 0;
    CHECK_EQ(beacon_listen(0u, &at), CCA_CLEAR);
    /* Entered 100 us before the moment: one or two samples, busy. */
    CHECK_EQ(beacon_listen(PAIR_BEACON_TX_AT_US - 100u, &at), CCA_BUSY_SHORT);
}

int main(void) {
    test_pulsed_carrier();
    test_levels();
    test_gaps();
    test_min_listen();
    test_coordinator_late();
    test_beacon_late();
    return TEST_REPORT(TEST_NAME);
}
