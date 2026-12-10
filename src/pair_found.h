#ifndef PAIR_FOUND_H
#define PAIR_FOUND_H

/* The joiner report (#41; owner decision 2026-11-20, docs/open-questions.md
 * row 28a): after a device has taken the network key (the target's 2.04
 * to d/pair, LINK_RX_PAIRED, src/pair.h), the bridge tells the server with
 * CON POST d/I/IB0000FT0100<digits>/pair/found, the stock bridge's URI
 * (P8.2 capture B, #55; #59), so that the device gets its `devices` row
 * without manual work. As stock since #59 (owner decision 3, 2026-12-08):
 * options Uri-Path, 12 = 42, 2048; payload 05 10 <the device's IPv6
 * address> 06 10 <the network key it was handed> (36 bytes; one-byte tags
 * and lengths); and a second copy of the report, with a new Message ID,
 * 10 s after the first (capture B, B1: both answered 2.03) [V]. Our 4-byte
 * CoAP token stays (stock: TKL 0; owner decision 7). The key is the one
 * the pairing window handed out (pair_net_key()); a 2.04 that comes after
 * its window closed is reported without it (05 10 only), never with
 * another key. Hardware independent:
 * the queue from the radio task to the net task, the request's bytes, the
 * reading of the answer and the retransmission schedule
 * (tests/host/test_pair_found.c). src/link.c posts, src/session.c sends.
 *
 * What tanoclo does with it (docs/server-api.md "Joiner report"):
 * tanoclo/ws-server/lib/handlers/path-classifier.js:59 routes any path with
 * a segment "found" (and none of the keywords tested before it; the stock
 * URI above classifies as pair_found, run against the classifier, and
 * tanoclo answered the stock bridge's report 2.03, capture B) to
 * handlePairFound() (lib/handlers.js:158-212), which takes the 16 bytes
 * after the first 05 10 in the payload as the joiner's address and answers
 * with a piggybacked ACK: 2.05 with 06 10 <16-byte factory key> if a
 * `devices` row has that address and a factory key, else 2.03 [D]. The
 * stock bridge asks this before d/pair, to wrap the network key in the
 * factory key (TLV 0x07, tanoclo/docs/pairing.md:11-14, 41-42) [I]; we
 * hand the key over in plaintext (TLV 0x12) and send the report after the
 * device has paired, so a factory key in the answer is not used (and never
 * logged). Upstream tanoclo creates no row from the report; the local
 * patch bench/found-register in ../tanoclo does (lib/joiner-registry.js):
 * the device's own auth request from that address, with its serial, then
 * creates the row.
 *
 * The address is the one the device's uplinks carry in the frame header
 * (src/relay.c, relay_uplink(): link-local, from the 2.04's own source),
 * which is the one tanoclo keys the device by.
 *
 * Not kept across a restart: the queue is RAM only, as the window and its
 * copy of the network key are. A report lost to a restart before it was
 * answered means the device is registered by hand, as before #41.
 *
 * The network key goes to the server in plaintext inside the TLS session,
 * as stock sends it; tanoclo logs the payload in hex at info level
 * (lib/handlers.js:172, PAIR_FOUND received ... payloadHex) [D]. The
 * bridge never logs it; the queue slot and the request bytes are wiped
 * once the report is done. */

#include "coap.h"
#include "pair_remote.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PAIR_FOUND_TAG_IPV6    0x05u /* tanoclo lib/handlers.js:177-185 */
#define PAIR_FOUND_TAG_KEY     0x06u /* tanoclo lib/handlers.js:197-203; stock's found (B1) */
#define PAIR_FOUND_KEY_LEN     16u
#define PAIR_FOUND_PAYLOAD_MAX 36u /* 05 10 <address> 06 10 <key> */
#define PAIR_FOUND_TOKEN_LEN   4u
#define PAIR_FOUND_SESSION_LEN 8u
/* The second copy of a report, this long after the first one's send
 * (stock: 10.0 s, capture B, B1) [V]. */
