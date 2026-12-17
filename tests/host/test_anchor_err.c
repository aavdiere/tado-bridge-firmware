/* Host tests for the anchor error's minute summary, src/anchor_err.c
 * (S2-1, #68). */
#include "anchor_err.h"

#include "test.h"

#include <stdio.h>
#include <string.h>

static void test_empty(void) {
    struct anchor_err_minute m = {0};
    char                     l[ANCHOR_ERR_LINE_MAX + 1u];
    unsigned                 pos = 0;
    anchor_err_sort(&m);
    CHECK(!anchor_err_line(&m, &pos, false, l)); /* no ACK: no line */
    CHECK_EQ(anchor_err_devices(&m), 0);

    /* Only counts: the header line, once. */
    m.first = 2;
    pos     = 0;
    CHECK(anchor_err_line(&m, &pos, false, l));
    CHECK(strcmp(l, "csl: 60 s anchor err us (new 2, no stamp 0, not kept 0):") == 0);
    CHECK(!anchor_err_line(&m, &pos, false, l));
}

static void test_summary(void) {
    struct anchor_err_minute m = {0};
    /* Slot 3: four errors, median the lower middle; base = max(|err| -
     * 30 us x age s): 900 - 30 x 10 = 600 beats 50 - 0 and 4000 - 30 x 200. */
    anchor_err_add(&m, 3, 4000, 200999);
    anchor_err_add(&m, 3, -900, 10000);
    anchor_err_add(&m, 3, 50, 0);
    anchor_err_add(&m, 3, 120, 1500);
    /* Slot 0: one, before slot 3 once sorted. */
    anchor_err_add(&m, 0, -310, 95000);
    anchor_err_sort(&m);
    CHECK_EQ(anchor_err_devices(&m), 2);
    char     l[ANCHOR_ERR_LINE_MAX + 1u];
    unsigned pos = 0;
    CHECK(anchor_err_line(&m, &pos, false, l));
    CHECK(strcmp(l,
                 "csl: 60 s anchor err us (new 0, no stamp 0, not kept 0): s0 n1 -310/-310/-310 "
                 "age 95 base -2540; s3 n4 -900/+50/+4000 age 200 base +600;")
          == 0);
    CHECK(strlen(l) <= ANCHOR_ERR_LINE_MAX);
    CHECK(!anchor_err_line(&m, &pos, false, l));
}

static void test_full_and_long(void) {
    /* More errors than kept are counted; ages over 18 h are capped. */
    struct anchor_err_minute m = {0};
    for (unsigned i = 0; i < ANCHOR_ERR_SAMPLES + 5u; i++) {
        anchor_err_add(&m, (uint8_t)(63u - i), i % 2u ? -500000 : 499999, UINT32_MAX);
    }
    CHECK_EQ(m.n, ANCHOR_ERR_SAMPLES);
    CHECK_EQ(m.lost, 5);
    CHECK_EQ(m.s[0].age_s, UINT16_MAX);
    anchor_err_sort(&m);
    CHECK_EQ(anchor_err_devices(&m), ANCHOR_ERR_SAMPLES);
    for (unsigned i = 1; i < m.n; i++) {
        CHECK(m.s[i - 1u].slot < m.s[i].slot);
    }
    /* Four lines, every one within the log's line, the last ends with the
     * count of the devices not shown; together they cover every device. */
    char     l[ANCHOR_ERR_LINE_MAX + 1u];
    unsigned pos = 0, shown = 0, lines = 0;
    for (unsigned k = 0; k < 4u; k++) {
        CHECK(anchor_err_line(&m, &pos, k == 3u, l));
        lines++;
        CHECK(strlen(l) <= ANCHOR_ERR_LINE_MAX);
        for (const char *p = l; (p = strstr(p, " s")) != NULL; p++) {
            shown += p[2] >= '0' && p[2] <= '9';
        }
        if (k == 3u) {
            unsigned rest = 0;
            const char *t = strstr(l, " slots not shown");
            CHECK(t != NULL);
            while (t != NULL && t > l && t[-1] != '+') {
                t--;
            }
            CHECK(t != NULL && sscanf(t, "%u slots not shown", &rest) == 1);
            CHECK_EQ(shown + rest, ANCHOR_ERR_SAMPLES);
        }
    }
    CHECK_EQ(lines, 4);
    CHECK(!anchor_err_line(&m, &pos, false, l));
    printf("test_anchor_err: 48 devices: %u shown in 4 lines\n", shown);
}

