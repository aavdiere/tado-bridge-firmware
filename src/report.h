#ifndef REPORT_H
#define REPORT_H

/* The bridge's own reports to the server (#59, owner decision 4,
 * 2026-12-08: the stock bridge's own uplinks, staged; act, neighbors and
 * err, then fw/state, sen and GET config, owner decisions 2026-12-09). The
 * config request's bytes, its Block2 transfer and the text of its TLVs are
 * src/config_get.h (log only: nothing acts on a config TLV). Hardware
 * independent: the neighbour table, when each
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
 *   fw/state   0x01a0 = 8, 0x003a (u16), 0x003b (u8), 0x0035 (u16),
 *              0x0039 (u16), 0x0036 (u8), 0x003c (u8), 0x0210 (7 ASCII
 *              hex digits), 0x0180 (u8), 0x014c = 1, in this order; right
 *              after neighbors in the start burst after every boot, none
 *              after a reconnect without a reboot (capture A sections 2,
 *              3, 8). From the stock image [D] (parity-docs
 *              uplink-tlvs.md section 1): versions are major << 6 | minor;
 *              0x003a/0x003b the running image and its status, 0x0035/
 *              0x0036 the slot at external 0x000000, 0x0039/0x003c the
 *              slot at 0x080000; status bits 0 pending, 1 image, 2 active,
 *              3 confirmed; 0x0210 the first 7 characters of its git hash;
 *              0x0180 the reset cause (2 IWDG, 4 software, 0 else); 0x014c
 *              only until the first 2.xx answer since the boot. Sent while
 *              no 2.xx came since the boot (at each session start), and
 *              when a field changes.
 *   sen        0x0160 = 2, a constant in the bridge [D]: at the first
 *              session after the boot, then (900 + uptime mod 300) s after
 *              each send, at the next session if none is up [D, V 16.4
 *              min apart].
 *   config     GET (src/config_get.h): right after fw/state in the start
 *              burst; again while no config was processed since the boot,
 *              after a failed transfer, and 3600 s after a good one [D].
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
 *   - fw/state with our own values (owner decision 1, 2026-12-09):
 *     versions REPORT_FW_MAJOR << 6 plus our FW_VERSION (report_fw_version()),
 *     a major stock never uses (stock: 60 and 92); 0x0035/0x0036 our
 *     candidate slot and 0x0039/0x003c our previous slot (the same
 *     external addresses as stock's two slots), 0 and 0 when the slot holds
 *     no valid header; the status bits as report_fw_from() sets them;
 *     0x0210 our build id (src/build_id.h); 0x0180 from RCC_CSR as stock.
 *     Not sent before the update task has read the boot state and the
 *     slot headers (report_fw.known).
 *   - Order in a burst: neighbors, fw/state, GET config, sen, act, err, as
 *     stock.
 *   - GET config: not before the ETag is known (report_ctx.etag; the radio
 *     task loads it from the flash at boot, src/etag.h). Due at the first
 *     session after the boot, at a session start while no config was
 *     processed since the boot or the last transfer failed, 3600 s after a
 *     good one (2.03, or all blocks of a 2.05), and REPORT_CFG_RETRY_MIN_S
 *     after a failed one, doubling up to REPORT_CFG_EVERY_S (stock's wait
 *     after a failure is not known: its check runs when its timer is not
 *     running [D]). Cut off by a session's end: again in the next session.
 *     The answer's ETag goes back to the caller (report_out.etag_do), which
 *     stores it; the TLVs only to the log.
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
 *              passed to the mesh recovery (device-handlers.js:236-290).
 *   fw/state   handleDeviceFirmware(): 2.04; updateDeviceFirmware() stores
 *              0x003a as current_fw_version, 0x0035/0x0039 formatted
 *              v >> 6 . v & 63, 0x0210 as fw_build_id, the rest raw
 *              (device-handlers.js:322-341, db-devices.js:187-218).
 *   sen        handleSensorData(): 2.04, and nothing stored for an IB
 *              serial (telemetry-handlers.js:28-50). */

#include "coap.h"
#include "config_get.h"
#include "pair_found.h"

struct fwupd_info; /* src/fwupd.h */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define REPORT_NBR_MAX       64u      /* owner decision 2026-12-10: 64 devices (#61) */
#define REPORT_NBR_EXPIRE_MS 3600000u /* 1 h; the spare reports about every 12 min [I] */