#define PAIR_FOUND_AGAIN_MS 10000u
/* Header 4, token 4, Uri-Path "d" 2, "I" 2, the segment 2 + up to
 * PAIR_REMOTE_SEGMENT_MAX (28), "pair" 5, "found" 6, option 12 of one
 * byte 2, option 2048 of 8 bytes 11, marker 1, payload 36: 103 (97 for
 * an IB serial of 12). */
#define PAIR_FOUND_COAP_MAX                                                                       \
    (4u + PAIR_FOUND_TOKEN_LEN + 2u + 2u + 2u + PAIR_REMOTE_SEGMENT_MAX + 5u + 6u + 2u + 11u + 1u \
     + PAIR_FOUND_PAYLOAD_MAX)

/* One report: the device's address and, if the window still had it, the
 * network key it was handed. */
struct pair_found_report {
    uint8_t ipv6[16];
    uint8_t key[PAIR_FOUND_KEY_LEN];
    bool    has_key;
};

/* --- Queue, radio task (poster) to net task (sender) ------------------------ */
/* Single producer, single consumer, no lock and no critical section: the
 * radio task's ACK interrupt is never masked, and neither side waits. */
/* 8 since #62 (4 before, one named device): any device may pair in a
 * window, one after another (about 10 s apart at best [I]); a report
 * stays here until its first copy is answered (then it waits among the
 * second copies, below), longer while the session is down. 8 slots of 33
 * bytes. */
#define PAIR_FOUND_QUEUE 8u
_Static_assert((PAIR_FOUND_QUEUE & (PAIR_FOUND_QUEUE - 1u)) == 0u, "a power of two");

enum pair_found_post {
    PAIR_FOUND_QUEUED,
    PAIR_FOUND_ALREADY, /* the same address waits behind the report being sent */
    PAIR_FOUND_FULL,    /* refused, counted (pair_found_full_count()) */
};
/* Radio task. A device at ipv6 has paired; key: the network key it was
 * handed, or NULL if not known (the slot then has none). An address
 * already waiting is not queued twice; the report in flight does not
 * count, so a device that pairs again while its first report is being
 * sent is reported again. The caller wipes its copy of key. */
enum pair_found_post pair_found_post(const uint8_t ipv6[16], const uint8_t *key);
/* Net task. The oldest report, copied to r: it stays first until
 * pair_found_pop(). The caller wipes r after use. */
bool pair_found_peek(struct pair_found_report *r);
/* Net task. Drops the oldest report and wipes its slot. */
void pair_found_pop(void);
/* Any task. Reports refused because the queue was full, since boot. */
uint32_t pair_found_full_count(void);

/* --- Order of the copies, net task (#62 review L1) ---------------------------
 * Several devices may pair a few seconds apart (#62), and tanoclo refuses
 * a device's auth request that comes before its report (#41 review L1,
 * docs/server-api.md "Joiner report"). So every report's first copy goes
 * before any report's second copy: a report whose first copy was answered
 * leaves the queue for the second copies, each due PAIR_FOUND_AGAIN_MS
 * after its first copy's send. One copy is in flight at a time (the
 * caller's business); a second copy gives way to a first copy that
 * becomes due (#62 review L-a): one in flight was sent, so the caller
 * ends it (pair_found_second_done(), never a third copy, #62 delta review
 * L1); one not sent yet stays and goes later. The net task holds back a
 * device's uplinks while its report's first copy has not been sent
 * (pair_found_unsent(), src/uplink_hold.h, at most UPLINK_HOLD_MS each). */
#define PAIR_FOUND_SECONDS PAIR_FOUND_QUEUE

enum pair_found_next {
    PAIR_FOUND_NEXT_NONE,   /* nothing to send now */
    PAIR_FOUND_NEXT_FIRST,  /* the queue's oldest report (pair_found_peek()): its first copy */
    PAIR_FOUND_NEXT_SECOND, /* the oldest second copy (pair_found_second_peek()), due */
};
/* Which copy goes next: a first copy while the queue has a report and the
 * second copies have room for it, else the oldest second copy once due. */
enum pair_found_next pair_found_next(uint32_t now_ms);

