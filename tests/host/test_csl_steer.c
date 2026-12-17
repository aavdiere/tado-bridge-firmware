/* Host tests for the wake train phase and the drift estimate,
 * src/csl_steer.h (#91). */
#include "csl_steer.h"

#include "csl.h"
#include "csl_guard.h"

#include "test.h"

#include <stdint.h>
#include <stdlib.h>

/* The constants against the bench values (src/csl_steer.h). */
static void test_constants(void) {
    CHECK_EQ(CSL_STEER_FRAME_US, 3680u); /* 23 bytes x 160 us */
    CHECK_EQ(CSL_STEER_STEP_US, 4058u);
    CHECK_EQ(CSL_STEER_PHASE_US, 102u);
    /* The target is 1.6 ms or more from either edge of the dead zone
     * (1250-1950 us after a frame's preamble start). */
    CHECK(CSL_STEER_TARGET_US - 1950u >= 1600u);
    CHECK(1250u + CSL_STEER_STEP_US - CSL_STEER_TARGET_US >= 1600u);
}

/* Every offset of the predicted sample from the unsteered start, over
 * more than a step and negative ones: the shift is under one step, and
 * the steered offset is CSL_STEER_PHASE_US modulo the step, so the sample
 * lands CSL_STEER_TARGET_US after a frame's preamble on the air. */
static void test_shift_every_phase(void) {
    const int32_t step = (int32_t)CSL_STEER_STEP_US;
    unsigned      zero = 0;
    for (int32_t off = -3 * step; off <= 3 * step; off++) {
        uint32_t s = csl_steer_shift_us(off, CSL_STEER_PHASE_US);
        CHECK(s < CSL_STEER_STEP_US);
        int32_t m = (off + (int32_t)s) % step;
        m         = m < 0 ? m + step : m;
        if (m != (int32_t)CSL_STEER_PHASE_US) {
            CHECK_EQ(m, CSL_STEER_PHASE_US);
            return;
        }
        /* On the air: lag less, a frame's preamble start before. */
        int32_t air = ((off + (int32_t)s - (int32_t)CSL_STEER_LAG_US) % step + step) % step;
        if (air != (int32_t)CSL_STEER_TARGET_US) {
            CHECK_EQ(air, CSL_STEER_TARGET_US);
            return;
        }
        zero += s == 0u;
    }
    /* Exactly one offset per step needs no shift. */
    CHECK_EQ(zero, 6u);
    /* The guard's offsets: fresh, wide, old, the cap, past it. */
    const int32_t offs[] = {40000, 80000, 58000, 116000, 500000, 477000, 499999, 1966050, -1966050};
    for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i++) {
        uint32_t s = csl_steer_shift_us(offs[i], CSL_STEER_PHASE_US);
        CHECK(s < CSL_STEER_STEP_US);
        int64_t m = ((int64_t)offs[i] + s) % (int64_t)CSL_STEER_STEP_US;
        CHECK_EQ(m < 0 ? m + (int64_t)CSL_STEER_STEP_US : m, CSL_STEER_PHASE_US);
    }
    CHECK_EQ(csl_steer_shift_us(102, CSL_STEER_PHASE_US), 0u);
    CHECK_EQ(csl_steer_shift_us(103, CSL_STEER_PHASE_US), CSL_STEER_STEP_US - 1u);
    CHECK_EQ(csl_steer_shift_us(40000, CSL_STEER_PHASE_US), 40682u - 40000u); /* 10 steps + 102 */
}

/* A train from (sample - guard - shift) to (sample + guard): the whole
 * guard each side, and at most one wake-up frame more than the unsteered
 * one, by its cost (src/csl.h: span / CSL_WAKE_AIR_US + 2 frames) as by
 * frames on the air at the step. */
