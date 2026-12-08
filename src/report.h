#ifndef REPORT_H
#define REPORT_H

/* The bridge's own reports to the server (#59, owner decision 4,
 * 2026-12-08: the stock bridge's own uplinks, staged; this stage: act,
 * neighbors and err). Hardware independent: the neighbour table, when each
 * report is due, its bytes, the Block1 transfer and the reading of the
 * answers (tests/host/test_report.c); src/session.c feeds it and sends.
 *
 * What the stock bridge sends (P8.2 capture A sections 2, 3, 8, capture B
 * B1; docs/server-api.md "Stock bridge behaviour") [V], every one a CON
 * PUT to d/<the bridge's serial>/<name> with option 12 = 42 and option
 * 2048, TLVs of a 2-byte ID, a 1-byte length and the value:
 *   neighbors  Block1 (option 27) = 0x02 (block 0, M 0, 64 bytes); 0x01d0
 *              (16 bytes) the bridge's own fe80 address, then per
 *              neighbour 0x01d1 (19 bytes) holding 0x01d2 (16 bytes) its
 *              address. Right after the login, then every 10 s for 80 s
 *              (9 reports) and once more 40 s later; 10 s after a device
 *              joined (21:21:04), then every 10 s.
 *   act        0x01fc (1 byte): 1 when a pairing window opened, 0 when it
 *              closed (3.1 s and 3.6 s after the server's request).
 *   err        0x01a3 (u32, big-endian): 0 right after the login; 2
 *              (bit 1) about 3 min after a boot with no device, back to 0
 *              when a device joined; 0x00200002 (bit 21 too) in the first
 *              report after a reconnect, then 2 again 5 s later.
 * Ours [I] where stock was not seen:
 *   - The token stays ours, 4 random bytes (stock: TKL 0; owner decision
 *     7), the same for every block of one transfer (tanoclo reassembles
 *     Block1 by address and token, lib/message-router/index.js:580).
 *   - The neighbour table: every device address seen as the source of a
 *     relayed uplink or in a joiner report (fe80:: + its interface
 *     identifier, the address tanoclo keys it by); a device not heard for
 *     REPORT_NBR_EXPIRE_MS leaves it; when full, the one heard longest ago
 *     makes room. A change (a device added or gone) starts a new run of
 *     neighbors reports 10 s later; every login starts one at once (ours
 *     logs in again on every connection; stock reuses its token over a
 *     reconnect and sent no neighbors then).
 *   - More neighbours than fit 64 bytes (two): more Block1 blocks, each
 *     sent after the server's 2.31 to the one before (RFC 7959 2.3); stock
 *     with three or more devices was not seen.
 *   - err bit 1: no device in the table for REPORT_ERR_GRACE_MS (since
 *     boot, or since the table became empty). Bit 21: in the first err
 *     report of every session but the first since boot. err goes at every
 *     login and whenever its value changes, at least REPORT_ERR_GAP_MS
 *     after the last one.
 *   - act at every change of the window state; an unanswered or
 *     interrupted one goes again in the next session. None at a login
 *     while the state is the one last reported (stock sent act at one of
 *     two boots).
 *   - One report in flight at a time, retransmitted as RFC 7252 4.2 (the
 *     joiner report's schedule, src/pair_found.h); any answer ends it, a
 *     refusal included (logged); after 5 unanswered sends it is given up.
 *     A session's end drops the report in flight; what was due stays due.
 *
 * What tanoclo does with them [D] (ws-server/lib/handlers/path-classifier.js
 * routes by path segment, lib/message-router/index.js:621-760):
 *   neighbors  handleDeviceNeighbors(): 2.04 with Block1 echoed; parses
 *              0x01d0 and 0x01d1/0x01d2 and stores them as the bridge row's
 *              neighbor_data (lib/handlers/device-handlers.js:345-425,
 *              lib/db-devices.js:318-335). A block with M 1: 2.31 with
 *              Block1, reassembled by address and token (index.js:576-631).
 *   act        handleDeviceActuator(): 2.04; 0x01fc stored as the bridge
 *              row's in_pairing_mode (device-handlers.js:43-80,
 *              db-devices.js:167).
 *   err        handleDeviceError(): 2.04; 0x01a3 stored as field_01a3 and
 *              passed to the mesh recovery (device-handlers.js:236-290). */

#include "coap.h"
#include "pair_found.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define REPORT_NBR_MAX       16u
#define REPORT_NBR_EXPIRE_MS 3600000u /* 1 h; the spare reports about every 12 min [I] */

#define REPORT_FID_SELF    0x01d0u
#define REPORT_FID_NBR     0x01d1u
#define REPORT_FID_NBR_IP6 0x01d2u
#define REPORT_FID_ACT     0x01fcu
#define REPORT_FID_ERR     0x01a3u

#define REPORT_ERR_NO_DEVICE (1u << 1)
#define REPORT_ERR_RECONNECT (1u << 21)
#define REPORT_ERR_GRACE_MS  180000u
#define REPORT_ERR_GAP_MS    5000u

/* The neighbors run: reports at these seconds after its start. */
#define REPORT_RUN_LEN 10u
/* A change's run starts with its second slot (10 s), a login's with the
 * first (0 s). */
#define REPORT_RUN_CHANGE_SLOT 1u

