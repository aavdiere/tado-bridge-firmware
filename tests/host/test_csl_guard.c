/* Host tests for the short train's guard, src/csl_guard.h (S3-1, #72). */
#include "csl_guard.h"

#include "test.h"

#include <stdint.h>

/* The formula of the plan (docs/polite-access-plan.md S3-1) with the floor
 * back at 40 ms after the 10 ms bench run (src/csl_guard.h): max(40 ms,
 * 1.5 x the 99.9th-percentile error), rounded up. */
static void test_base(void) {
    CHECK_EQ(CSL_GUARD_BASE_US(0u), 40000u);
    CHECK_EQ(CSL_GUARD_BASE_US(236u), 40000u); /* the bench's error: the floor */
    CHECK_EQ(CSL_GUARD_BASE_US(26666u), 40000u);
    CHECK_EQ(CSL_GUARD_BASE_US(26667u), 40001u); /* 1.5 x 26667 = 40000.5 */
    CHECK_EQ(CSL_GUARD_BASE_US(29066u), 43599u);
    CHECK_EQ(CSL_GUARD_BASE_US(40000u), 60000u);
    CHECK_EQ(CSL_SAMPLE_GUARD_US, 40000u);
}

/* The base plus 30 ppm of the age, doubled for the wide retry, at most half
 * a period. */
static void test_guard(void) {
    CHECK_EQ(csl_guard_us(0u, false), 40000u);
    CHECK_EQ(csl_guard_us(0u, true), 80000u);
    CHECK_EQ(csl_guard_us(1000000u, false), 40030u);
    CHECK_EQ(csl_guard_us(33333u, false), 40000u); /* 0.99999 us of drift: rounded down */
    CHECK_EQ(csl_guard_us(34000u, false), 40001u);
    CHECK_EQ(csl_guard_us(600000000u, false), 58000u);
    CHECK_EQ(csl_guard_us(600000000u, true), 116000u);
    CHECK_EQ(csl_guard_us(3600000000u, false), 148000u);
    CHECK_EQ(csl_guard_us(4500000000ull, false), 175000u);
    CHECK_EQ(csl_guard_us(4500000000ull, true), 350000u);
    /* Half a period at most: 30 ppm of 15 333 s is 460 ms. */
    CHECK_EQ(csl_guard_us(15333000000ull, false), 499990u);
    CHECK_EQ(csl_guard_us(15334000000ull, false), 500000u);
    CHECK_EQ(csl_guard_us(8000000000ull, true), 500000u);
    CHECK_EQ(csl_guard_us(UINT64_MAX / 64u, false), 500000u);
    CHECK_EQ(csl_guard_us(UINT64_MAX / 64u, true), 500000u);
}

/* The 32-bit path (age up to UINT32_MAX / 30 us, 143 s) and the 64-bit one
 * agree across the boundary, and the guard never shrinks with age. */
static void test_paths(void) {
    const uint64_t edge = UINT32_MAX / CSL_GUARD_PPM;
    for (uint64_t age = edge - 2000000u; age <= edge + 2000000u; age += 997u) {
        uint64_t want = CSL_SAMPLE_GUARD_US + age * CSL_GUARD_PPM / 1000000u;
        CHECK_EQ(csl_guard_us(age, false), want);
        CHECK_EQ(csl_guard_us(age, true), 2u * want);
    }
    uint32_t prev = 0, prev_w = 0;
    for (uint64_t age = 0; age < 20000000000ull; age += 7777777u) {
        uint32_t g = csl_guard_us(age, false), w = csl_guard_us(age, true);
        CHECK(g >= prev && w >= prev_w);
        CHECK(w >= g && (w == CSL_GUARD_MAX_US || w == 2u * g));
        prev   = g;
        prev_w = w;
    }
}

/* Single errors from the S2-1 bench run (2026-12-15/16, minute lines with
 * one error, so the age is the error's own; docs/radio-runtime.md
 * "Short-train guard"), the largest per age band of each valve: each is
 * covered with at least the floor less the measured residual to spare. */
static void test_bench_errors(void) {
    static const struct {
        int32_t  err_us;
        uint32_t age_s;
    } e[] = {
        {+787, 43},
        {+1239, 100},
        {+2204, 181},
        {+3657, 308},
        {+4900, 431},
        {+6176, 522},
        {-689, 81},
        {-1129, 203},
        {-1910, 393},
        {-2258, 442},
        {-2111, 564},
        {+3699, 280},
        {-1037, 261},
        {+2257, 181},
        {-15, 7},
    };
    for (unsigned i = 0; i < sizeof e / sizeof e[0]; i++) {
        uint32_t mag = (uint32_t)(e[i].err_us < 0 ? -e[i].err_us : e[i].err_us);
        uint32_t g   = csl_guard_us((uint64_t)e[i].age_s * 1000000u, false);
        CHECK(g > mag);
        CHECK(g - mag >= CSL_GUARD_FLOOR_US - CSL_ANCHOR_ERR_P999_US);
    }
}

/* A model device: clock off by up to 30 ppm, plus a residual of 1.5 x the
 * measured one either way, any age up to an hour: inside the guard. */
static void test_model(void) {
    const int32_t res = (int32_t)(3u * CSL_ANCHOR_ERR_P999_US / 2u);
    for (int ppm = -30; ppm <= 30; ppm += 5) {
        for (uint32_t age_s = 0; age_s <= 3600u; age_s += 13u) {
            for (int sgn = -1; sgn <= 1; sgn += 2) {
                int64_t err = (int64_t)ppm * age_s + sgn * res;
                int64_t mag = err < 0 ? -err : err;
                CHECK(mag < (int64_t)csl_guard_us((uint64_t)age_s * 1000000u, false));
            }
        }
    }
}

int main(void) {
    test_base();
    test_guard();
    test_paths();
    test_bench_errors();
    test_model();
    return TEST_REPORT("test_csl_guard");
}
