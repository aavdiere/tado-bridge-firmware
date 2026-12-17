#ifndef CSL_STEER_H
#define CSL_STEER_H

/* Wake train phase (#91, docs/radio-runtime.md "Wake train phase (#91)"):
 * where the device's sample falls between our wake-up frames, and the
 * per-device clock drift that predicts the sample.
 *
 * Bench finding [V] (2026-12-16, runs run-1215, run-1216b-psa,
 * run-1216c-psa; offline SDR and RTT; 1421 first attempts on a short
 * train, 78 misses): a first attempt misses when the device's sample (the
 * firmware's convention: the Enhanced ACK's end less 320 us x its CSL
 * phase) lands 1250-1950 us after a wake-up frame's preamble start, 48 of
 * 107 (45 %), and 23 of 1257 (1.8 %) elsewhere; both valves, both access
 * modes. The rest of the step is safe. So the train is placed with the
 * predicted sample CSL_STEER_TARGET_US after a frame's preamble start, the
 * middle of the safe arc (1950 us to 1250 us + one step), about 1.6 ms
 * from either edge of the dead zone.
 *
 * Steering: the train starts earlier by a shift in [0, CSL_STEER_STEP_US),
 * so that (predicted sample - start) modulo the step is
 * CSL_STEER_PHASE_US; its end does not move. So the train still covers
 * the whole guard each side of the anchor's sample (src/csl_guard.h,
 * unchanged), and is at most one wake-up frame longer.
 *
 * Retry phase (#91 bench run of cdc1548, run-1216d-psa): the wide retry
 * after a miss aims at CSL_STEER_RETRY_TARGET_US instead, 1108 us after
 * the first attempt's target modulo the step, so that a first attempt
 * that missed because its sample fell in the dead zone does not put the
 * retry there too. Let e be the prediction's error (the device's sample
 * less the prediction). Modulo the step:
 *   first attempt in the zone:  e in [1250 - 3600, 1950 - 3600]
 *                                  = [1708, 2408] (mod 4058)
 *   retry in the zone:          e in [1250 - 650, 1950 - 650] = [600, 1300]
 * Disjoint, 408 us apart (1708 - 1300), and the retry's set is 600 us from
 * e = 0. Between the two attempts e changes little in the device's own
 * time: the retry is 2-3 s later on the same anchor, so by the drift not
 * yet predicted over that time (under 90 us without an estimate, 30 ppm x
 * 3 s) and the step's error between the two samples' places in their
 * trains (5.5 us a frame, about 12 frames: 66 us), with the start's jitter
 * at most about 0.25 ms of the 408. So a zone hit cannot repeat, whatever
 * the anchor's age and whether or not the device has an estimate. (On the
 * bench's convention, the ACK's end less 320 us x its phase, each attempt
 * adds its own part of a phase unit, 0-320 us; the zone was measured in
 * that convention, so it holds that blur already.)
 * Measured [V] (run-1216d-psa, rf-bench placement, same convention):
 * delivered first attempts at 3274-3846 us (5-95 %), e -326 to +246 us;
 * the 17 misses at normal phase at 2900-4030 us, e -700 to +430 us. All of
 * them put the retry clear of the zone: 3274-3846 + 1108 = 4382-4954, that
 * is 324-896 us; 2900-4030 + 1108 = 4008-5138, that is 4008-4057 and
 * 0-1080 us, under 1250. The 2.0 ms shift first considered (half a step)
 * does not do: 3600 + 2029 - 4058 = 1571 us, in the zone, so the retry
 * would miss whenever the first attempt's prediction was right. A target
 * t below the zone keeps t - 242 us between the two sets and 1250 - t
 * from e = 0: 650 us takes 408 and 600, more room for e's late tail (to
 * +430 us measured, plus an old anchor's estimate error, 1 ppm x 600 s)
 * than the even split (746 us: 504 each), with the repeat gap still over
 * the 0.25 ms above. Above the zone (t 1950-2900 us) both margins are
 * 475 us at best, and the misses at e down to -700 us would put the retry
 * in the zone.
 *
 * On-air relation, measured [V] (same runs, 545 trains with an ACK):
 *   - a wake-up frame is 23 bytes on the air (PHY_FRAME_EXTRA_BYTES + 12),
 *     3680.9 us at 160.04 us a byte; the frames of a train follow each
 *     other back to back, each as soon as the last has left the chip
 *     (src/radio_csl.c send_frame()), with a gap of 372-383 us by build
 *     (the task's wake-up, the status polls, the next frame's FIFO write
 *     and strobe): a step of 4053-4063 us (median by build: 81b3f3c
 *     4053.4, c62a2bc 4057.5, cea6704 4061.0, 5032188 4062.9).
 *     CSL_STEER_STEP_US takes 4058 us, so the phase is off by at most
 *     5.5 us per frame: about 60 us at the sample of a fresh short train
 *     (11 frames in), 120 us for a wide retry.
 *   - The device's sample, placed on the air against the first frame's
 *     preamble start, is (sample - start_us) by the firmware's clock less
 *     CSL_STEER_LAG_US: median 563 us, 10-90 % 350-780 us, the same in
 *     every build and both modes. It adds the first frame's start after
 *     start_us (the task's wake-up and the listen's verdict, median about
 *     170 us), the STX to preamble time and the ACK's end stamp after the
 *     end on the air; its spread is mostly the 320 us phase unit of the
 *     two anchors.
 *
 * Drift: the anchor error of each Enhanced ACK (src/csl.h struct
 * csl_anchor_err, the measure of S2-1) over the anchor's age is the
 * device's clock against ours; the bench valves were steady at +11 to
 * +15 ppm and -2 to -9 ppm, which over a 120 s anchor moves the sample by
 * up to 1.8 ms, the whole safe margin. The estimate is an age-weighted
 * average with forgetting: est = sum(err) / sum(age) over the recent
 * errors, each older sum weighing CSL_DRIFT_KEEP_NUM / CSL_DRIFT_KEEP_DEN
 * once more per new error, the weight at most CSL_DRIFT_WEIGHT_MAX_S; an
 * error over an anchor younger than CSL_DRIFT_MIN_AGE_S is not used (the
 * 320 us phase unit is 16 ppm at 20 s), and the estimate stays within
 * CSL_DRIFT_MAX_MPPM, the guard's own drift allowance (src/csl_guard.h
 * CSL_GUARD_PPM). An error beyond CSL_DRIFT_JUMP_PPM is not drift (the
 * device moved its grid): it is left out and the estimate kept (it
 * started the estimate afresh until 2026-12-17), since a moved grid (the
 * device rebooted, paired again, or a stamp went wrong) says nothing
 * about the rate of the device's crystal. The coordinator starts the estimate afresh only when
 * an anchor table entry passes to another device (src/csl.c
 * anchor_put()); a dropped or forgotten anchor and an ACK to a full train
 * keep it (#91, run-1216d-psa: a reset after a full train left a -3.4 ppm
 * valve unpredicted over a 489 s anchor, -1.66 ms, and its next short
 * train and wide retry missed at the zone's edge). Keeping a wrong
 * estimate cannot cost coverage: the train covers the guard each side of
 * the anchor's grid whatever the prediction (csl_steer_window()), the
 * estimate only moves the phase within it. Without an estimate the
 * prediction is the grid, the centre of that guard window.
 *
 * Hardware independent, no state of its own. Tests:
 * tests/host/test_csl_steer.c. */

