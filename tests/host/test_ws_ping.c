/* Host tests for src/ws_ping.c: the WebSocket keepalive as stock (#59,
 * owner decision 5): a PING 1 s after the 101, then every 30 s on a fixed
 * phase whatever the traffic (P8.2 capture A, sections 5 and 8), and the
 * connection ended when nothing comes within 10 s of a ping. */
#include "ws_ping.h"

#include "test.h"

#include <stdint.h>

/* The pings a connection opened at t0 sends up to t_end, polled every
 * step ms, with the server answering each one after reply ms (or never if
 * reply is UINT32_MAX) and other frames arriving every traffic ms (0:
 * none). Returns the number sent; *dead the time it ended, or 0. */
static unsigned run(uint32_t  t0,
                    uint32_t  t_end,
                    uint32_t  step,
                    uint32_t  reply,
                    uint32_t  traffic,
                    uint32_t *sent_at,
                    unsigned  max,
                    uint32_t *dead) {
    struct ws_ping p;
    unsigned       n     = 0;
    uint32_t       pong  = 0;
    bool           await = false;
    *dead                = 0;
    ws_ping_start(&p, t0);
    for (uint32_t t = t0; t - t0 <= t_end - t0; t += step) {
        if (await && (int32_t)(t - pong) >= 0) {
            ws_ping_rx(&p);
            await = false;
        }
        if (traffic != 0u && (t - t0) % traffic == 0u && t != t0) {
            ws_ping_rx(&p);
        }
        switch (ws_ping_due(&p, t)) {
            case WS_PING_SEND:
                if (n < max) {
                    sent_at[n] = t - t0;
                }
                n++;
                ws_ping_sent(&p, t);
                if (reply != UINT32_MAX) {
                    pong  = t + reply;
                    await = true;
                }
                break;
            case WS_PING_DEAD:
                *dead = t - t0;
                return n;
            default:
                break;
        }
    }
    return n;
}

static void test_phase(void) {
    uint32_t at[16], dead;
    /* Quiet connection, the server answers at once: 1 s, 31 s, 61 s, ... */
    unsigned n = run(5000, 5000 + 200000, 10, 5, 0, at, 16, &dead);
    CHECK_EQ(dead, 0);
    CHECK_EQ(n, 7); /* 1, 31, ..., 181 s */
    for (unsigned i = 0; i < 7u; i++) {
        CHECK_EQ(at[i], 1000u + 30000u * i);
    }
    /* Busy connection, a frame from the server every 2 s: the same pings
     * (the old idle ping would have sent none). */
    n = run(5000, 5000 + 200000, 10, 5, 2000, at, 16, &dead);
    CHECK_EQ(dead, 0);
    CHECK_EQ(n, 7);
    CHECK_EQ(at[6], 181000u);
    /* Across the 32-bit clock's wrap. */
    n = run(UINT32_MAX - 40000u, UINT32_MAX - 40000u + 100000u, 10, 5, 0, at, 16, &dead);
    CHECK_EQ(dead, 0);
    CHECK_EQ(n, 4);
    CHECK_EQ(at[3], 91000u);
}

static void test_dead(void) {
    uint32_t at[4], dead;
    /* No answer: ended 10 s after the first ping. */
    unsigned n = run(0, 100000, 10, UINT32_MAX, 0, at, 4, &dead);
    CHECK_EQ(n, 1);
    CHECK_EQ(dead, 11000u);
    /* An answer after 9.99 s keeps it. */
    n = run(0, 100000, 10, 9990, 0, at, 4, &dead);
    CHECK_EQ(dead, 0);
    CHECK_EQ(n, 4);
}

static void test_late(void) {
    struct ws_ping p;
    ws_ping_start(&p, 0);
    CHECK_EQ(ws_ping_due(&p, 999), WS_PING_NOTHING);
    CHECK_EQ(ws_ping_due(&p, 1000), WS_PING_SEND);
    /* The send queue was full: not marked, still due, phase unchanged. */
    CHECK_EQ(ws_ping_due(&p, 5000), WS_PING_SEND);
    /* Queued 35 s late: the slot at 31 s is skipped, the next is 61 s. */
    ws_ping_sent(&p, 36000);
    CHECK(p.outstanding);
    CHECK_EQ(p.next_ms, 61000u);
    /* While it is out, no second ping, even at the next slot. */
    CHECK_EQ(ws_ping_due(&p, 45999), WS_PING_NOTHING);
    CHECK_EQ(ws_ping_due(&p, 46000), WS_PING_DEAD);
    ws_ping_rx(&p);
    CHECK_EQ(ws_ping_due(&p, 60999), WS_PING_NOTHING);
    CHECK_EQ(ws_ping_due(&p, 61000), WS_PING_SEND);
    /* A new connection starts a new phase. */
    ws_ping_start(&p, 70000);
    CHECK(!p.outstanding);
    CHECK_EQ(ws_ping_due(&p, 70999), WS_PING_NOTHING);
    CHECK_EQ(ws_ping_due(&p, 71000), WS_PING_SEND);
}

int main(void) {
    test_phase();
    test_dead();
    test_late();
    return TEST_REPORT("test_ws_ping");
}
