/* z/extui (#65 step 2): the bridge reads each device's external-UI
 * binding and writes its own where the device holds another or none.
 * Hardware independent, no allocation; tested on the host
 * (tests/host/test_extui.c, tests/host/test_link.c). Radio task only
 * (src/link.c).
 *
 * What z/extui is [D, freedo]: the record list (tag u16 big-endian, length
 * u8, ASCII value of at most 53 bytes; not the telemetry TLV list) that
 * tells a device where to push its own zone state (tag 01d4, "z/s") and
 * measures (tag 01d5, "z/p"); "lid=pzh" names the heating zone kind
 * (freedo tado/build_extui.go:9-50). A device pushes CON PUT z/s?lid=N and
 * z/p?lid=N to those endpoints and shows its sync icon while one stays
 * unanswered (CappyT/freedo#52); the bridge answers pushes to its own
 * context-0 address (src/zone.h). A device that was moved from another
 * bridge holds that bridge's address, so its pushes go nowhere: the
 * reason for this module. The stock bridge, after a start, sent GET
 * z/extui?lid=pzh to each device and a PUT with its two endpoints to
 * those that held others (freedo docs/PROTOCOL.md, "Zone owner, measure
 * and state pushes", capture of 2026-12-02/03, freedo 9dcb9b8) [D].
 *
 * The requests, byte for byte as freedo builds them (tests/host/
 * test_extui.c against freedo f6ded80):
 *   - read: CON GET, Uri-Port 0xffff, Uri-Path z/extui, Uri-Query lid=pzh,
 *     no payload (freedo BuildGetCoAP, tado/build_resources.go:102-128);
 *   - write: CON PUT, Uri-Path z/extui, Content-Format 42, Uri-Query
 *     lid=pzh, the records 01d5 "[aaaa::<our IID>]/z/p" then 01d4
 *     "[aaaa::<our IID>]/z/s" (freedo BuildExtuiWriteCoAP,
 *     tado/build_extui.go:83-118);
 * both link-local from port 4005 to 5683 (src/relay.h relay_send_ll()),
 * a 4-byte random token and a new Message ID per send. The address text
 * is RFC 5952 (as Go's netip prints it).
 *
 * When (this project's choice [I], owner decision 2026-12-11; freedo reads
 * once per declared valve and thermostat after a start, 30 s apart, and
 * after each session request of the device):
 *   - a device that pairs (PAIRED, src/link.c): read EXTUI_PAIRED_DELAY_MS
 *     later, also if it was checked before in this boot;
 *   - a member first heard in this boot (any frame under our key):
 *     read EXTUI_HEARD_DELAY_MS later;
 *   - the read's answer decides: a 2.05 whose 01d4 and 01d5 are our two
 *     endpoints (a leading "coap://" ignored) needs nothing; a 2.05 with
 *     other endpoints, one missing, or none gets the write; any other
 *     answer (4.xx, 5.xx, RST) gets no write (freedo noteExtuiRead,
 *     tado/extui_read.go at 9dcb9b8);
 *   - the write's 2.xx ends it (freedo expects 2.01); anything else ends
 *     it as refused. Nothing is read back.
 * Bounds: one exchange per device at a time; at most EXTUI_BUSY_MAX
 * devices with a request queued or awaiting its answer; reads start at
 * least EXTUI_READ_GAP_MS apart; a step (read or write) is sent at most
 * EXTUI_TRIES times (a send that is not delivered at the MAC level after
 * the coordinator's own attempts, or delivered with no answer within
 * EXTUI_ANSWER_MS, is a failed try; the next try EXTUI_RETRY_MS later);
 * then it is given up until the device pairs again. The caller adds the
 * radio-side gates (src/link.c): members only, never during a pairing
 * exchange, airtime and job room. */