static void test_coverage(void) {
    for (uint64_t age_s = 0; age_s <= 20000u; age_s += 37u) {
        for (int wide = 0; wide < 2; wide++) {
            uint32_t g = csl_guard_us(age_s * 1000000u, wide != 0);
            for (int32_t drift = -30; drift <= 30; drift += 15) {
                int32_t  d = drift * (int32_t)(age_s < 65535u ? age_s : 65535u);
                uint32_t s = csl_steer_shift_us(
                    (int32_t)g + d, wide ? CSL_STEER_RETRY_PHASE_US : CSL_STEER_PHASE_US);
                uint32_t span  = 2u * g + s;
                uint32_t plain = 2u * g;
                CHECK(span - g >= g); /* before the sample */
                CHECK(s < CSL_STEER_STEP_US);
                /* Frames on the air at the step, rounded up. */
                uint32_t on  = (span + CSL_STEER_STEP_US - 1u) / CSL_STEER_STEP_US;
                uint32_t on0 = (plain + CSL_STEER_STEP_US - 1u) / CSL_STEER_STEP_US;
                CHECK(on <= on0 + 1u);
                /* The coordinator's bound with the shift's worst case
                 * (src/csl.c schedule()): never below the real span. */
                CHECK(2u * g + CSL_STEER_STEP_US - 1u >= span);
            }
        }
    }
}

/* The window, uncut and cut to Ton (a PSA build's CSL_PSA_SPAN_MAX_US),
 * for guards from fresh to the cap, around and across the cut, with
 * drifts up to the largest prediction (30 ppm over 65535 s), on the first
 * attempt's phase and the wide retry's. */
static int32_t mod_step(int64_t x) {
    int64_t m = x % (int64_t)CSL_STEER_STEP_US;
    return (int32_t)(m < 0 ? m + (int64_t)CSL_STEER_STEP_US : m);
}

static void test_window(void) {
    const uint32_t caps[]   = {UINT32_MAX,
                               CSL_PSA_SPAN_MAX_US(MAC_FRAME_MAX),
                               CSL_PSA_SPAN_MAX_US(MAC_WAKE_LEN),
                               CSL_PSA_SPAN_MAX_US(40u)};
    const int32_t  drifts[] = {0, 1, -1, 1800, -1800, 2029, -2029, 4057, 150000, -1966050, 1966050};
    const uint32_t phases[] = {CSL_STEER_PHASE_US, CSL_STEER_RETRY_PHASE_US};
    unsigned       cut = 0, same = 0;
    for (unsigned ph = 0; ph < 2u; ph++) {
        const uint32_t phase = phases[ph];
        for (unsigned c = 0; c < sizeof caps / sizeof caps[0]; c++) {
            uint32_t cap  = caps[c];
            uint32_t half = cap / 2u;
            for (uint32_t guard = CSL_SAMPLE_GUARD_US; guard <= CSL_GUARD_MAX_US;
                 guard +=
                 (cap != UINT32_MAX && guard + 6000u > half && guard < half + 6000u) ? 1u : 997u) {
                for (unsigned k = 0; k < sizeof drifts / sizeof drifts[0]; k++) {
                    int32_t                 dr     = drifts[k];
                    struct csl_steer_window w      = csl_steer_window(guard, dr, cap, phase);
                    uint32_t                su     = csl_steer_shift_us((int32_t)guard + dr, phase);
                    uint32_t                lead_u = guard + su;
                    /* On the phase either way. */
                    if (mod_step((int64_t)w.lead_us + dr) != (int32_t)phase) {
                        CHECK_EQ(mod_step((int64_t)w.lead_us + dr), phase);
                        return;
                    }
                    CHECK(w.capped == (guard + lead_u > cap));
                    if (!w.capped) {
                        /* The guard each side; one step more at most. */
                        CHECK_EQ(w.shift, su);
                        CHECK_EQ(w.lead_us, guard + w.shift);
                        CHECK_EQ(w.span_us - w.lead_us, guard);
                        CHECK(w.shift < CSL_STEER_STEP_US);
                        continue;
                    }
                    cut++;
                    CHECK_EQ(w.span_us, cap);
                    /* Never before the uncut train; the middle less up to a
                     * step; at least half less a step after the sample. */
                    CHECK(w.lead_us <= lead_u);
                    CHECK(w.lead_us >= half && w.lead_us < half + CSL_STEER_STEP_US);
                    CHECK(w.span_us - w.lead_us > half - CSL_STEER_STEP_US);
                    CHECK_EQ(w.shift, w.lead_us - half);
                    same += w.lead_us == lead_u;
                }
            }
        }
    }
    /* Cuts at the edge came up: the cut train starting where the uncut
     * one would (the guard just over half the cap). */
    CHECK(cut > 1000u);
    CHECK(same > 100u);
    printf("test_csl_steer: windows cut %u, of them starting with the uncut one %u\n", cut, same);
}