#define REPORT_FID_SELF    0x01d0u
#define REPORT_FID_NBR     0x01d1u
#define REPORT_FID_NBR_IP6 0x01d2u
#define REPORT_FID_ACT     0x01fcu
#define REPORT_FID_ERR     0x01a3u

#define REPORT_FID_FW_TYPE    0x01a0u
#define REPORT_FID_FW_RUN     0x003au
#define REPORT_FID_FW_RUN_ST  0x003bu
#define REPORT_FID_FW_CAND    0x0035u
#define REPORT_FID_FW_CAND_ST 0x0036u
#define REPORT_FID_FW_PREV    0x0039u
#define REPORT_FID_FW_PREV_ST 0x003cu
#define REPORT_FID_FW_BUILD   0x0210u
#define REPORT_FID_FW_RESET   0x0180u
#define REPORT_FID_FW_FIRST   0x014cu
#define REPORT_FID_SEN        0x0160u

#define REPORT_FW_TYPE 8u /* 0x01a0: stock's constant */
/* Our versions' major (owner decision 2026-12-10, was 1000): stock uses 60
 * and 92, and the stock formatter prints any version >= 0xa00 as
 * major.minor. The tado app read 1000.0 = 0xfa00 as the signed 16-bit
 * number -1536, so every version stays <= 0x7fff: 256.0 = 0x4000. */
#define REPORT_FW_MAJOR        256u
#define REPORT_FW_BUILD_LEN    7u
#define REPORT_FW_ST_PENDING   (1u << 0)
#define REPORT_FW_ST_IMAGE     (1u << 1)
#define REPORT_FW_ST_ACTIVE    (1u << 2)
#define REPORT_FW_ST_CONFIRMED (1u << 3)
/* The fw/state payload: 4 + 5 + 4 + 5 + 5 + 4 + 4 + 10 + 4 + 4 bytes. */
#define REPORT_FW_PAYLOAD_MAX 49u

#define REPORT_SEN_VALUE    2u
#define REPORT_SEN_BASE_S   900u
#define REPORT_SEN_SPREAD_S 300u

/* GET config: again this long after a good transfer (stock's timer [D]),
 * and after a failed one first REPORT_CFG_RETRY_MIN_S, doubling up to
 * REPORT_CFG_EVERY_S [I]. */
#define REPORT_CFG_EVERY_S     3600u
#define REPORT_CFG_RETRY_MIN_S 60u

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
 * option 12 2, Block1 4 (delta 15: one extended delta byte, a value of up
 * to two bytes, NUM up to 4095), option 2048 11, marker 1, a block of 64:
 * 120. */
#define REPORT_COAP_MAX 120u

enum report_kind {
    REPORT_NONE,
    REPORT_NEIGHBORS,
    REPORT_ACT,
    REPORT_ERR,
    REPORT_FW,
    REPORT_SEN,
    REPORT_CONFIG, /* GET d/<serial>/config */
};

/* What to do with the stored config ETag after a GET config (src/etag.h). */
enum report_etag {
    REPORT_ETAG_KEEP,
    REPORT_ETAG_SET,   /* report_out.etag, etag_len (1..8 bytes) */
    REPORT_ETAG_CLEAR, /* the server refused with a 4.xx other than 4.01 */
};

/* The fields of fw/state but 0x01a0 and 0x014c (report_fw_from()). */
struct report_fw {
    bool     known; /* the update task has read the boot state and the slot headers */
    uint16_t run_ver, cand_ver, prev_ver;
    uint8_t  run_st, cand_st, prev_st;
    char     build[REPORT_FW_BUILD_LEN];
    uint8_t  reset;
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

    /* fw/state: the fields now, as last sent (fw_sent) and as last told
     * (a report that ended); fw_acked: a 2.xx came since the boot;
     * fw_login: a session start wants one. */
    struct report_fw fw_now, fw_sent, fw_told;
    bool             fw_told_valid, fw_acked, fw_login, fw_first;

    /* sen: due now; the next one at sen_at (sen_timer). */
    uint32_t boot_ms, sen_at;
    bool     sen_due, sen_timer;

