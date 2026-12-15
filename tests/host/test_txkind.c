/* Host tests for transmissions by kind, src/txkind.c (S2-2, #69). */
#include "txkind.h"

#include "test.h"

#include <string.h>

static void test_counts(void) {
    struct txkind_minute m = {0};
    txkind_add(&m, TXK_SRV_ANS, 1, 90000);
    txkind_add(&m, TXK_SRV_ANS, 2, 175000); /* a retry: under its kind and under retries */
    txkind_add(&m, TXK_RA_PERIODIC, 1, 0); /* sent nothing: not counted */
    txkind_add(&m, TXK_RA_PAIR, 1, 1000400);
    txkind_add(&m, TXK_ICMP, 1, 12600);       /* a Neighbor Advertisement (#88) */
    txkind_add(&m, TXK_RA_UNICAST, 1, 77000); /* on a short train (#73) */
    txkind_add(&m, (enum txkind)77, 1, 1499); /* unknown: other */
    CHECK_EQ(m.n[TXK_SRV_ANS], 2);
    CHECK_EQ(m.air_us[TXK_SRV_ANS], 265000);
    CHECK_EQ(m.n[TXK_RA_PERIODIC], 0);
    CHECK_EQ(m.retry_n, 1);
    CHECK_EQ(m.retry_air_us, 175000);
    CHECK_EQ(m.n[TXK_OTHER], 1);

    char l1[TXKIND_LINE_MAX + 1u], l2[TXKIND_LINE_MAX + 1u];
    txkind_lines(&m, 1, 6000, 3, 2600, l1, l2);
    CHECK(strcmp(l1,
                 "tx: 60 s by kind (count ms): srv req 0 0, srv ans 2 265, zone ans 0 0, zone "
                 "relay 0 0, extui 0 0, d/pair 0 0, icmp 1 13")
          == 0);
    CHECK(strcmp(l2,
                 "tx: 60 s by kind: RA per 0 0, sol 0 0, pair 1 1000, uni 1 77, beacon 1 6, ack 3 3, "
                 "other 1 1; retries 1 175; total 1365 ms")
          == 0);
}

/* The widest minute that can happen (every count at its cap, a whole minute
 * of airtime in each kind) still fits a log line uncut. */
static void test_widest(void) {
    struct txkind_minute m = {0};
    for (unsigned k = 0; k < TXK_COUNT; k++) {
        m.n[k]      = UINT16_MAX;
        m.air_us[k] = 60000000u;
    }
    m.retry_n      = UINT16_MAX;
    m.retry_air_us = 60000000u;
    char l1[TXKIND_LINE_MAX + 2u], l2[TXKIND_LINE_MAX + 2u];
    memset(l1, 'x', sizeof l1);
    memset(l2, 'x', sizeof l2);
    txkind_lines(&m, 99999, 60000000u, 99999, 60000000u, l1, l2);
    CHECK(strlen(l1) < TXKIND_LINE_MAX);
    CHECK(strlen(l2) < TXKIND_LINE_MAX);
    CHECK(strstr(l2, "total 840000 ms") != NULL); /* not cut */
}

int main(void) {
    test_counts();
    test_widest();
    return TEST_REPORT("test_txkind");
}
