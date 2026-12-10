#ifndef UPLINK_HOLD_H
#define UPLINK_HOLD_H

/* Uplinks of a joiner held back until its joiner report has gone (#41
 * review L1, #62 review L-a). Hardware independent, net task only
 * (src/session.c relay_uplinks(); tests/host/test_uplink_hold.c).
 *
 * Why: tanoclo refuses a device's auth request that comes before the
 * device's joiner report (POST found, src/pair_found.h; docs/server-api.md
 * "Joiner report"), so a joiner's uplinks wait while its report's first
 * copy has not been sent (the caller says which devices, held()).
 *
 * How (#62 review L-a): only the held device's uplinks wait. The radio
 * task's uplink queue is a FIFO (src/msgq.h), so an uplink of a held
 * device at its head is moved aside, into this hold, and the uplinks
 * behind it, of other devices, go on to the server at once. A device's
 * uplinks keep their order: while it has uplinks in the hold, its next
 * ones go into the hold behind them. Every uplink is held at most
 * UPLINK_HOLD_MS, counted from when it first waited, then it goes whether
 * or not the report went (the server may be silent for up to 93 s per
 * copy, src/pair_found.h, and the auth request then simply comes first,
 * as before #41). If the hold has no room for the next uplink of a held
 * device, that one waits at the queue's head, and every uplink behind it
 * with it, again at most UPLINK_HOLD_MS. So no uplink waits more than
 * twice UPLINK_HOLD_MS: once behind a blocked head, once in the hold [I].
 *
 * Without a session the caller's held() says false: whatever the hold
 * has goes to deliver() at once, which drops it as any uplink without a
 * session (src/session.c). */

#include "relay.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The longest any one uplink is held (#62 review L-a: about 10 s). A
 * report's first copy normally goes within one pass of the 2.04 and is
 * answered within a few milliseconds (capture B, B1) [V]; 10 s covers a
 * slow answer to another joiner's first copy in flight (RFC 7252 resends
 * after 2-3 s and 6-9 s) and is short against the device's CoAP retries
 * of its auth request [I]. */
#define UPLINK_HOLD_MS 10000u
/* Each held uplink: 2-byte length, 4-byte time it first waited, the
 * message (28-byte frame header and CoAP, src/relay.h). */
#define UPLINK_HOLD_ENTRY 6u
/* Room for the largest uplink, and for a few of the usual ones (a
 * joiner's auth request is about 100 bytes [I]). */
#define UPLINK_HOLD_BYTES 1536u
_Static_assert(UPLINK_HOLD_BYTES >= UPLINK_HOLD_ENTRY + RELAY_MSG_MAX, "the largest uplink fits");
_Static_assert(RELAY_MSG_MAX <= 0xFFFFu, "a length of two bytes");
/* The uplink's source in its frame header: the device's link-local address
 * (src/relay.h relay_frame_header(), the one its joiner report carries). */
#define UPLINK_HOLD_SRC 3u
_Static_assert(UPLINK_HOLD_SRC + 16u <= RELAY_HDR_LEN, "the address is in the header");

struct uplink_hold {
    uint8_t  buf[UPLINK_HOLD_BYTES];
    size_t   used;
    bool     head_waits;             /* the queue's head, a held device's, found no room here */
    uint32_t head_t0;                /* since when */
    uint32_t held, released, capped; /* since boot: moved aside; handed on from here or the head */
};

/* How an uplink that was held goes on. */
struct uplink_hold_rel {
    uint32_t held_ms; /* how long it waited */
    bool     capped;  /* UPLINK_HOLD_MS reached while its device was still held */
};

/* The caller's side (src/session.c). */
struct uplink_hold_io {
    void *ctx;
    /* The queue's oldest uplink copied to out (cap bytes), 0 if none; it
     * stays queued until pop(). */
    size_t (*peek)(void *ctx, uint8_t *out, size_t cap);
    void (*pop)(void *ctx);
    /* The device at ipv6 has a joiner report whose first copy has not
     * gone: its uplinks are held. */
    bool (*held)(void *ctx, const uint8_t ipv6[16]);
    /* One uplink goes on (to the server, or dropped without a session):
     * false if it cannot go now (the send queue is full); it is then kept
     * where it is, in order, and offered again on the next run. rel: NULL
     * for an uplink that was never held. */
    bool (*deliver)(void *ctx, const uint8_t *msg, size_t n, const struct uplink_hold_rel *rel);
    /* An uplink was moved into the hold (for the log). */
    void (*on_hold)(void *ctx, const uint8_t *msg, size_t n);
};

void uplink_hold_init(struct uplink_hold *h);

/* One pass, net task: first the held uplinks whose device is no longer
 * held, or that have waited UPLINK_HOLD_MS, in order; then the queue,
 * oldest first, each uplink handed on, moved aside or (no room aside)
 * left waiting at the head. buf (cap at least RELAY_MSG_MAX) takes the
 * queue's head. Stops at the first deliver() that fails. */
void uplink_hold_run(struct uplink_hold          *h,
                     const struct uplink_hold_io *io,
                     uint8_t                     *buf,
                     size_t                       cap,
                     uint32_t                     now_ms);

/* Uplinks in the hold now. */
unsigned uplink_hold_count(const struct uplink_hold *h);

#endif