/* Two bench valves: every line fits and none is cut. */
static void test_two_devices_many_acks(void) {
    struct anchor_err_minute m = {0};
    for (unsigned i = 0; i < 20u; i++) {
        anchor_err_add(&m, (uint8_t)(i % 2u), (int32_t)(i * 137u) - 1300, i * 3000u);
    }
    anchor_err_sort(&m);
    char     l[ANCHOR_ERR_LINE_MAX + 1u];
    unsigned pos = 0;
    CHECK(anchor_err_line(&m, &pos, false, l));
    CHECK(strstr(l, " s0 n10 ") != NULL && strstr(l, " s1 n10 ") != NULL);
    CHECK(!anchor_err_line(&m, &pos, true, l));
}

/* The wake train phase's minute (#91): nothing without a train or an
 * estimate; the counts and entries in tenths of a ppm rounded half away
 * from zero; 64 devices at their widest in two lines within the log's
 * line, the second ending with the count not shown. */
static void test_drift_lines(void) {
    struct anchor_drift_minute m = {0};
    char                       l[ANCHOR_ERR_LINE_MAX + 1u];
    unsigned                   pos = 0;
    CHECK(!anchor_drift_line(&m, &pos, false, l));

    m.anchored            = 5;
    m.steered             = 4;
    m.shift_us            = 8001;
    m.no_drift            = 1;
    m.wide                = 2;
    m.drift_kept          = 3;
    m.n                   = 4;
    const uint8_t slots[] = {0, 3, 17, 63};
    const int16_t mppm[]  = {12110, -3949, -50, 30000};
    memcpy(m.slot, slots, sizeof slots);
    memcpy(m.mppm, mppm, sizeof mppm);
    pos = 0;
    CHECK(anchor_drift_line(&m, &pos, false, l));
    CHECK(strcmp(l,
                 "csl: 60 s phase: short trains 5, steered 4 (mean 2000 us), no drift estimate 1, "
                 "wide 2, drift kept 3; drift ppm: s0 +12.1 s3 -3.9 s17 -0.1 s63 +30.0")
          == 0);
    CHECK(!anchor_drift_line(&m, &pos, true, l));

    /* No train this minute, estimates held: the line; no steered train:
     * mean 0. */
    m.anchored = 0;
    m.steered  = 0;
    m.wide     = 0;
    pos        = 0;
    CHECK(anchor_drift_line(&m, &pos, false, l));
    CHECK(strstr(l, "short trains 0, steered 0 (mean 0 us)") != NULL);
    m.n = 0;
    pos = 0;
    /* A kept estimate alone (its anchor dropped again within the minute)
     * still gets the line. */
    CHECK(anchor_drift_line(&m, &pos, false, l));
    CHECK(strstr(l, "wide 0, drift kept 3; drift ppm:") != NULL);
    m.drift_kept = 0;
    pos          = 0;
    CHECK(!anchor_drift_line(&m, &pos, false, l));
    m.anchored = 1;
    pos        = 0;
    CHECK(anchor_drift_line(&m, &pos, false, l));
    CHECK(!anchor_drift_line(&m, &pos, true, l));

    /* The widest: 64 devices at -30.0, counts at their largest. */
    m.anchored = m.steered = m.shift_us = m.no_drift = m.wide = m.drift_kept = UINT32_MAX;
    m.n                                                                      = ANCHOR_DRIFT_SLOTS;
    for (unsigned i = 0; i < ANCHOR_DRIFT_SLOTS; i++) {
        m.slot[i] = (uint8_t)(i + 36u); /* two-digit slots */
        m.mppm[i] = -30000;
    }
    pos            = 0;
    unsigned shown = 0;
    for (unsigned k = 0; k < 2u; k++) {
        CHECK(anchor_drift_line(&m, &pos, k == 1u, l));
        CHECK(strlen(l) <= ANCHOR_ERR_LINE_MAX);
        for (const char *p = l; (p = strstr(p, " s")) != NULL; p++) {
            shown += p[2] >= '0' && p[2] <= '9';
        }
        if (k == 1u) {
            const char *t = strstr(l, " slots not shown");
            CHECK(t != NULL);
            while (t != NULL && t > l && t[-1] != '+') {
                t--;
            }
            unsigned rest = 0;
            CHECK(t != NULL && sscanf(t, "%u", &rest) == 1);
            CHECK_EQ(shown + rest, ANCHOR_DRIFT_SLOTS);
        }
    }
    /* 17 with every count at ten digits (the wide and drift kept counts,
     * #91, take two devices' room); a real minute's counts are short. */
    CHECK(shown >= 17u);
    CHECK(!anchor_drift_line(&m, &pos, true, l));
    printf("test_anchor_err: drift, 64 devices: %u shown in 2 lines\n", shown);
}

int main(void) {
    test_empty();
    test_summary();
    test_full_and_long();
    test_two_devices_many_acks();
    test_drift_lines();
    return TEST_REPORT("test_anchor_err");
}