/* The first copy of the queue's oldest report is over. second: it was
 * answered (not refused), so the report moves to the second copies, due
 * at due_ms (pair_found_next() chose it, so there is room); otherwise it
 * is dropped. Its queue slot is wiped either way. */
void pair_found_first_done(bool second, uint32_t due_ms);

/* The oldest second copy, copied to r (the caller wipes r): false if none. */
bool pair_found_second_peek(struct pair_found_report *r);
/* Its copy is over (answered or given up): dropped, its entry wiped. */
void pair_found_second_done(void);

/* A report for the device at ipv6 waits for its first copy's send: in the
 * queue, the oldest one excepted if first_sent (its first copy is in
 * flight). While true, the device's uplinks are held back, so that its
 * auth request never reaches the server before its report. */
bool pair_found_unsent(const uint8_t ipv6[16], bool first_sent);

/* --- The request and its answer --------------------------------------------- */
/* CON POST d/I/<the bridge's segment>/pair/found (pair_remote_segment()
 * of serial, the bridge's own), token (PAIR_FOUND_TOKEN_LEN bytes), option
 * 12 = 42, the session token as option 2048 if session is not NULL (as
 * the bridge's other requests, src/session_req.h), payload 05 10 <r's
 * address> and, if r->has_key, 06 10 <r's key>. Returns its length, or 0
 * (and out zeroed) if cap is too small or serial gives no segment. The
 * caller wipes out once the report is done: it holds the key. */
size_t pair_found_build(uint8_t                        *out,
                        size_t                          cap,
                        uint16_t                        mid,
                        const uint8_t                   token[PAIR_FOUND_TOKEN_LEN],
                        const uint8_t                  *session,
                        const char                     *serial,
                        const struct pair_found_report *r);

enum pair_found_answer {
    PAIR_FOUND_ANS_KEY,     /* 2.xx with 06 10 <16 bytes>: tanoclo has a factory key for it */
    PAIR_FOUND_ANS_NO_KEY,  /* 2.xx without it (tanoclo: 2.03; a resent copy: 2.04) */
    PAIR_FOUND_ANS_EMPTY,   /* an empty ACK (code 0.00) */
    PAIR_FOUND_ANS_REFUSED, /* 4.xx, 5.xx, or a Reset */
};
/* What an answer that pair_found_tx_match() took says. */
enum pair_found_answer pair_found_answer(const struct coap_msg *m);

/* --- Retransmission (RFC 7252 4.2, 4.8) -------------------------------------- */
/* ACK_TIMEOUT 2 s, ACK_RANDOM_FACTOR 1.5, MAX_RETRANSMIT 4: sends at 0, T,
 * 3T, 7T and 15T, given up at 31T, T 2-3 s (62-93 s, MAX_TRANSMIT_WAIT). */
#define PAIR_FOUND_ACK_TIMEOUT_MS 2000u
#define PAIR_FOUND_SENDS          5u

struct pair_found_tx {
    bool     active;
    uint16_t mid;
    uint8_t  token[PAIR_FOUND_TOKEN_LEN];
    uint8_t  sends; /* sent so far, the first included */
    uint32_t first_ms, last_ms, timeout_ms;
};

/* The first send of a request with mid and token went (or was tried) at
 * now_ms; rnd: a random number for the first timeout. */
void pair_found_tx_start(struct pair_found_tx *tx,
                         uint16_t              mid,
                         const uint8_t         token[PAIR_FOUND_TOKEN_LEN],
                         uint32_t              now_ms,
                         uint32_t              rnd);

enum pair_found_due {
    PAIR_FOUND_WAIT,    /* nothing to do yet (or no request active) */
    PAIR_FOUND_RESEND,  /* send the same bytes again now (counted) */
    PAIR_FOUND_GIVE_UP, /* PAIR_FOUND_SENDS sent, the last timed out: tx is no longer active */
};
enum pair_found_due pair_found_tx_due(struct pair_found_tx *tx, uint32_t now_ms);

/* m answers the active request: an ACK with its Message ID and token, or
 * an empty ACK or a Reset with its Message ID (they carry no token). */
bool pair_found_tx_match(const struct pair_found_tx *tx, const struct coap_msg *m);

#endif