#ifndef EXTUI_H
#define EXTUI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define EXTUI_DEVICES         64u /* one per member (MEMBERS_MAX, src/members.h) */
#define EXTUI_TRIES           3u
#define EXTUI_READ_GAP_MS     30000u /* freedo extuiReadSpacing (tado/extui_read.go) */
#define EXTUI_HEARD_DELAY_MS  5000u
#define EXTUI_PAIRED_DELAY_MS 10000u
#define EXTUI_RETRY_MS        60000u
#define EXTUI_ANSWER_MS       15000u
/* A request whose coordinator report never came (never expected: a key
 * change drops both, extui_init()) counts as not delivered after this. */
#define EXTUI_QUEUED_MAX_MS 300000u
#define EXTUI_BUSY_MAX      2u
/* "table FULL" is logged at most this often (counted every time). With
 * extui_forget() for every member that leaves the set it is not expected
 * at all (fw-reviewer nit 2 of #65). */
#define EXTUI_FULL_LOG_MS 60000u
/* A device's copy of a CON answer it sent us is recognised by its Message
 * ID this long (RFC 7252 4.8.2: MAX_TRANSMIT_SPAN is 45 s). */
#define EXTUI_CON_COPY_MS  60000u
#define EXTUI_ENDPOINT_MAX 53u /* the device's limit per record value (freedo extuiMaxValue) */
#define EXTUI_TOKEN_LEN    4u
#define EXTUI_TAG_STATE    0x01D4u /* z/s */
#define EXTUI_TAG_MEAS     0x01D5u /* z/p */
/* The largest request: the write, 4 + 4 + 18 option bytes + 1 + 2 x (3 +
 * 30) = 93 bytes (an endpoint text is at most 30 bytes: "[aaaa::21b:" and
 * three groups of four, tests/host/test_extui.c). */
#define EXTUI_COAP_MAX 112u

/* "[aaaa::<IID of own_wire>]/z/<res>", res "s" or "p": its length (at most
 * 31), or 0 if it does not fit cap (with its terminating NUL). */
size_t extui_endpoint(const uint8_t own_wire[8], char res, char *out, size_t cap);

/* The two requests; their length, or 0 if cap is too small. */
size_t extui_build_get(uint8_t *out, size_t cap, uint16_t mid, const uint8_t tok[EXTUI_TOKEN_LEN]);
size_t extui_build_put(uint8_t      *out,
                       size_t        cap,
                       uint16_t      mid,
                       const uint8_t tok[EXTUI_TOKEN_LEN],
                       const uint8_t own_wire[8]);

/* What a record list holds for one endpoint. */
enum extui_holds { EXTUI_MISSING, EXTUI_OURS, EXTUI_OTHER };
/* Reads a z/extui body as the device's parser does (freedo
 * parseAttrRecords: a record with tag 0 or length 0 is fill and skipped, a
 * truncated tail ends it, a value longer than 53 bytes makes the whole body
 * unreadable: both EXTUI_OTHER) and says what it holds for each endpoint
 * against ours ("coap://" in front ignored; the last record of a tag
 * counts). True if both are ours. */
bool extui_body_holds(const uint8_t    *body,
                      size_t            len,
                      const uint8_t     own_wire[8],
                      enum extui_holds *state,
                      enum extui_holds *meas);

/* --- The exchanges ------------------------------------------------------------ */
/* Forget every device (a new identity, key or network). */
void extui_init(const uint8_t own_wire[8]);

/* A frame of the member at wire was taken under our key (paired: its 2.04
 * to d/pair). The first of this boot, and every pairing, makes a read due. */
void extui_heard(const uint8_t wire[8], bool paired, uint32_t now_ms);

/* The device at wire is no longer a member (it left the member set,
 * src/members.h members_heard_left()): its entry is freed, also during an
 * exchange (its reports and answers are not taken any more), so the table
 * never holds more devices than the member set. Heard again as a member,
 * it is read again. */
void extui_forget(const uint8_t wire[8]);

/* A request to send. Its datagram id is the device's own, one for its read
 * and one for its write (EXTUI_ID(slot, write)), so that no other job of
 * its queue shares it: a read still queued for a MAC retry when its answer
 * came (its Enhanced ACK lost) cannot take the write with it when it fails
 * (csl_enqueue_data()). src/link.c keeps the range free. */
