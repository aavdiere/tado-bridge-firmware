/* Host tests for the listen's verdict from RSSI samples, src/cca.c (stage
 * S4, #78, #83; docs/polite-access-plan.md G1, G6). The channel is a model
 * of the CC110L's RSSI register: every T2 = 59.7 us it takes the mean power
 * of the last 59.7 us (TI DN505 SWRA114D Equation 8 with our registers;
 * cc110l.txt:2123-2127), and a read returns the last update. The carrier
 * of the CCA interval test of EN 300 220-2 V3.3.1 5.6.2.4.1 (Table 60,
 * Figure 17): on, then off for T every 10 T or more, T from 120 us; here
 * the plan's case, on 1.2 ms in every 1.32 ms (G1). */
#include "cca.h"

#include "psa.h"

#include "test.h"

#include <math.h>
#include <stdint.h>

#define T2_US      59.7
#define ON_DBM     (-60.0)
#define OFF_DBM    (-100.0)
#define THR_DBM    PSA_CCA_BUSY_DBM
#define LISTEN_US  3968u /* src/csl.h CSL_LBT_LISTEN_US */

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
    struct carrier c    = {.period_us = 1320.0, .off_us = 120.0, .on_dbm = ON_DBM, .off_dbm = OFF_DBM};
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
    CHECK_EQ(cca_verdict(&k, 10u + CCA_GAP_MAX_US), CCA_CLEAR);
    CHECK_EQ(cca_verdict(&k, 11u + CCA_GAP_MAX_US), CCA_BUSY_GAP);
    /* A failed read wins over everything. */
    cca_sample(&k, 20u, false, 0);
    CHECK_EQ(cca_verdict(&k, 20u), CCA_BUSY_READ);
    /* Across the 32-bit clock wrap. */
    cca_begin(&k, UINT32_MAX - 30u, THR_DBM);
    cca_sample(&k, UINT32_MAX - 5u, true, 2 * -100);
    cca_sample(&k, 40u, true, 2 * -100);
    CHECK_EQ(cca_verdict(&k, 60u), CCA_CLEAR);
    CHECK_EQ(k.max_x2, 2 * -100);
    /* The RSSI conversion (cc110l.txt:2130-2144). */
    CHECK_EQ(cca_rssi_x2(0x00), -148);
    CHECK_EQ(cca_rssi_x2(0x80), -128 - 148);
    CHECK_EQ(cca_rssi_x2(0xCC), -52 - 148);
}

int main(void) {
    test_pulsed_carrier();
    test_levels();
    test_gaps();
    return TEST_REPORT(TEST_NAME);
}