/* --- Drift --------------------------------------------------------------------- */
/* A device off by ppm (in thousandths) gives the error ppm x age, plus
 * the phase unit's noise: each anchor is placed up to 320 us after the
 * device's sample (its CSL phase is whole 320 us units), so the error of
 * two is within (-320, +320) us. */
static int32_t err_of(int32_t mppm, uint32_t age_s, int32_t noise) {
    return (int32_t)((int64_t)mppm * age_s / 1000) + noise;
}

static int32_t noise(void) {
    return (int32_t)(rand() % 320) - (int32_t)(rand() % 320);
}

/* Converges on +-15 ppm (the bench valves: +11 to +15, -2 to -9) at the
 * bench's ACK cadences, within 1 ppm after a few errors, so that over a
 * 120 s anchor the prediction is within 0.15 ms. */
static void test_drift_converges(void) {
    srand(91);
    const int32_t  ppms[] = {15000, -15000, 12110, -3900, 0, 29000, -29000};
    const uint32_t ages[] = {30u, 60u, 120u, 300u, 600u};
    for (unsigned p = 0; p < sizeof ppms / sizeof ppms[0]; p++) {
        for (unsigned k = 0; k < sizeof ages / sizeof ages[0]; k++) {
            struct csl_drift d;
            csl_drift_reset(&d);
            CHECK_EQ(d.weight_s, 0u);
            for (unsigned i = 0; i < 12; i++) {
                csl_drift_add(&d, err_of(ppms[p], ages[k], noise()), ages[k] * 1000u + 17u);
            }
            CHECK(d.weight_s > 0u);
            int32_t miss = d.mppm - ppms[p];
            /* 320 us of noise over 4 errors' weight: under 1 ppm at 120 s. */
            int32_t tol = ages[k] >= 120u ? 1000 : ages[k] >= 60u ? 2500 : 5000;
            if (miss > tol || miss < -tol) {
                CHECK_EQ(d.mppm, ppms[p]);
            }
            int32_t off  = csl_drift_offset_us(&d, 120000000u);
            int32_t want = ppms[p] * 120 / 1000;
            CHECK(abs(off - want) <= (ages[k] >= 120u ? 150 : ages[k] >= 60u ? 300 : 600));
        }
    }
    /* Exact errors give the exact estimate, and the offset follows it. */
    struct csl_drift d;
    csl_drift_reset(&d);
    csl_drift_add(&d, 1800, 120000u); /* 15 ppm */
    CHECK_EQ(d.mppm, 15000);
    CHECK_EQ(d.weight_s, 120u);
    CHECK_EQ(csl_drift_offset_us(&d, 120000000u), 1800);
    CHECK_EQ(csl_drift_offset_us(&d, 120999999u), 1800); /* whole seconds */
    CHECK_EQ(csl_drift_offset_us(&d, 0u), 0);
    csl_drift_add(&d, -1800, 120000u); /* -15 ppm: weights 90 and 120 */
    CHECK_EQ(d.mppm, (90 * 15000 - 120 * 15000) / 210);
    CHECK_EQ(d.weight_s, 210u);
    /* An age-weighted average: a long anchor outweighs a short one. */
    csl_drift_reset(&d);
    csl_drift_add(&d, 6000, 600000u); /* 10 ppm over 600 s */
    csl_drift_add(&d, 0, 20000u);     /* 0 ppm over 20 s */
    CHECK_EQ(d.mppm, 450 * 10000 / 470);
    /* Follows a change: each error keeps 3/4 of the weight before it, so
     * after 8 errors at the new value it is within 2.5 ppm of it, after 20
     * within 0.1 ppm. */
    csl_drift_reset(&d);
    for (unsigned i = 0; i < 8; i++) {
        csl_drift_add(&d, 1200, 120000u); /* 10 ppm */
    }
    CHECK_EQ(d.mppm, 10000);
    for (unsigned i = 0; i < 8; i++) {
        csl_drift_add(&d, -1200, 120000u);
    }
    CHECK(d.mppm < -7500 && d.mppm > -10000);
    for (unsigned i = 0; i < 12; i++) {
        csl_drift_add(&d, -1200, 120000u);
    }
    CHECK(d.mppm < -9900);
}