#include "phy.h"

#include <stdbool.h>
#include <stdint.h>

/* A wake-up frame on the air, rounded down (src/csl.h CSL_WAKE_AIR_US). */
#define CSL_STEER_FRAME_US ((PHY_FRAME_EXTRA_BYTES + 12u) * PHY_BYTE_US)
/* The gap from one frame's end to the next one's preamble, measured [V]. */
#define CSL_STEER_GAP_US  378u
#define CSL_STEER_STEP_US (CSL_STEER_FRAME_US + CSL_STEER_GAP_US)
/* The predicted sample, this long after a frame's preamble start on the
 * air. */
#define CSL_STEER_TARGET_US 3600u
/* (sample - start_us) by our clock, less the sample's place after the
 * first frame's preamble start on the air, measured [V]. */
#define CSL_STEER_LAG_US 560u
/* What the coordinator aims (sample - start_us) modulo the step at. */
#define CSL_STEER_PHASE_US ((CSL_STEER_TARGET_US + CSL_STEER_LAG_US) % CSL_STEER_STEP_US)
/* The wide retry's target and phase (see "Retry phase" above): 1108 us
 * after the first attempt's target, modulo the step. */
#define CSL_STEER_RETRY_TARGET_US 650u
#define CSL_STEER_RETRY_PHASE_US \
    ((CSL_STEER_RETRY_TARGET_US + CSL_STEER_LAG_US) % CSL_STEER_STEP_US)
