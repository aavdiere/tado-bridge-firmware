/* Host tests for the minute report scheduling, src/minute_slots.h. */
#include "minute_slots.h"

#include "test.h"

#include <stdint.h>

static void test_order_and_spacing(void) {
    struct minute_slots s = {0};
    CHECK_EQ(minute_slots_next(&s, 0), -1); /* idle */
    minute_slots_begin(&s, 1000, 7);
    CHECK_EQ(minute_slots_next(&s, 999), -1); /* not before the start */
    CHECK_EQ(minute_slots_next(&s, 1000), 0);
    CHECK_EQ(minute_slots_next(&s, 1000), -1); /* once only */
    CHECK_EQ(minute_slots_next(&s, 1000 + MINUTE_SLOT_MS - 1), -1);
    CHECK_EQ(minute_slots_next(&s, 1000 + MINUTE_SLOT_MS), 1);
    /* a late pass delays the rest, it never catches up with a burst */
    uint32_t t = 1000 + MINUTE_SLOT_MS + 9000;
    CHECK_EQ(minute_slots_next(&s, t), 2);
    CHECK_EQ(minute_slots_next(&s, t), -1);
    CHECK_EQ(minute_slots_next(&s, t + MINUTE_SLOT_MS), 3);
    CHECK(!minute_slots_done(&s));
}

static void test_whole_minute(void) {
    struct minute_slots s = {0};
    minute_slots_begin(&s, 0, 7);
    int      seen = 0, last = -1;
    uint32_t last_t = 0;
    for (uint32_t t = 0; t < 60000u; t++) {
        int k = minute_slots_next(&s, t);
        if (k >= 0) {
            CHECK_EQ(k, last + 1);
            last   = k;
            last_t = t;
            seen++;
        }
    }
    CHECK_EQ(seen, 7);
    CHECK(minute_slots_done(&s));
    CHECK(last_t < 60000u); /* all of them inside the minute */
    CHECK_EQ(minute_slots_next(&s, 100000u), -1);
}

static void test_wrap(void) {
    struct minute_slots s = {0};
    minute_slots_begin(&s, 0xFFFFFFFFu - 1000u, 3);
    CHECK_EQ(minute_slots_next(&s, 0xFFFFFFFFu - 1000u), 0);
    CHECK_EQ(minute_slots_next(&s, 0xFFFFFFFFu - 1000u + 3999u), -1);
    CHECK_EQ(minute_slots_next(&s, 3000u - 1u), 1); /* the tick counter wrapped */
    CHECK_EQ(minute_slots_next(&s, 3000u + MINUTE_SLOT_MS), 2);
    CHECK(minute_slots_done(&s));
}

int main(void) {
    test_order_and_spacing();
    test_whole_minute();
    test_wrap();
    return TEST_REPORT("test_minute_slots");
}