    /* GET config: cfg_ok a config came since the boot (2.03 or a whole
     * 2.05); cfg_failed the last transfer failed; due now (cfg_due) or at
     * cfg_at (cfg_timer); cfg_retry_s the wait after the next failure. The
     * ETag of the request in flight (block 0 carries it), and the
     * transfer. */
    bool              cfg_ok, cfg_failed, cfg_due, cfg_timer;
    uint32_t          cfg_at, cfg_retry_s;
    uint8_t           cfg_etag[CONFIG_GET_ETAG_MAX];
    uint8_t           cfg_etag_len;
    struct config_get cfg;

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
    uint32_t         ms;       /* since the block's first send */
    bool             done;     /* the report (all its blocks) is over */
    struct report_fw fw;       /* fw/state: what it said */
    bool             fw_first; /* fw/state: it carried 0x014c */
    /* GET config: the answer (done), what to do with the stored ETag, the
     * new one, the length of the one the request carried, the config's
     * bytes and blocks taken (blocks above), and what was wrong
     * (CONFIG_GET_BAD). */
    enum config_get_rc cfg;
    enum report_etag   etag_do;
    uint8_t            etag[CONFIG_GET_ETAG_MAX];
    uint8_t            etag_len, etag_sent;
    size_t             cfg_len;
    uint32_t           retry_s; /* GET config failed: again in this many seconds */
    const char        *why;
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
/* The fw/state fields now (report_fw_from()); a change of a known one
 * makes fw/state due. */
void report_fw(struct report *r, const struct report_fw *f);

/* The bytes and context of the next request. */
struct report_ctx {
    const char    *serial;  /* the bridge's, a Uri-Path segment */
    const uint8_t *own;     /* the bridge's fe80 address, 16 bytes */
    const uint8_t *session; /* option 2048, REPORT_SESSION_LEN bytes; NULL: none */
    uint16_t      *mid;     /* the next Message ID; advanced when one is used */
    uint32_t (*rnd)(void);  /* random numbers (a new token, the first timeout), only
                             * called when a request is built */
    /* The stored config ETag (src/etag.h), only called when GET config is
     * due: false while it is not known yet (no GET then); *len 0: none.
     * NULL: no GET config at all. */
    bool (*etag)(uint8_t tag[CONFIG_GET_ETAG_MAX], uint8_t *len);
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

/* A firmware version as fw/state carries it: REPORT_FW_MAJOR << 6 plus
 * fw_version (256.0 for 0, 256.63 for 63, 257.0 for 64), 0x7fff
 * (511.63) above 16383, so the word stays positive as an int16. */
uint16_t report_fw_version(uint32_t fw_version);

/* The fw/state fields from the update task's status (src/fwupd.h), the
 * build id (REPORT_FW_BUILD_LEN characters) and the reset code
 * (watchdog_stock_reset_code()). Our status bits [I]:
 *   running (0x003b): image and active always; confirmed unless it is the
 *     candidate under test (boot state TESTING; no boot state, or any other,
 *     counts as confirmed): 14 confirmed, 6 under test.
 *   a slot (0x0036, 0x003c): 0 without a valid header; else image, plus
 *     confirmed if its image is the running one and that is confirmed, or
 *     the boot state's previous image (it ran, not under test, when it was
 *     saved), or its candidate in state CONFIRMED; plus pending if it is the
 *     candidate of boot state PENDING (installed at the next boot). Never
 *     active: a slot holds a copy, the image runs from internal flash (stock
 *     reported 10 for both its slots, one of them its running image's
 *     source, capture A [V]). */
void report_fw_from(struct report_fw        *f,
                    const struct fwupd_info *in,
                    const char               build[REPORT_FW_BUILD_LEN],
                    uint8_t                  reset);

/* The fw/state payload, in stock's order; 0x014c = 1 if first. Its length. */
size_t report_fw_payload(const struct report_fw *f, bool first, uint8_t out[REPORT_FW_PAYLOAD_MAX]);

/* The neighbors payload: 0x01d0 own, then 0x01d1 { 0x01d2 address } per
 * neighbour in the table. Its length; *n: the neighbours in it. */
size_t report_neighbors_payload(const struct report *r,
                                const uint8_t        own[16],
                                uint8_t              out[REPORT_NBR_PAYLOAD_MAX],
                                unsigned            *n);

#endif