#define EXTUI_ID_FIRST        0xFF00u
#define EXTUI_ID(slot, write) ((uint16_t)(EXTUI_ID_FIRST + 2u * (slot) + ((write) ? 1u : 0u)))
#define EXTUI_ID_LAST         (EXTUI_ID_FIRST + 2u * EXTUI_DEVICES - 1u)
struct extui_req {
    uint8_t  dst[8];
    uint8_t  slot;
    bool     write;
    uint16_t mid;
    size_t   len;
    uint8_t  coap[EXTUI_COAP_MAX];
};

/* Ends the waits that are over (answer timeouts), then, if may_send, the
 * next request due now: true and req filled. The caller queues it and
 * reports with extui_queued() before the next call. rnd: a random number
 * (token and Message ID). */
bool extui_due(uint32_t now_ms, uint32_t rnd, bool may_send, struct extui_req *req);

/* The request was queued with the coordinator (queued), or not: not a
 * member any more (gone: given up), or not queued for another reason (a
 * failed try). */
enum extui_queued { EXTUI_Q_OK, EXTUI_Q_FAILED, EXTUI_Q_NOT_MEMBER };
void extui_queued(const struct extui_req *req, enum extui_queued q, uint32_t now_ms);

/* The coordinator's report for a datagram id in EXTUI_ID_FIRST ..
 * EXTUI_ID_LAST to dst (final: no more MAC attempts; delivered: its
 * Enhanced ACK came). Other ids, and a report for a device that no longer
 * holds the id's slot, are ignored. */
void extui_report(uint16_t id, const uint8_t dst[8], bool final, bool delivered, uint32_t now_ms);

/* A CON from the device must be acknowledged (RFC 7252 4.2): an empty ACK
 * with its Message ID, sent by the caller (extui_build_ack()). */
struct extui_ack {
    bool     due;
    uint16_t mid;
};

/* A CoAP message from src that relay_uplink() would relay: true if it is
 * the answer to one of our requests: an ACK with the request's Message ID
 * and its token, or an empty ACK (code 0.00, no token, RFC 7252 4.1; tado
 * devices send these 4 bytes, freedo docs/PROTOCOL.md:423-425) or a Reset
 * with that Message ID; or a response with its token (also a late copy
 * after the exchange ended): taken here, not for the server. ack->due is
 * set for a CON response, the separate answer that follows an empty ACK
 * (fw-reviewer L2 of #65): without our ACK the device sends it up to four
 * more times. */
bool extui_answer(
    const uint8_t src[8], const uint8_t *coap, size_t len, uint32_t now_ms, struct extui_ack *ack);

/* The empty ACK (4 bytes: 60 00 and the Message ID); its length, or 0 if
 * cap is too small. */
#define EXTUI_ACK_LEN 4u
size_t extui_build_ack(uint8_t *out, size_t cap, uint16_t mid);

struct extui_stats {
    uint32_t reads, writes; /* requests queued */
    uint32_t same, written; /* devices found with ours, devices written */
    uint32_t no_write;      /* a read answered with anything but 2.05 */
    uint32_t refused;       /* a write answered with 4.xx/5.xx, or RST to either */
    uint32_t failed_tries;  /* not delivered, or no answer */
    uint32_t gave_up;       /* EXTUI_TRIES failed tries of one step */
    uint32_t late;          /* answers after their exchange ended */
    uint32_t full;          /* a member not taken: the table is full */
    uint32_t forgotten;     /* entries freed: the device left the member set */
    uint32_t log_lost;      /* log events lost: the ring was full */
};
const struct extui_stats *extui_stats(void);

/* The next log line's text (after "extui: "), at most cap - 1 characters:
 * false if none is waiting. No address, no token, no payload: devices are
 * named by their slot of this boot. */
#define EXTUI_TEXT_MAX 160u
bool extui_log_next(char *out, size_t cap);

#endif
