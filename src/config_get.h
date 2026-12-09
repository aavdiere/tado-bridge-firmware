#ifndef CONFIG_GET_H
#define CONFIG_GET_H

/* GET d/<IB>/config, the bridge's own config request (#59, owner decision
 * 2026-12-09): the request bytes, the Block2 transfer of the answer and the
 * text of its TLVs for the log. Hardware independent
 * (tests/host/test_report.c); src/report.c schedules it among the other own
 * uplinks, src/session.c sends it, stores the ETag (src/etag.h) and logs.
 *
 * LOG ONLY. The owner's decision is to log the config's TLVs and never act
 * on any of them; in particular 0x016a (the stock bridge's RF channel,
 * which stock applies to the radio) must never retune ours (CLAUDE.md
 * channel rules, docs/test-bench.md). So the TLVs leave this module only as
 * text (config_get_tlv_line()): nothing here returns a TLV's value, and
 * this module and src/report.c call no radio, channel, network or storage
 * code (test_config_isolation.sh checks their objects' undefined symbols
 * against a short list). The only things the transfer hands on are its
 * outcome and the answer's ETag, an opaque value the server compares.
 *
 * What the stock bridge does [D] (the P8.2 research notes,
 * ~/ib01-backups/p82/parity-docs/uplink-tlvs.md section 3, outside git;
 * capture A [V]): CON GET d/<serial>/config with option 12 = 42, option
 * 2048, Block2 0x03 (NUM 0, M 0, SZX 3: 128-byte blocks) and its stored
 * ETag as option 4 if it has one; right after fw/state in the start burst;
 * again when no config was processed since the boot, when the last transfer
 * failed, and 3600 s after a good one. Answers: 2.03 nothing changes; 2.05
 * the blocks go to its TLV parser and after the last one the answer's ETag
 * is stored; 4.01 and 5.xx ignored; any other 4.xx clears the ETag.
 *
 * What tanoclo does [D] (ws-server/lib/handlers/device-handlers.js:85-123,
 * lib/handlers/coap-helpers.js:86-180): 4.04 for a serial it does not know,
 * 5.04 if the bridge was not seen in 20 min (lib/db-devices.js
 * isDeviceAlive()), else the config TLVs (lib/db-utils.js
 * buildDeviceConfigTLV()) with sendCoAPWithBlock2(): 2.03 with the ETag
 * and Block2 (0, 0, SZX asked) when the request's ETag (at most 8 bytes)
 * equals its own and NUM is 0; else 2.05 with the ETag (its own, or the
 * first 8 bytes of the payload's MD5), Block2 (NUM, M, SZX asked) and the
 * block. A later block is a new GET with Block2 NUM n; tanoclo keeps the
 * payload of block 0 for 60 s per address and path. With no payload: 2.03
 * without options.
 *
 * Ours [I] where stock was not seen:
 *   - The token is ours, 4 random bytes, the same for every block of one
 *     transfer; each block request has a new Message ID.
 *   - The ETag goes with block 0 only (RFC 7959 2.4: a later block's
 *     request asks for that block of the representation; tanoclo answers
 *     2.03 only to NUM 0).
 *   - A server may answer with smaller blocks than asked (RFC 7959 2.4):
 *     block 0's size is kept for the rest; a larger one, a NUM other than
 *     the one asked, a block shorter than its size with M set, a size
 *     change after block 0, an ETag that changes between blocks, a config
 *     larger than CONFIG_GET_BODY_MAX: the transfer failed (nothing kept).
 *     An answer to an older block request (an old Message ID) is not taken
 *     (src/report.c matches the Message ID and token).
 *   - A 2.05 without Block2 to block 0 is the whole config.
 *   - An empty ACK (a separate answer would follow), a Reset, a 2.03 to a
 *     later block, any other code: the transfer failed.
 *   - An ETag option of 0 or more than 8 bytes (RFC 7252 5.10.6 allows 1 to
 *     8) is taken as none: nothing is stored. */

#include "coap.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CONFIG_GET_SZX       3u /* Block2 0x03 as stock: 128-byte blocks */
#define CONFIG_GET_ETAG_MAX  8u /* RFC 7252 5.10.6 */
#define CONFIG_GET_TOKEN_LEN 4u
#define CONFIG_GET_SESSION   8u /* option 2048 */
/* The longest config kept: four of stock's blocks. Stock's cloud sent 20
 * bytes, tanoclo about 60 to 90 for a bridge (capture A, lib/db-utils.js
 * buildDeviceConfigTLV()) [I]. */
#define CONFIG_GET_BODY_MAX 512u
/* Header 4, token 4, ETag 1 + 8, Uri-Path "d" 2, the serial 2 + 16,
 * "config" 7, option 12 2, Block2 2 + 1, option 2048 3 + 8: 60. */
#define CONFIG_GET_COAP_MAX 64u

struct config_get {
    uint32_t    num;    /* the block asked for */
    unsigned    szx;    /* its size, 2^(szx + 4) bytes */
    uint32_t    blocks; /* blocks taken */
    size_t      len;    /* config bytes taken */
    uint8_t     etag[CONFIG_GET_ETAG_MAX];
    uint8_t     etag_len; /* block 0's ETag; 0: none, or not 1 to 8 bytes */
    const char *why;      /* CONFIG_GET_BAD: what was wrong, for the log */
    uint8_t     body[CONFIG_GET_BODY_MAX];
};

enum config_get_rc {
    CONFIG_GET_NEXT,    /* a block with M: ask for block g->num (size g->szx) next */
    CONFIG_GET_VALID,   /* 2.03: the config the server has is the one of our ETag */
    CONFIG_GET_CONTENT, /* 2.05, all of it: g->body (g->len bytes), its ETag g->etag */
    CONFIG_GET_CLEAR,   /* 4.xx other than 4.01: forget the ETag (failed) */
    CONFIG_GET_IGNORED, /* 4.01 or 5.xx: the ETag stays (failed) */
    CONFIG_GET_BAD,     /* anything else (g->why): the ETag stays (failed) */
};

/* A new transfer: block 0, CONFIG_GET_SZX. */
void config_get_begin(struct config_get *g);

/* The request for block num of size szx: CON GET d/<serial>/config, token,
 * ETag (etag_len 1..8; 0 for none), option 12 = 42, Block2 (num, 0, szx),
 * option 2048 (session, CONFIG_GET_SESSION bytes; NULL for none). Its
 * length, or 0 if it does not fit cap. */
size_t config_get_build(uint8_t       *out,
                        size_t         cap,
                        uint16_t       mid,
                        const uint8_t  token[CONFIG_GET_TOKEN_LEN],
                        const char    *serial,
                        const uint8_t *etag,
                        size_t         etag_len,
                        uint32_t       num,
                        unsigned       szx,
                        const uint8_t *session);

/* m answers the request for block g->num (the caller matched its Message
 * ID and token). */
enum config_get_rc config_get_answer(struct config_get *g, const struct coap_msg *m);

/* The next TLV of a whole config (CONFIG_GET_CONTENT) as one log line,
 * starting at *pos (0 for the first); false after the last. A TLV that
 * runs past the end gives one line saying so, and is the last. The known
 * ones with their value (unsigned, big-endian, 1 to 4 bytes), the others
 * by ID and length only. */
bool config_get_tlv_line(const struct config_get *g, size_t *pos, char *out, size_t cap);

#endif