/* Errors over young anchors are not used; the estimate and its weight
 * stay within their bounds; an error beyond 100 ppm is a moved grid, left
 * out with the estimate kept (#91). */
static void test_drift_bounds(void) {
    struct csl_drift d;
    csl_drift_reset(&d);
    CHECK_EQ(csl_drift_add(&d, 300, 19999u), CSL_DRIFT_SKIPPED); /* 15 ppm, but 20 s not reached */
    CHECK_EQ(d.weight_s, 0u);
    CHECK_EQ(d.mppm, 0);
    CHECK_EQ(csl_drift_add(&d, 300, 20000u), CSL_DRIFT_USED);
    CHECK_EQ(d.weight_s, 20u);
    CHECK_EQ(d.mppm, 15000);
    /* Clamped at +-30 ppm. */
    csl_drift_reset(&d);
    csl_drift_add(&d, 8000, 100000u); /* 80 ppm: drift, but over the guard's */
    CHECK_EQ(d.mppm, CSL_DRIFT_MAX_MPPM);
    csl_drift_reset(&d);
    csl_drift_add(&d, -9999, 100000u);
    CHECK_EQ(d.mppm, -CSL_DRIFT_MAX_MPPM);
    /* A jump (the device moved its grid): left out, the estimate and its
     * weight kept, either sign, at any age. */
    csl_drift_reset(&d);
    csl_drift_add(&d, 1200, 120000u);
    CHECK(d.weight_s != 0u);
    struct csl_drift before = d;
    CHECK_EQ(csl_drift_add(&d, 12001, 120000u), CSL_DRIFT_MOVED); /* 100.008 ppm */
    CHECK(d.mppm == before.mppm && d.weight_s == before.weight_s);
    CHECK_EQ(csl_drift_add(&d, -12001, 120000u), CSL_DRIFT_MOVED);
    CHECK_EQ(csl_drift_add(&d, 499999, 3600000u), CSL_DRIFT_MOVED);
    CHECK(d.mppm == before.mppm && d.weight_s == before.weight_s);
    /* With none before, none after. */
    csl_drift_reset(&d);
    CHECK_EQ(csl_drift_add(&d, -250000, 489000u), CSL_DRIFT_MOVED);
    CHECK_EQ(d.weight_s, 0u);
    csl_drift_add(&d, 1200, 120000u);
    CHECK_EQ(csl_drift_add(&d, 12000, 120000u), CSL_DRIFT_USED); /* 100 ppm: still drift, clamped */
    CHECK_EQ(d.mppm, (90 * 10000 + 120 * 100000) / 210 > 30000 ? 30000 : 0);
    /* Out-of-range errors are ignored. */
    struct csl_drift e = d;
    CHECK_EQ(csl_drift_add(&d, 500001, 600000000u), CSL_DRIFT_SKIPPED);
    CHECK_EQ(csl_drift_add(&d, -500001, 600000000u), CSL_DRIFT_SKIPPED);
    CHECK(d.mppm == e.mppm && d.weight_s == e.weight_s);
    /* The weight stops at an hour; the extremes stay in 32 bits. */
    csl_drift_reset(&d);
    for (unsigned i = 0; i < 50; i++) {
        csl_drift_add(&d, i & 1u ? 500000 : -500000, UINT32_MAX);
        CHECK(d.weight_s <= CSL_DRIFT_WEIGHT_MAX_S);
        CHECK(d.mppm >= -CSL_DRIFT_MAX_MPPM && d.mppm <= CSL_DRIFT_MAX_MPPM);
    }
    csl_drift_reset(&d);
    csl_drift_add(&d, 500000, 50000000u); /* 10 ppm over 50 000 s */
    CHECK_EQ(d.mppm, 10000);
    CHECK_EQ(d.weight_s, CSL_DRIFT_WEIGHT_MAX_S);
    /* The offset: 30 ppm at most over 65535 s, any age. */
    d.mppm = CSL_DRIFT_MAX_MPPM;
    CHECK_EQ(csl_drift_offset_us(&d, 65535000000ull), 1966050);
    CHECK_EQ(csl_drift_offset_us(&d, UINT64_MAX), 1966050);
    CHECK_EQ(csl_drift_offset_us(&d, 4294967295ull), 30 * 4294);
    CHECK_EQ(csl_drift_offset_us(&d, 4294967296ull), 30 * 4294);
    d.mppm = -CSL_DRIFT_MAX_MPPM;
    CHECK_EQ(csl_drift_offset_us(&d, UINT64_MAX), -1966050);
}