/* The dead zone, after a frame's preamble start [V]; the retry's margin
 * from it at e = 0, and the gap between the two attempts' zone sets in e
 * (see "Retry phase" above). */
#define CSL_STEER_ZONE_LO_US      1250u
#define CSL_STEER_ZONE_HI_US      1950u
#define CSL_STEER_RETRY_MARGIN_US 600u
#define CSL_STEER_RETRY_GAP_US    400u

_Static_assert(CSL_STEER_STEP_US == 4058u, "the measured step (see above)");
_Static_assert(CSL_STEER_TARGET_US > 1950u && CSL_STEER_TARGET_US < 1250u + CSL_STEER_STEP_US,
               "the target is outside the dead zone of 1250-1950 us");
_Static_assert(CSL_STEER_PHASE_US == 102u, "3600 + 560 us, one step less");
_Static_assert(CSL_STEER_RETRY_PHASE_US == 1210u, "650 + 560 us");
/* The retry's target, below the zone by its margin. */
_Static_assert(CSL_STEER_RETRY_TARGET_US + CSL_STEER_RETRY_MARGIN_US <= CSL_STEER_ZONE_LO_US,
               "the retry's target is clear of the zone");
/* The first attempt's zone hits, moved to the retry (+1108 us, modulo
 * the step: 2358-3058 us), clear of the zone by the gap, both sides. */
#define CSL_STEER_RETRY_D_US \
    ((CSL_STEER_RETRY_TARGET_US + CSL_STEER_STEP_US - CSL_STEER_TARGET_US) % CSL_STEER_STEP_US)
_Static_assert(CSL_STEER_RETRY_D_US == 1108u, "the retry's shift");
_Static_assert(CSL_STEER_ZONE_LO_US + CSL_STEER_RETRY_D_US
                       >= CSL_STEER_ZONE_HI_US + CSL_STEER_RETRY_GAP_US
                   && CSL_STEER_ZONE_HI_US + CSL_STEER_RETRY_D_US + CSL_STEER_RETRY_GAP_US
                          <= CSL_STEER_ZONE_LO_US + CSL_STEER_STEP_US,
               "a zone hit does not repeat on the retry");

/* The shift, in [0, CSL_STEER_STEP_US), by which a train that would start
 * off_us before the predicted sample starts earlier, so that it starts
 * off_us + shift before it, a multiple of the step plus phase_us
 * (CSL_STEER_PHASE_US, or CSL_STEER_RETRY_PHASE_US for a wide retry;
 * under one step). Any off_us (an old anchor's predicted sample can be
 * outside the guard). */
static inline uint32_t csl_steer_shift_us(int32_t off_us, uint32_t phase_us) {
    int32_t m = off_us % (int32_t)CSL_STEER_STEP_US;
    if (m < 0) {
        m += (int32_t)CSL_STEER_STEP_US;
    }
    int32_t d = (int32_t)phase_us - m;
    if (d < 0) {
        d += (int32_t)CSL_STEER_STEP_US;
    }
    return (uint32_t)d;
}

