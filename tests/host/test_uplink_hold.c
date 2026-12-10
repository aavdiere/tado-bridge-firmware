/* Host tests for src/uplink_hold.c (#62 review L-a, L-b): a joiner's
 * uplinks held until its joiner report's first copy has gone, with the
 * real report queue and copy order (src/pair_found.c) and a model of the
 * net task's found_poll() (src/session.c): one copy at a time, a first
 * copy ahead of a second copy in flight (that one done, never a third
 * copy) or not sent yet (set aside, sent later), the server answering
 * after a set time or not at all, RFC 7252 giving up after 93 s. A pass is
 * found_poll() then relay_uplinks(), as session_poll() runs them. The
 * addresses are made up. */
#include "uplink_hold.h"

#include "pair_found.h"
#include "test.h"

#include <stdint.h>

static const uint8_t ip_j1[16]  = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x02, 0x1b, 0xc5, 0, 1, 1, 1, 1};
static const uint8_t ip_j2[16]  = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x02, 0x1b, 0xc5, 0, 2, 2, 2, 2};
static const uint8_t ip_j3[16]  = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x02, 0x1b, 0xc5, 0, 3, 3, 3, 3};
static const uint8_t ip_d[16]   = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x02, 0x1b, 0xc5, 0, 9, 9, 9, 9};
static const uint8_t netkey[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

/* --- The radio task's uplink queue (a FIFO, as src/msgq.c) -------------- */
#define QN 32u
static struct {
    uint8_t  m[QN][RELAY_MSG_MAX];
    size_t   n[QN];
    unsigned head, tail;
} q;

/* An uplink from ip with tag as its CoAP Message ID; len bytes in all. */
static void uplink(const uint8_t ip[16], uint16_t tag, size_t len) {
    CHECK(q.tail - q.head < QN);
    uint8_t *m = q.m[q.tail % QN];
    memset(m, 0, RELAY_MSG_MAX);
    memcpy(m + UPLINK_HOLD_SRC, ip, 16);
    m[RELAY_HDR_LEN]      = 0x40;
    m[RELAY_HDR_LEN + 1u] = 0x02;
    m[RELAY_HDR_LEN + 2u] = (uint8_t)(tag >> 8);
    m[RELAY_HDR_LEN + 3u] = (uint8_t)tag;
    q.n[q.tail % QN]      = len;
    q.tail++;
}

static size_t q_peek(void *ctx, uint8_t *out, size_t cap) {
    (void)ctx;
    if (q.head == q.tail || q.n[q.head % QN] > cap) {
        return 0;
    }
    memcpy(out, q.m[q.head % QN], q.n[q.head % QN]);
    return q.n[q.head % QN];
}

static void q_pop(void *ctx) {
    (void)ctx;
    CHECK(q.head != q.tail);
    q.head++;
}

/* --- What reached the server, in order ------------------------------------ */
enum ev_kind { EV_FIRST, EV_SECOND, EV_UP };
static struct ev {
    enum ev_kind k;
    uint8_t      ip[16];
    uint16_t     tag;  /* EV_UP: the uplink's Message ID */
    bool         held; /* EV_UP: it came out of the hold */
    uint32_t     held_ms;
    bool         capped;
    bool         dropped; /* EV_UP without a session */
    uint32_t     at;
} evs[256];
static unsigned n_ev;
static unsigned n_onhold;
static bool     send_full; /* the WebSocket send queue is full */
static bool     ready = true;
static uint32_t now;

static void ev_add(enum ev_kind k, const uint8_t ip[16]) {
    CHECK(n_ev < sizeof evs / sizeof evs[0]);
    memset(&evs[n_ev], 0, sizeof evs[0]);
    evs[n_ev].k  = k;
    evs[n_ev].at = now;
    memcpy(evs[n_ev].ip, ip, 16);
    n_ev++;
}

/* --- found_poll(), modelled ------------------------------------------------- */
static struct {
    bool     active, held; /* held: built, the send queue refused it */
    unsigned copy;
    uint8_t  ip[16];
    uint32_t sent_ms, again_ms;
} f;
static uint32_t answer_after = 5; /* ms; UINT32_MAX: the server never answers */
static bool     found_full;       /* the send queue refuses the report's copies */

static bool held(void *ctx, const uint8_t ipv6[16]) {
    (void)ctx;
    return ready && pair_found_unsent(ipv6, f.copy == 1u && f.active);
}

static void found_poll(void) {
    if (!ready) {
        f.active = false;
        f.held   = false;
        f.copy   = 0;
        return;
    }
    if ((f.active || f.held) && f.copy == 2u && pair_found_next(now) == PAIR_FOUND_NEXT_FIRST) {
        /* Sent: done, never sent again. Not sent: set aside, it stays
         * the oldest second copy. */
        if (f.active) {
            pair_found_second_done();
        }
        f.active = false;
        f.held   = false;
        f.copy   = 0;
    }
    if (f.active) {
        if (answer_after != UINT32_MAX && now - f.sent_ms >= answer_after) {
            f.active = false;
            if (f.copy == 1u) {
                pair_found_first_done(true, f.again_ms);
            } else {
                pair_found_second_done();
            }
            f.copy = 0;
        } else if (now - f.sent_ms >= 93000u) {
            f.active = false; /* given up */
            if (f.copy == 1u) {
                pair_found_first_done(false, 0);
            } else {
                pair_found_second_done();
            }
            f.copy = 0;
        }
        return;
    }
    if (!f.held) {
        struct pair_found_report r;
        enum pair_found_next     nx = pair_found_next(now);
        if (nx == PAIR_FOUND_NEXT_NONE
            || !(nx == PAIR_FOUND_NEXT_FIRST ? pair_found_peek(&r) : pair_found_second_peek(&r))) {
            return;
        }
        f.copy = nx == PAIR_FOUND_NEXT_FIRST ? 1u : 2u;
        memcpy(f.ip, r.ipv6, 16);
    }
    if (found_full) {
        f.held = true;
        return;
    }
    f.held    = false;
    f.active  = true;
    f.sent_ms = now;
    if (f.copy == 1u) {
        f.again_ms = now + PAIR_FOUND_AGAIN_MS;
    }
    ev_add(f.copy == 1u ? EV_FIRST : EV_SECOND, f.ip);
}

/* --- relay_uplinks(), as src/session.c ------------------------------------- */
static bool deliver(void *ctx, const uint8_t *msg, size_t n, const struct uplink_hold_rel *rel) {
    (void)ctx;
    if (ready && send_full) {
        return false;
    }
    CHECK(n >= RELAY_HDR_LEN + 4u);
    ev_add(EV_UP, msg + UPLINK_HOLD_SRC);
    struct ev *e = &evs[n_ev - 1u];
    e->tag       = (uint16_t)(msg[RELAY_HDR_LEN + 2u] << 8 | msg[RELAY_HDR_LEN + 3u]);
    e->held      = rel != NULL;
    e->held_ms   = rel ? rel->held_ms : 0u;
    e->capped    = rel && rel->capped;
    e->dropped   = !ready;
    return true;
}

static void on_hold(void *ctx, const uint8_t *msg, size_t n) {
    (void)ctx;
    (void)msg;
    (void)n;
    n_onhold++;
}

static struct uplink_hold          hold;
static uint8_t                     up_buf[RELAY_MSG_MAX];
static const struct uplink_hold_io io = {.ctx     = NULL,
                                         .peek    = q_peek,
                                         .pop     = q_pop,
                                         .held    = held,
                                         .deliver = deliver,
                                         .on_hold = on_hold};

static void pass(void) {
    found_poll();
    uplink_hold_run(&hold, &io, up_buf, sizeof up_buf, now);
}

/* Passes every 10 ms (the net task's loop) for ms. */
static void run_ms(uint32_t ms) {
    for (uint32_t end = now + ms; (int32_t)(now - end) < 0; now += 10u) {
        pass();
    }
}

/* Nothing left of the last case: queue, reports, hold, events. */
static void reset(void) {
    run_ms(200000); /* every report done or given up */
    CHECK_EQ(q.head, q.tail);
    CHECK_EQ(uplink_hold_count(&hold), 0);
    struct pair_found_report r;
    CHECK(!pair_found_peek(&r));
    CHECK(!pair_found_second_peek(&r));
    CHECK(!f.active && !f.held);
    uplink_hold_init(&hold);
    n_ev = n_onhold = 0;
    send_full       = false;
    ready           = true;
    answer_after    = 5;
}

/* Index of the first event of kind k from ip (with tag for EV_UP), or -1. */
static int find(enum ev_kind k, const uint8_t ip[16], uint16_t tag) {
    for (unsigned i = 0; i < n_ev; i++) {
        if (evs[i].k == k && memcmp(evs[i].ip, ip, 16) == 0 && (k != EV_UP || evs[i].tag == tag)) {
            return (int)i;
        }
    }
    return -1;
}

static unsigned count(enum ev_kind k, const uint8_t ip[16]) {
    unsigned c = 0;
    for (unsigned i = 0; i < n_ev; i++) {
        c += evs[i].k == k && memcmp(evs[i].ip, ip, 16) == 0;
    }
    return c;
}

/* One joiner: its report's first copy goes in the same pass as its 2.04,
 * before its uplinks are looked at, so they are never held. */
static void test_single_joiner(void) {
    CHECK_EQ(pair_found_post(ip_j1, netkey), PAIR_FOUND_QUEUED);
    uplink(ip_j1, 0x101, 60);
    pass();
    CHECK_EQ(find(EV_FIRST, ip_j1, 0), 0);
    CHECK_EQ(find(EV_UP, ip_j1, 0x101), 1);
    CHECK(!evs[1].held);
    CHECK_EQ(n_onhold, 0);
    CHECK_EQ(hold.held, 0);
    /* Its second copy 10 s after the first; its uplinks meanwhile pass. */
    run_ms(5000);
    uplink(ip_j1, 0x102, 60);
    pass();
    CHECK(!evs[n_ev - 1u].held && evs[n_ev - 1u].tag == 0x102);
    run_ms(6000);
    CHECK_EQ(count(EV_SECOND, ip_j1), 1);
    CHECK_EQ(evs[find(EV_SECOND, ip_j1, 0)].at - evs[find(EV_FIRST, ip_j1, 0)].at,
             PAIR_FOUND_AGAIN_MS);
    CHECK_EQ(n_onhold, 0);
    reset();
}

/* The review's case: joiner 2 pairs while joiner 1's second copy is in
 * flight and the server ignores it. Joiner 2's first copy goes ahead of
 * it at once, so joiner 2's uplinks are not held either. Joiner 1's
 * second copy was sent, so it is done: not sent again, the server sees
 * at most two copies per device (#62 delta review L1). */
static void test_second_copy_gives_way(void) {
    CHECK_EQ(pair_found_post(ip_j1, netkey), PAIR_FOUND_QUEUED);
    pass();
    run_ms(100); /* J1's first copy answered */
    CHECK_EQ(count(EV_FIRST, ip_j1), 1);
    answer_after = UINT32_MAX; /* the server ignores everything from now */
    run_ms(12000);             /* J1's second copy sent, unanswered */
    CHECK_EQ(count(EV_SECOND, ip_j1), 1);
    CHECK(f.active && f.copy == 2u);
    CHECK_EQ(pair_found_post(ip_j2, netkey), PAIR_FOUND_QUEUED);
    uplink(ip_j2, 0x201, 80);
    uplink(ip_d, 0x901, 80);
    pass();
    int f2 = find(EV_FIRST, ip_j2, 0), u2 = find(EV_UP, ip_j2, 0x201),
        ud = find(EV_UP, ip_d, 0x901);
    CHECK(f2 >= 0 && u2 > f2 && ud > u2);
    CHECK(!evs[u2].held && !evs[ud].held);
    CHECK_EQ(n_onhold, 0);
    /* J2's first copy is answered: J1's second copy does not go again;
     * J2's second copy 10 s after J2's first. */
    answer_after = 5;
    run_ms(100);
    run_ms(10000);
    CHECK_EQ(count(EV_SECOND, ip_j2), 1);
    run_ms(100000);
    CHECK_EQ(count(EV_SECOND, ip_j1), 1);
    CHECK_EQ(count(EV_FIRST, ip_j1), 1);
    CHECK_EQ(count(EV_FIRST, ip_j2), 1);
    CHECK_EQ(count(EV_SECOND, ip_j2), 1);
    reset();
}

/* Joiner 1's second copy is built but the send queue refuses it; joiner 2
 * pairs meanwhile. Joiner 2's first copy goes first, and joiner 1's second
 * copy, never sent, goes after it, once. */
static void test_held_second_copy_waits(void) {
    CHECK_EQ(pair_found_post(ip_j1, netkey), PAIR_FOUND_QUEUED);
    pass();
    run_ms(100); /* J1's first copy answered */
    found_full = true;
    run_ms(PAIR_FOUND_AGAIN_MS + 1000u);
    CHECK(f.held && f.copy == 2u);
    CHECK_EQ(count(EV_SECOND, ip_j1), 0);
    CHECK_EQ(pair_found_post(ip_j2, netkey), PAIR_FOUND_QUEUED);
    pass();
    CHECK(f.held && f.copy == 1u); /* J2's first copy, waiting for room */
    found_full = false;
    run_ms(100);
    int f2 = find(EV_FIRST, ip_j2, 0), s1 = find(EV_SECOND, ip_j1, 0);
    CHECK(f2 >= 0 && s1 > f2);
    run_ms(100000);
    CHECK_EQ(count(EV_SECOND, ip_j1), 1);
    CHECK_EQ(count(EV_SECOND, ip_j2), 1);
    reset();
}

/* Two joiners close together, the server slow: joiner 2 pairs while
 * joiner 1's first copy waits for its answer. Joiner 2's uplinks wait
 * until its own first copy is sent, the other devices' (and joiner 1's)
 * uplinks pass meanwhile, and joiner 2's keep their order. */
static void test_two_joiners(void) {
    answer_after = 3000;
    CHECK_EQ(pair_found_post(ip_j1, netkey), PAIR_FOUND_QUEUED);
    pass();
    CHECK_EQ(find(EV_FIRST, ip_j1, 0), 0);
    run_ms(1000);
    CHECK_EQ(pair_found_post(ip_j2, netkey), PAIR_FOUND_QUEUED);
    uplink(ip_j2, 0x201, 100);
    uplink(ip_d, 0x901, 100);
    uplink(ip_j1, 0x101, 100);
    uplink(ip_j2, 0x202, 100);
    uplink(ip_d, 0x902, 100);
    pass();
    CHECK_EQ(n_onhold, 2);
    CHECK_EQ(uplink_hold_count(&hold), 2);
    CHECK_EQ(q.head, q.tail); /* the queue is free for the others */
    CHECK(find(EV_UP, ip_d, 0x901) >= 0 && find(EV_UP, ip_d, 0x902) >= 0);
    CHECK(find(EV_UP, ip_j1, 0x101) >= 0);
    CHECK_EQ(find(EV_UP, ip_j2, 0x201), -1);
    uint32_t t_hold = now;
    run_ms(2500); /* J1 answered at 3 s: J2's first copy, then its uplinks */
    int f2 = find(EV_FIRST, ip_j2, 0), a = find(EV_UP, ip_j2, 0x201), b = find(EV_UP, ip_j2, 0x202);
    CHECK(f2 >= 0 && a > f2 && b > a);
    CHECK(evs[a].held && !evs[a].capped && evs[b].held && !evs[b].capped);
    CHECK(evs[a].held_ms >= 1900u && evs[a].held_ms <= 2100u);
    CHECK_EQ(evs[a].at - t_hold, evs[a].held_ms);
    CHECK_EQ(uplink_hold_count(&hold), 0);
    /* A newer uplink of J2 now passes at once. */
    uplink(ip_j2, 0x203, 100);
    pass();
    CHECK(!evs[n_ev - 1u].held && evs[n_ev - 1u].tag == 0x203);
    CHECK_EQ(hold.held, 2);
    CHECK_EQ(hold.released, 2);
    CHECK_EQ(hold.capped, 0);
    reset();
}

/* The server silent: joiner 1's first copy is never answered (resent up
 * to 93 s). Joiner 2's uplinks go after UPLINK_HOLD_MS each, in order,
 * though its report has not gone; the other devices are not held at all. */
static void test_server_silent(void) {
    answer_after = UINT32_MAX;
    CHECK_EQ(pair_found_post(ip_j1, netkey), PAIR_FOUND_QUEUED);
    pass();
    run_ms(1000);
    CHECK_EQ(pair_found_post(ip_j2, netkey), PAIR_FOUND_QUEUED);
    uplink(ip_j2, 0x201, 100);
    pass();
    uint32_t t1 = now;
    run_ms(2000);
    uplink(ip_j2, 0x202, 100);
    uplink(ip_d, 0x901, 100);
    pass();
    uint32_t t2 = now;
    CHECK(find(EV_UP, ip_d, 0x901) >= 0 && !evs[find(EV_UP, ip_d, 0x901)].held);
    CHECK_EQ(uplink_hold_count(&hold), 2);
    run_ms(UPLINK_HOLD_MS - 2000u - 20u);
    CHECK_EQ(find(EV_UP, ip_j2, 0x201), -1); /* not yet */
    run_ms(40);
    int a = find(EV_UP, ip_j2, 0x201);
    CHECK(a >= 0 && evs[a].capped && evs[a].held_ms == UPLINK_HOLD_MS);
    CHECK_EQ(evs[a].at - t1, UPLINK_HOLD_MS);
    CHECK_EQ(find(EV_UP, ip_j2, 0x202), -1);
    run_ms(2000);
    int b = find(EV_UP, ip_j2, 0x202);
    CHECK(b > a && evs[b].capped && evs[b].at - t2 == UPLINK_HOLD_MS);
    CHECK_EQ(find(EV_FIRST, ip_j2, 0), -1); /* still behind J1's first copy */
    CHECK_EQ(hold.capped, 2);
    /* J1's first copy given up at 93 s: J2's first copy goes then. */
    run_ms(90000);
    CHECK(find(EV_FIRST, ip_j2, 0) > b);
    reset();
}

/* The hold full: a held device's next uplink waits at the queue's head
 * and the queue behind it, but at most UPLINK_HOLD_MS from when it began
 * to wait; order is kept for every device. */
static void test_cap_hold_full(void) {
    answer_after = UINT32_MAX;
    CHECK_EQ(pair_found_post(ip_j1, netkey), PAIR_FOUND_QUEUED);
    pass();
    CHECK_EQ(pair_found_post(ip_j2, netkey), PAIR_FOUND_QUEUED);
    size_t big = (UPLINK_HOLD_BYTES / 2u) - UPLINK_HOLD_ENTRY; /* two fit, a third does not */
    uplink(ip_j2, 0x201, big);
    uplink(ip_j2, 0x202, big);
    uplink(ip_j2, 0x203, big);
    uplink(ip_d, 0x901, 60);
    pass();
    uint32_t t0 = now;
    CHECK_EQ(uplink_hold_count(&hold), 2);
    CHECK(hold.head_waits);
    CHECK_EQ(q.tail - q.head, 2u);
    CHECK_EQ(find(EV_UP, ip_d, 0x901), -1); /* behind the blocked head */
    run_ms(5000);
    uplink(ip_j2, 0x204, 60);
    run_ms(UPLINK_HOLD_MS - 5000u - 10u);
    CHECK_EQ(find(EV_UP, ip_j2, 0x201), -1);
    run_ms(20);
    /* At the limit: the two held, the head (0x203) and D's in one pass;
     * J2's 0x204 arrived later and waits aside for its own limit. */
    int a = find(EV_UP, ip_j2, 0x201), b = find(EV_UP, ip_j2, 0x202), c = find(EV_UP, ip_j2, 0x203);
    int d = find(EV_UP, ip_d, 0x901);
    CHECK(a >= 0 && b == a + 1 && c == b + 1 && d == c + 1);
    CHECK(evs[c].held && evs[c].capped && evs[c].held_ms == UPLINK_HOLD_MS);
    CHECK_EQ(evs[d].at - t0, UPLINK_HOLD_MS);
    CHECK(!evs[d].held);
    CHECK(!hold.head_waits);
    CHECK_EQ(find(EV_UP, ip_j2, 0x204), -1);
    CHECK_EQ(uplink_hold_count(&hold), 1);
    run_ms(UPLINK_HOLD_MS);
    int e = find(EV_UP, ip_j2, 0x204);
    CHECK(e > d && evs[e].capped);
    reset();
}

/* The head waits for room, then its device's report goes: it is handed
 * on with the time it waited, not counted as capped. */
static void test_head_waits_then_sent(void) {
    answer_after = 3000;
    CHECK_EQ(pair_found_post(ip_j1, netkey), PAIR_FOUND_QUEUED);
    pass();
    CHECK_EQ(pair_found_post(ip_j2, netkey), PAIR_FOUND_QUEUED);
    size_t big = (UPLINK_HOLD_BYTES / 2u) - UPLINK_HOLD_ENTRY;
    uplink(ip_j2, 0x201, big);
    uplink(ip_j2, 0x202, big);
    uplink(ip_j2, 0x203, big);
    pass();
    CHECK(hold.head_waits);
    run_ms(3100);
    int f2 = find(EV_FIRST, ip_j2, 0), c = find(EV_UP, ip_j2, 0x203);
    CHECK(f2 >= 0 && c > find(EV_UP, ip_j2, 0x202) && find(EV_UP, ip_j2, 0x202) > f2);
    CHECK(evs[c].held && !evs[c].capped && evs[c].held_ms >= 2900u);
    CHECK_EQ(hold.capped, 0);
    reset();
}

/* A head that waited for room keeps its time when it moves aside: its
 * limit counts from when it began to wait (joiner 3 behind joiner 2,
 * both behind joiner 1's first copy). */
static void test_head_keeps_its_time(void) {
    answer_after = 4000;
    CHECK_EQ(pair_found_post(ip_j1, netkey), PAIR_FOUND_QUEUED);
    pass();
    CHECK_EQ(pair_found_post(ip_j2, netkey), PAIR_FOUND_QUEUED);
    CHECK_EQ(pair_found_post(ip_j3, netkey), PAIR_FOUND_QUEUED);
    size_t big = (UPLINK_HOLD_BYTES / 2u) - UPLINK_HOLD_ENTRY;
    uplink(ip_j2, 0x201, big);
    uplink(ip_j2, 0x202, big);
    uplink(ip_j3, 0x301, big);
    pass();
    uint32_t ta = now;
    CHECK(hold.head_waits);
    run_ms(4100); /* J1 answered, J2's first copy out: J2's go, J3's moves aside */
    CHECK(find(EV_UP, ip_j2, 0x202) > find(EV_FIRST, ip_j2, 0));
    CHECK(!hold.head_waits);
    CHECK_EQ(uplink_hold_count(&hold), 1);
    answer_after = UINT32_MAX; /* J2's first copy is not answered */
    run_ms(6000);
    int c = find(EV_UP, ip_j3, 0x301);
    CHECK(c >= 0 && evs[c].capped && evs[c].held_ms == UPLINK_HOLD_MS);
    CHECK_EQ(evs[c].at - ta, UPLINK_HOLD_MS);
    CHECK_EQ(find(EV_FIRST, ip_j3, 0), -1);
    answer_after = 5; /* the rest is answered, so that reset() finds it done */
    reset();
}

/* The send queue full: nothing is lost or reordered, the held uplinks go
 * first once there is room. */
static void test_send_full(void) {
    answer_after = 3000;
    CHECK_EQ(pair_found_post(ip_j1, netkey), PAIR_FOUND_QUEUED);
    pass();
    CHECK_EQ(pair_found_post(ip_j2, netkey), PAIR_FOUND_QUEUED);
    uplink(ip_j2, 0x201, 100);
    uplink(ip_d, 0x901, 100);
    pass();
    CHECK_EQ(uplink_hold_count(&hold), 1);
    send_full = true;
    uplink(ip_d, 0x902, 100);
    run_ms(UPLINK_HOLD_MS + 1000u); /* past J1's answer and the limit */
    CHECK_EQ(find(EV_UP, ip_j2, 0x201), -1);
    CHECK_EQ(uplink_hold_count(&hold), 1);
    CHECK_EQ(q.tail - q.head, 1u);
    send_full = false;
    pass();
    int a = find(EV_UP, ip_j2, 0x201), b = find(EV_UP, ip_d, 0x902);
    CHECK(a >= 0 && b == a + 1);
    reset();
}

/* The session ends: held uplinks are dropped as any uplink without one,
 * at once, in order. */
static void test_no_session(void) {
    answer_after = UINT32_MAX;
    CHECK_EQ(pair_found_post(ip_j1, netkey), PAIR_FOUND_QUEUED);
    pass();
    CHECK_EQ(pair_found_post(ip_j2, netkey), PAIR_FOUND_QUEUED);
    uplink(ip_j2, 0x201, 100);
    uplink(ip_j2, 0x202, 100);
    pass();
    CHECK_EQ(uplink_hold_count(&hold), 2);
    run_ms(1000);
    ready = false;
    pass();
    int a = find(EV_UP, ip_j2, 0x201), b = find(EV_UP, ip_j2, 0x202);
    CHECK(a >= 0 && b == a + 1 && evs[a].dropped && evs[b].dropped && evs[a].held);
    CHECK_EQ(uplink_hold_count(&hold), 0);
    uplink(ip_j2, 0x203, 100);
    pass();
    CHECK(evs[n_ev - 1u].dropped && !evs[n_ev - 1u].held);
    /* The reports stay queued for the next session. */
    ready        = true;
    answer_after = 5;
    reset();
}

/* A short message (no frame header) is never held. */
static void test_short(void) {
    answer_after = UINT32_MAX;
    CHECK_EQ(pair_found_post(ip_j1, netkey), PAIR_FOUND_QUEUED);
    pass();
    CHECK_EQ(pair_found_post(ip_j2, netkey), PAIR_FOUND_QUEUED);
    uplink(ip_j2, 0x201, RELAY_HDR_LEN - 1u);
    uint8_t out[RELAY_MSG_MAX];
    CHECK_EQ(q_peek(NULL, out, sizeof out), RELAY_HDR_LEN - 1u);
    send_full = true; /* a deliver() of it would fail: it stays at the head */
    pass();
    CHECK_EQ(n_onhold, 0);
    CHECK_EQ(q.tail - q.head, 1u);
    q.head++; /* taken out by hand: deliver() checks for a full header */
    send_full = false;
    reset();
}

int main(void) {
    uplink_hold_init(&hold);
    test_single_joiner();
    test_second_copy_gives_way();
    test_held_second_copy_waits();
    test_two_joiners();
    test_server_silent();
    test_cap_hold_full();
    test_head_waits_then_sent();
    test_head_keeps_its_time();
    test_send_full();
    test_no_session();
    test_short();
    return TEST_REPORT("test_uplink_hold");
}