/* The ACK to a full train gives drift only within 30 ppm of the age plus
 * two phase units (csl_drift_on_grid()): exactly at the bound, one over,
 * either sign, young and old anchors, the age's cap, out of range. */
static void test_drift_on_grid(void) {
    CHECK(csl_drift_on_grid(0, 0u));
    CHECK(csl_drift_on_grid(640, 0u));
    CHECK(!csl_drift_on_grid(641, 999u));
    CHECK(csl_drift_on_grid(-(30 * 489 + 640), 489000u));
    CHECK(!csl_drift_on_grid(-(30 * 489 + 641), 489999u));
    CHECK(csl_drift_on_grid(30 * 489 + 640, 489000u));
    CHECK(!csl_drift_on_grid(30 * 489 + 641, 489000u));
    /* The 02:13:45 full train of run-1216d-psa: valve B at -3.4 ppm, on
     * its grid after two misses; any anchor age up to an hour. */
    for (uint32_t age_s = 20u; age_s <= 3600u; age_s += 7u) {
        int32_t err = -34 * (int32_t)age_s / 10 + 300; /* plus phase noise */
        CHECK(csl_drift_on_grid(err, age_s * 1000u));
        CHECK(csl_drift_on_grid(-err, age_s * 1000u));
    }
    /* A grid moved by 100 ms is a move at any age up to 3312 s. */
    CHECK(!csl_drift_on_grid(100000, 3311000u));
    CHECK(csl_drift_on_grid(100000, 3312000u));
    /* The age is capped at 65535 s, the bound stays in 32 bits. */
    CHECK(csl_drift_on_grid(500000, UINT32_MAX));
    CHECK(!csl_drift_on_grid(500001, UINT32_MAX));
    CHECK(!csl_drift_on_grid(-500001, UINT32_MAX));
}

/* The wide retry's phase (#91, src/csl_steer.h "Retry phase"): every
 * offset gives CSL_STEER_RETRY_PHASE_US, so CSL_STEER_RETRY_TARGET_US on
 * the air; and over every prediction error e (the device's sample less the
 * prediction, the same for both attempts within a change d of up to
 * 300 us), a first attempt in the dead zone never puts the retry there,
 * the retry clears the zone by 600 us at e = 0, and the misses at normal
 * phase of run-1216d-psa (2900-4030 us) put the retry clear of it. */
static int32_t in_zone_by(int32_t x) {
    int32_t m = mod_step(x);
    return m >= (int32_t)CSL_STEER_ZONE_LO_US && m < (int32_t)CSL_STEER_ZONE_HI_US;
}

/* Distance of x from the dead zone, cyclic (0 inside). */
static int32_t zone_dist(int32_t x) {
    int32_t m = mod_step(x);
    if (m >= (int32_t)CSL_STEER_ZONE_LO_US && m < (int32_t)CSL_STEER_ZONE_HI_US) {
        return 0;
    }
    int32_t below = mod_step((int64_t)CSL_STEER_ZONE_LO_US - m);
    int32_t above = mod_step((int64_t)m - CSL_STEER_ZONE_HI_US);
    return below < above ? below : above;
}