/* A train around a sample whose guard is guard_us, the device predicted
 * drift_us from it (csl_drift_offset_us()): it starts lead_us before the
 * sample and lasts span_us, at most cap_us (UINT32_MAX: no cap), with the
 * predicted sample phase_us (CSL_STEER_PHASE_US, CSL_STEER_RETRY_PHASE_US)
 * after a multiple of the step from its start.
 *   - Uncut: lead = guard + shift, span = guard + lead: the end stays at
 *     the sample plus the guard, the start moves earlier by shift =
 *     csl_steer_shift_us(guard + drift, phase_us) < one step. The whole
 *     guard each side, at most one wake-up frame more.
 *   - Cut (span over cap; a PSA build's Ton, src/csl.h
 *     CSL_PSA_SPAN_MAX_US): span = cap, lead = cap / 2 plus that half's
 *     shift, on the same phase: at least cap / 2 before the sample, and
 *     at least cap / 2 less a step after it. It never starts before the
 *     uncut train: both leads are the first point of the same phase grid
 *     at or after cap / 2 and the guard, and the cut comes only when
 *     guard + lead > cap, so the uncut lead is past cap / 2 already.
 * 32-bit: guard at most CSL_GUARD_MAX_US (500 ms), lead and span under
 * 1.01 s. */
struct csl_steer_window {
    uint32_t lead_us, span_us, shift;
    bool     capped;
};

static inline struct csl_steer_window
csl_steer_window(uint32_t guard_us, int32_t drift_us, uint32_t cap_us, uint32_t phase_us) {
    struct csl_steer_window w;
    w.shift   = csl_steer_shift_us((int32_t)guard_us + drift_us, phase_us);
    w.lead_us = guard_us + w.shift;
    w.span_us = guard_us + w.lead_us;
    w.capped  = false;
    if (w.span_us > cap_us) {
        uint32_t half = cap_us / 2u;
        w.shift       = csl_steer_shift_us((int32_t)half + drift_us, phase_us);
        w.lead_us     = half + w.shift;
        w.span_us     = cap_us;
        w.capped      = true;
    }
    return w;
}

/* --- Drift --------------------------------------------------------------------- */
#define CSL_DRIFT_MIN_AGE_S    20u
#define CSL_DRIFT_JUMP_PPM     100u
#define CSL_DRIFT_MAX_MPPM     30000 /* 30 ppm, in thousandths */
#define CSL_DRIFT_WEIGHT_MAX_S 3600u
#define CSL_DRIFT_KEEP_NUM     3u
#define CSL_DRIFT_KEEP_DEN     4u
/* An age beyond this counts as this (the offset stays in 32 bits). */
#define CSL_DRIFT_AGE_MAX_S 65535u

/* One device's estimate: its clock against ours in thousandths of a ppm
 * (positive: its samples come later than our clock predicts), and the
 * weight behind it in seconds of anchor age (0: no estimate). */
struct csl_drift {
    int16_t  mppm;
    uint16_t weight_s;
};
_Static_assert(CSL_DRIFT_MAX_MPPM <= INT16_MAX, "the estimate fits");
_Static_assert(CSL_DRIFT_WEIGHT_MAX_S <= UINT16_MAX, "the weight fits");

static inline void csl_drift_reset(struct csl_drift *d) {
    d->mppm     = 0;
    d->weight_s = 0;
}

/* What csl_drift_add() made of an error. */
enum csl_drift_use {
    CSL_DRIFT_USED,    /* taken into the estimate */
    CSL_DRIFT_SKIPPED, /* a young anchor, or out of range */
    CSL_DRIFT_MOVED,   /* a jump: the grid moved; the estimate is kept */
};

/* One anchor error: err_us over an anchor age_ms old (struct
 * csl_anchor_err; |err_us| <= CSL_PERIOD_US / 2). An error beyond
 * CSL_DRIFT_JUMP_PPM x age is the device's grid moving, not drift: left
 * out, the estimate kept (see above). 32-bit: |err_us| x 1000 <= 5e8, and
 * each weighted sum below at most 3600 x 1e5. */