#define REPORT_BLOCK_SZX   2u /* 64-byte blocks, as stock's 0x02 */
#define REPORT_BLOCK       64u
#define REPORT_TOKEN_LEN   4u
#define REPORT_SESSION_LEN 8u
/* 0x01d0 and REPORT_NBR_MAX of 0x01d1. */
#define REPORT_NBR_PAYLOAD_MAX (19u + 22u * REPORT_NBR_MAX)
/* Header 4, token 4, Uri-Path "d" 2, the serial 2 + 16, "neighbors" 10,
 * option 12 2, Block1 3, option 2048 11, marker 1, a block of 64: 119. */
#define REPORT_COAP_MAX 120u

enum report_kind {
    REPORT_NONE,
    REPORT_NEIGHBORS,
    REPORT_ACT,
    REPORT_ERR,
};

struct report_nbr {
    uint8_t  ipv6[16];
    uint32_t heard_ms;
    bool     used;
};

struct report {
    struct report_nbr nbr[REPORT_NBR_MAX];
    unsigned          nbr_n;
    uint32_t          empty_since_ms;

    bool     ready, had_session;
    bool     run;
    uint32_t run_t0;
    unsigned run_slot;

    bool act_now, act_told;

    uint32_t err_told, err_extra, err_not_before;
    bool     err_force;

    /* The report in flight (or, for neighbors, the transfer). */
    enum report_kind     kind;
    struct pair_found_tx tx;
    uint32_t             value;
    unsigned             nbrs;
    uint8_t              token[REPORT_TOKEN_LEN];
    uint8_t              payload[REPORT_NBR_PAYLOAD_MAX];
    size_t               plen;
    uint32_t             block;
    bool                 next_block; /* the 2.31 came: the next block is due */
    uint8_t              msg[REPORT_COAP_MAX];
    size_t               msg_len;
};

/* What a poll or an answer did, for the caller's log line. */
struct report_out {
    enum report_kind kind;
    uint16_t         mid;
    uint8_t          code;  /* the answer's (report_answer()) */
    uint32_t         value; /* act: 0/1; err: the flags */
    unsigned         nbrs;  /* neighbors: devices in it */
    uint32_t         block, blocks;
    unsigned         sends;
    uint32_t         ms;   /* since the block's first send */
    bool             done; /* the report (all its blocks) is over */
};

/* Boot. now_ms: the millisecond clock (wrap-safe for spans under 24 days). */
void report_init(struct report *r, uint32_t now_ms);

/* A device at ipv6 (link-local) was heard: a relayed uplink's source, or a
 * joiner report. */
void report_heard(struct report *r, const uint8_t ipv6[16], uint32_t now_ms);
/* The pairing window's state now. */
void report_pairing(struct report *r, bool open);
/* The session became ready (after the login), or ended. */
void report_session(struct report *r, bool ready, uint32_t now_ms);

/* The bytes and context of the next request. */
struct report_ctx {
    const char    *serial;  /* the bridge's, a Uri-Path segment */
    const uint8_t *own;     /* the bridge's fe80 address, 16 bytes */
    const uint8_t *session; /* option 2048, REPORT_SESSION_LEN bytes; NULL: none */
    uint16_t      *mid;     /* the next Message ID; advanced when one is used */
    uint32_t (*rnd)(void);  /* random numbers (a new token, the first timeout), only
                             * called when a request is built */
};

enum report_do {
    REPORT_IDLE,    /* nothing to send now */
    REPORT_SEND,    /* send r->msg (r->msg_len bytes): a new request */
    REPORT_RESEND,  /* send r->msg again (the same Message ID) */
    REPORT_GIVE_UP, /* the request in flight got no answer: dropped (out says which) */
};

/* Expires neighbours and, while the session is ready, says what to send.
 * A send that fails is not repeated at once: the retransmission covers
 * it. */
enum report_do
report_poll(struct report *r, const struct report_ctx *c, uint32_t now_ms, struct report_out *out);

/* m (for the bridge's own address) answers the request in flight: an ACK
 * with its Message ID and token, an empty ACK or a Reset with its Message
 * ID. Then true, and out says what it ended. */
bool report_answer(struct report         *r,
                   const struct coap_msg *m,
                   uint32_t               now_ms,
                   struct report_out     *out);

/* err's value now (bit 1 only; bit 21 is added to the report itself). */
uint32_t report_err_now(const struct report *r, uint32_t now_ms);

/* The run's slots, seconds after its start (stock: 0, 10, ..., 80, 120). */
extern const uint16_t report_run_s[REPORT_RUN_LEN];

/* Request bytes, for the tests and report_poll(). PUT d/<serial>/<name>,
 * token, option 12 = 42, Block1 (neighbors only), option 2048 if session,
 * payload. Its length, or 0 if it does not fit cap. */
size_t report_build(uint8_t       *out,
                    size_t         cap,
                    uint16_t       mid,
                    const uint8_t  token[REPORT_TOKEN_LEN],
                    const char    *serial,
                    const char    *name,
                    bool           block1,
                    uint32_t       num,
                    bool           more,
                    const uint8_t *session,
                    const uint8_t *payload,
                    size_t         plen);

/* The neighbors payload: 0x01d0 own, then 0x01d1 { 0x01d2 address } per
 * neighbour in the table. Its length; *n: the neighbours in it. */
size_t report_neighbors_payload(const struct report *r,
                                const uint8_t        own[16],
                                uint8_t              out[REPORT_NBR_PAYLOAD_MAX],
                                unsigned            *n);

#endif