static void test_retry_phase(void) {
    const int32_t step = (int32_t)CSL_STEER_STEP_US;
    CHECK_EQ(CSL_STEER_RETRY_PHASE_US, 1210u);
    CHECK_EQ(mod_step((int64_t)CSL_STEER_RETRY_TARGET_US - CSL_STEER_TARGET_US), 1108);
    for (int32_t off = -2 * step; off <= 2 * step; off++) {
        uint32_t s = csl_steer_shift_us(off, CSL_STEER_RETRY_PHASE_US);
        if (s >= CSL_STEER_STEP_US
            || mod_step((int64_t)off + s) != (int32_t)CSL_STEER_RETRY_PHASE_US
            || mod_step((int64_t)off + s - CSL_STEER_LAG_US)
                   != (int32_t)CSL_STEER_RETRY_TARGET_US) {
            CHECK_EQ(mod_step((int64_t)off + s), CSL_STEER_RETRY_PHASE_US);
            return;
        }
    }
    unsigned first_in = 0, both = 0;
    int32_t  worst = step;
    for (int32_t e = -step; e < step; e++) {
        int32_t x1 = (int32_t)CSL_STEER_TARGET_US + e;
        if (!in_zone_by(x1)) {
            continue;
        }
        first_in++;
        for (int32_t d = -300; d <= 300; d += 50) {
            int32_t x2 = (int32_t)CSL_STEER_RETRY_TARGET_US + e + d;
            both += in_zone_by(x2) != 0;
            int32_t z = zone_dist(x2);
            worst     = z < worst ? z : worst;
        }
    }
    CHECK_EQ(first_in, 2u * (CSL_STEER_ZONE_HI_US - CSL_STEER_ZONE_LO_US));
    CHECK_EQ(both, 0u);
    CHECK(worst >= 100); /* 408 us less the 300 us change */
    /* Over e of -600 to +600 us both attempts are clear of the zone. */
    for (int32_t e = -600; e < 600; e++) {
        CHECK(!in_zone_by((int32_t)CSL_STEER_TARGET_US + e));
        if (in_zone_by((int32_t)CSL_STEER_RETRY_TARGET_US + e)) {
            CHECK_EQ(e, 600);
            return;
        }
    }
    CHECK(in_zone_by((int32_t)CSL_STEER_RETRY_TARGET_US + 600));
    CHECK_EQ(zone_dist((int32_t)CSL_STEER_RETRY_TARGET_US), 600);
    /* The misses at normal phase of run-1216d-psa: the retry clear. */
    for (int32_t x1 = 2900; x1 <= 4030; x1++) {
        CHECK(!in_zone_by(x1 + (int32_t)CSL_STEER_RETRY_TARGET_US - (int32_t)CSL_STEER_TARGET_US));
    }
    /* The 2.0 ms shift (half a step) would put the retry in the zone at
     * e = 0. */
    CHECK(in_zone_by((int32_t)CSL_STEER_TARGET_US + step / 2));
    /* 02:21:53 of run-1216d-psa: -3.4 ppm over 489 s unpredicted (the
     * estimate dropped), -1663 us; the retry 3 s later -10 us more. The
     * first attempt at the zone's edge, the retry on the old phase in it,
     * on the retry phase clear of it. */
    int32_t e1 = -34 * 489 / 10, e2 = -34 * 492 / 10;
    CHECK(in_zone_by((int32_t)CSL_STEER_TARGET_US + e1));
    CHECK(in_zone_by((int32_t)CSL_STEER_TARGET_US + e2));
    CHECK(!in_zone_by((int32_t)CSL_STEER_RETRY_TARGET_US + e2));
    CHECK(zone_dist((int32_t)CSL_STEER_RETRY_TARGET_US + e2) > 1000);
}

int main(void) {
    test_constants();
    test_shift_every_phase();
    test_retry_phase();
    test_drift_on_grid();
    test_coverage();
    test_window();
    test_drift_converges();
    test_drift_bounds();
    return TEST_REPORT("test_csl_steer");
}