static inline enum csl_drift_use
csl_drift_add(struct csl_drift *d, int32_t err_us, uint32_t age_ms) {
    if (age_ms < CSL_DRIFT_MIN_AGE_S * 1000u || err_us < -500000 || err_us > 500000) {
        return CSL_DRIFT_SKIPPED;
    }
    uint32_t age_s = age_ms / 1000u;
    if (age_s > CSL_DRIFT_AGE_MAX_S) {
        age_s = CSL_DRIFT_AGE_MAX_S;
    }
    uint32_t mag = (uint32_t)(err_us < 0 ? -err_us : err_us);
    if (mag > CSL_DRIFT_JUMP_PPM * age_s) {
        return CSL_DRIFT_MOVED;
    }
    /* The error in thousandths of a ppm: |sample| <= CSL_DRIFT_JUMP_PPM x 1000. */
    int32_t  sample = err_us * 1000 / (int32_t)age_s;
    uint32_t w_old  = (uint32_t)d->weight_s * CSL_DRIFT_KEEP_NUM / CSL_DRIFT_KEEP_DEN;
    uint32_t w_new  = age_s < CSL_DRIFT_WEIGHT_MAX_S ? age_s : CSL_DRIFT_WEIGHT_MAX_S;
    int32_t  est = ((int32_t)w_old * d->mppm + (int32_t)w_new * sample) / (int32_t)(w_old + w_new);
    if (est > CSL_DRIFT_MAX_MPPM) {
        est = CSL_DRIFT_MAX_MPPM;
    } else if (est < -CSL_DRIFT_MAX_MPPM) {
        est = -CSL_DRIFT_MAX_MPPM;
    }
    uint32_t w  = w_old + w_new;
    d->mppm     = (int16_t)est;
    d->weight_s = (uint16_t)(w < CSL_DRIFT_WEIGHT_MAX_S ? w : CSL_DRIFT_WEIGHT_MAX_S);
    return CSL_DRIFT_USED;
}

/* An ACK to a full train (two misses on the anchor) is the one case where
 * the device may well have moved its grid, and the full train finds it
 * wherever it is, so nothing bounds its error but half a period. Its error
 * is taken as drift (csl_drift_add()) only if it is within what the guard
 * allows for drift, CSL_DRIFT_MAX_MPPM (30 ppm) of the age, plus two phase
 * units (CSL_UNIT_US 320 us: the error of two anchors is within one);
 * otherwise the grid moved. With csl_drift_add()'s 100 ppm alone, a grid
 * moved at random would pass as drift about 1 time in 17 at 300 s
 * (2 x 30 ms of a period). A delivered train on the anchor bounds the
 * error by its window and keeps the 100 ppm. 32-bit: 30 x 65535 + 640. */
#define CSL_DRIFT_GRID_SLACK_US 640u
static inline bool csl_drift_on_grid(int32_t err_us, uint32_t age_ms) {
    if (err_us < -500000 || err_us > 500000) {
        return false;
    }
    uint32_t age_s = age_ms / 1000u;
    if (age_s > CSL_DRIFT_AGE_MAX_S) {
        age_s = CSL_DRIFT_AGE_MAX_S;
    }
    uint32_t mag = (uint32_t)(err_us < 0 ? -err_us : err_us);
    return mag <= (uint32_t)CSL_DRIFT_MAX_MPPM / 1000u * age_s + CSL_DRIFT_GRID_SLACK_US;
}

/* How far the device's sample is predicted from its anchor's grid after
 * age_us: the estimate times the age in whole seconds (at most 30 us
 * short), at most CSL_DRIFT_AGE_MAX_S of it. 32-bit while age_us fits, as
 * src/csl_guard.h csl_guard_us(). */
static inline int32_t csl_drift_offset_us(const struct csl_drift *d, uint64_t age_us) {
    uint64_t s = age_us <= UINT32_MAX ? (uint64_t)((uint32_t)age_us / 1000000u) : age_us / 1000000u;
    int32_t  age_s = s > CSL_DRIFT_AGE_MAX_S ? (int32_t)CSL_DRIFT_AGE_MAX_S : (int32_t)s;
    return (int32_t)d->mppm * age_s / 1000;
}

#endif
