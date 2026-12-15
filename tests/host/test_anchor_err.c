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

int main(void) {
    test_empty();
    test_summary();
    test_full_and_long();
    test_two_devices_many_acks();
    return TEST_REPORT("test_anchor_err");
}
