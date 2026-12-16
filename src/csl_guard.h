#ifndef CSL_GUARD_H
#define CSL_GUARD_H

/* The guard of a short wake train (S3-1, #72; docs/polite-access-plan.md
 * C1): how long before and after the predicted sample of a device the train
 * runs, so that the device's real sample falls inside it.
 *
 *   guard = max(CSL_GUARD_FLOOR_US, 1.5 x the 99.9th-percentile anchor
 *           error) + CSL_GUARD_PPM x the anchor's age
 *
 * and CSL_WIDE_GUARD_FACTOR times that for the retry on the anchor after one
 * missed ACK (row 46), at most CSL_GUARD_MAX_US.
 *
 * The anchor error is the S2-1 measure (src/anchor_err.h, #68): per ACK,
 * |error| less 30 ppm of the anchor's age, the part that the drift term does
 * not cover (`base` in the minute line). Measured [V] on the bench, 2 valves,
 * 2026-12-15/16 (4.6 h, builds c62a2bc and e1a947a, 245 errors, anchors up to
 * 604 s old): the errors grow with the age at a steady rate per device (one
 * valve +11 to +15 ppm, the other -2 to -9 ppm against our clock), and once
 * 30 ppm of the age is taken off no error is above +236 us (phase unit
 * 320 us, CSL_UNIT_US). 1.5 x 236 us = 354 us is under the floor.
 *
 * The floor is 40 ms (freedo cc1101_bridge.ino:176-199; the stock train is
 * 79.4 ms around the sample, freedo docs/PROTOCOL.md:2006). A 10 ms floor
 * (fa9331f, #72) was dropped after its bench run of 2026-12-16: one valve
 * missed far more first attempts, although by the anchor error of the ACK
 * that followed its sample was well inside the train. The anchor error
 * measures how steady the grid a device reports in its Enhanced ACK is, not
 * when the device really listens, so it cannot set the floor on its own.
 * docs/radio-runtime.md "Short-train guard".
 *
 * Hardware independent, no state. Tests: tests/host/test_csl_guard.c. */

#include <stdbool.h>
#include <stdint.h>

#define CSL_GUARD_FLOOR_US     40000u  /* the formula's minimum (C1); see above */
#define CSL_ANCHOR_ERR_P999_US 236u    /* measured, see above */
#define CSL_GUARD_PPM          30u     /* clock error allowed per second of age */
#define CSL_GUARD_MAX_US       500000u /* half a period (csl.h CSL_PERIOD_US) */
/* A retry on the anchor (docs/open-questions.md row 46): after one missed
 * ACK in a row the next attempt goes on the anchor again with twice the
 * guard; after two, on the full train (csl.c anchor_for()). */
#define CSL_WIDE_GUARD_FACTOR 2u

/* The base guard for a 99.9th-percentile error of p us: max(floor,
 * 1.5 x p), rounded up. */
#define CSL_GUARD_BASE_US(p) \
    ((3u * (p) + 1u) / 2u > CSL_GUARD_FLOOR_US ? (3u * (p) + 1u) / 2u : CSL_GUARD_FLOOR_US)
/* The train starts this long before the sample (and runs as long after
 * it), plus the drift term. */
#define CSL_SAMPLE_GUARD_US CSL_GUARD_BASE_US(CSL_ANCHOR_ERR_P999_US)

_Static_assert(CSL_SAMPLE_GUARD_US == 40000u, "S3-1: the floor is the base guard");
_Static_assert(CSL_GUARD_MAX_US >= CSL_WIDE_GUARD_FACTOR * CSL_SAMPLE_GUARD_US,
               "a fresh wide guard fits half a period");

/* Half the wake train around a sample whose anchor is age_us old; wide for
 * the retry on the anchor. An age of up to 143 s (UINT32_MAX / 30 us) is
 * worked out in 32 bits, the same result without the library's 64-bit
 * division (fw-reviewer M1 of #65). */
static inline uint32_t csl_guard_us(uint64_t age_us, bool wide) {
    uint64_t drift = age_us <= UINT32_MAX / CSL_GUARD_PPM
                         ? (uint64_t)((uint32_t)age_us * CSL_GUARD_PPM / 1000000u)
                         : age_us * CSL_GUARD_PPM / 1000000u;
    uint64_t guard = (CSL_SAMPLE_GUARD_US + drift) * (wide ? CSL_WIDE_GUARD_FACTOR : 1u);
    return guard > CSL_GUARD_MAX_US ? CSL_GUARD_MAX_US : (uint32_t)guard;
}

#endif
