/* CSL coordinator (#17): wake-up trains, anchors, the per-device downlink
 * queue, listen before transmit and MAC retries. Ported from freedo's
 * bridge firmware (Apache-2.0, see csl.c). Hardware independent: the radio
 * and the clock are reached through the csl_port_* functions, which
 * src/radio_csl.c implements for the CC110L and the host tests implement as a
 * simulation. Radio task only; no allocation.
 *
 * One transaction at a time: wait for the device's next sample instant,
 * listen, send wake-up frames that count the time down, send the Data frame
 * at the rendezvous, and wait for the device's Enhanced ACK, which also
 * refreshes the anchor (docs/radio-runtime.md "Sending to a sleeping
 * device"). */
#ifndef CSL_H
#define CSL_H

#include "airtime.h"
#include "csl_guard.h"
#include "mac.h"
#include "phy.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Frame Pending coalescing (#76, S3-5; on by default since the owner's
 * decision of 2026-12-19): from the build only, never for a channel-26
 * build (the protected channel's behaviour does not change; CLAUDE.md hard
 * rules), as RADIO_PSA. Details below, "Frame Pending coalescing". */
#ifndef RADIO_FP_COALESCE
#error \
    "RADIO_FP_COALESCE comes from the build: CMake option, default ON, OFF for channel 26 (make RADIO_FP_COALESCE=0 builds without follow-ups)"
#elif RADIO_FP_COALESCE != 0 && RADIO_FP_COALESCE != 1
#error "RADIO_FP_COALESCE must be 0 or 1"
#endif
_Static_assert(!(RADIO_FP_COALESCE && TXGATE_NET_ON_PROTECTED),
               "Frame Pending coalescing is not for a channel-26 build (CLAUDE.md hard rules)");

/* Timing, from freedo cc1101_bridge.ino:176-199 unless noted. */
#define CSL_PERIOD_US     1000000u /* devices sample once a second */
#define CSL_UNIT_US       320u     /* rendezvous and phase unit */
#define CSL_BOOTSTRAP_US  1000000u /* train without an anchor: a whole period */
#define CSL_WAKE_CAP      300u     /* runaway limit; a 1 s train is about 255 frames */
#define CSL_ANCHOR_MISSES 4u       /* missed ACKs in a row that drop an anchor */
#define CSL_ACK_WINDOW_US 50000u   /* freedo internal/radio/live.go:167 */
#define CSL_TXN_MARGIN_US 400000u
/* The short train's guard: CSL_SAMPLE_GUARD_US plus CSL_GUARD_PPM of the
 * anchor's age each side of the sample, at most CSL_GUARD_MAX_US
 * (src/csl_guard.h, S3-1). */

/* Listen before transmit, as the stock coordinator does it: a random
 * backoff of 0-6 x 640 us, then a 3.968 ms listen that ends where the train
 * starts (freedo docs/PROTOCOL.md:1594-1597; owner decision 2026-11-11,
 * docs/radio-runtime.md "Listen before transmit"). */
#define CSL_LBT_SLOT_US   640u
#define CSL_LBT_SLOTS     7u /* 0..6 */
#define CSL_LBT_LISTEN_US 3968u
#define CSL_LBT_MAX_US    ((CSL_LBT_SLOTS - 1u) * CSL_LBT_SLOT_US + CSL_LBT_LISTEN_US)
#define CSL_LBT_RETRY_US  20000u /* next try after a busy channel, at least */
#define CSL_LBT_BUSY_MAX  10u    /* busy this often in a row counts as a failed attempt */

/* Random deferral after a busy listen (polite access G3, #79; both modes):
 * EN 300 220-2 V3.3.1 4.6.1.0 wants a random interval before the next
 * listen, "consistent with the duration of transmissions" (NOTE). Before,
 * an anchored transaction snapped its retry to the device's next sample, so
 * its retry was deterministic. Now:
 *   - on an anchor: CSL_LBT_RETRY_US plus 0 to CSL_DEFER_PERIODS - 1 whole
 *     sample periods, so the retry lands on one of the device's next
 *     CSL_DEFER_PERIODS samples, uniformly;
 *   - full train or broadcast: 1 to CSL_DEFER_SLOTS times CSL_LBT_RETRY_US.
 * The backoff of 0-6 x CSL_LBT_SLOT_US before each listen stays. A busy
 * listen is still no attempt (CSL_LBT_BUSY_MAX). */
#define CSL_DEFER_PERIODS 4u
#define CSL_DEFER_SLOTS   8u

/* MAC retries: same seq, next frame counter (docs/radio.md "Retry gap",
 * provisional: 2-3 s, three attempts). */
#define CSL_ATTEMPTS     3u
#define CSL_RETRY_GAP_US 2000000u

/* Airtime admission (docs/open-questions.md row 46, src/airtime.h). A
 * transaction starts only if its whole cost fits under its threshold
 * (AIRTIME_ADMIT_HIGH_US or AIRTIME_ADMIT_LOW_US) with the hour's airtime
 * as csl_port_airtime_used_us() gives it. Cost: at most
 * span / CSL_WAKE_AIR_US + 2 wake-up frames (back to back, none shorter on
 * the air than its 23 bytes at the 160 us byte time, rounded down so the
 * count rounds up; the first at the train's start, the last with
 * rendezvous 0 after its end; at most CSL_WAKE_CAP + 1), each charged
 * AIRTIME_FRAME_US(MAC_WAKE_LEN), plus a frame of MAC_FRAME_MAX bytes. A
 * train on an anchor counts a span of twice its guard plus one step less
 * 1 us, the most the wake train phase's shift adds (#91, src/csl_steer.h).
 * A pairing window's Router Advertisement with Frame Pending is admitted
 * with its pairing-key copy, as one: the copy is then not held back, and
 * until it starts its cost is counted against every other transaction.
 * A transaction that does not fit waits: its queue is looked at again
 * CSL_AIRTIME_RECHECK_US later, its attempts unchanged, and other queues
 * go on. A job still waiting for airtime CSL_AIRTIME_LIFETIME_US after it
 * was queued is dropped at its next look (CSL_NO_AIRTIME, with the rest of
 * its datagram; 92-104 s after queueing, as the age is kept in 1.05 s units
 * and looked at every CSL_AIRTIME_RECHECK_US):
 * RFC 7252 4.8.2 MAX_TRANSMIT_WAIT (93 s), after which the CoAP peer of
 * every datagram we queue (the server, a device's push, a z/extui
 * exchange) has given up on it; a Router Advertisement is due again
 * anyway. */
#define CSL_WAKE_AIR_US ((PHY_FRAME_EXTRA_BYTES + MAC_WAKE_LEN) * PHY_BYTE_US)

/* Polite spectrum access (RADIO_PSA builds, src/psa.h; #80, #82). A train
 * with its frame is one transmission (Tdisregard covers the gaps between
 * its frames) and must stay within Ton_max: the coordinator plans it to
 * PSA_TON_PLAN_US (0.99 s) from the first wake-up frame's start to the
 * frame's end. The wake window of a train is at most
 * CSL_PSA_SPAN_MAX_US(len): PSA_TON_PLAN_US less the two wake-up frames
 * that can follow its end (one started just before it, the last with
 * rendezvous 0), the frame of len bytes, all at their airtime charge, and
 * CSL_PSA_SLACK_US for the task's turnarounds between them (at most one
 * tick, 1 ms, each [I]). A longer one is cut: a full train keeps its start,
 * an anchored one stays centred on the sample. For len = MAC_FRAME_MAX
 * that is 955 ms, about 236 wake-up frames instead of 248; a device whose
 * sample falls in the 45 ms not covered misses that train (about 4.5 % of
 * full trains) and gets the retry [I] (docs/polite-access-plan.md G5).
 * Admission then charges a train by its span (the driver does, G7): the
 * span, those frames, the slack, and PSA_SETUP_US (src/cc110l.c) per
 * frame. */
#define CSL_PSA_SLACK_US 5000u
#define CSL_PSA_SPAN_MAX_US(len)                                                   \
    (PSA_TON_PLAN_US - 2u * AIRTIME_FRAME_US(MAC_WAKE_LEN) - AIRTIME_FRAME_US(len) \
     - CSL_PSA_SLACK_US)
#define CSL_AIRTIME_RECHECK_US  10000000u
#define CSL_AIRTIME_LIFETIME_US 93000000u

/* Frame Pending coalescing (C4, S3-5, #76; docs/polite-access-plan.md),
 * behind the build option RADIO_FP_COALESCE (cmake option, default ON since
 * the owner's decision of 2026-12-19 after the S3-5 bench trial, OFF and
 * refused ON for channel 26; `make RADIO_FP_COALESCE=0` builds without it).
 * With 0 nothing below is compiled in and the coordinator is the same code
 * as before.
 *
 * A Data frame carries Frame Pending while another frame for its device
 * waits behind it (build_frame(), unchanged; freedo
 * docs/PROTOCOL.md:1556-1559). With 1, after the device's Enhanced ACK to
 * such a frame the next frame of its queue follows without a wake-up train
 * (802.15.4 Frame Pending: the device keeps its receiver on): a listen of
 * CSL_FP_LISTEN_US, no backoff, then the Data frame, as soon as the radio
 * task gets to it and no earlier than our polite-access Toff allows (PSA
 * builds, src/psa.h: the follow-up is part of the dialogue with the
 * device, owner decision 2026-12-17, so it may go within PSA_TOFF_US of
 * our Data frame, as our Enhanced ACKs in a dialogue may, as long as the
 * dialogue stays within PSA_TON_DLG_US, csl_port_fp_free_at(); otherwise
 * it waits for Toff, about 95 ms after the device's ACK, as it did before
 * the decision). It is not tried, and the frame goes the normal way, if
 * its Data frame could not start within CSL_FP_WINDOW_US of the device's
 * ACK end, if it does not fit the hour's airtime, or after CSL_FP_CHAIN_MAX
 * follow-ups in a row to the device. Not for pairing jobs.
 * A follow-up whose ACK does not come is retried behind a train at once
 * (no retry gap), with its seq, and does not use one of the CSL_ATTEMPTS
 * trained attempts; it is no anchor miss. Its ACK refreshes nothing of
 * the anchor (what phase a device reports while it waits for a pending
 * frame is not known) and gives no anchor error.
 * If a frame for the device is queued while that device's transaction
 * waits for its listen (ST_WAIT, nothing on the air) and at least
 * CSL_FP_RESEAL_US before it, the waiting frame is sealed again with
 * Frame Pending (same seq and counter: the first sealing never left the
 * chip), so that the second of two downlinks queued back to back joins
 * the first. */
#define CSL_FP_LISTEN_US 1000u
#define CSL_FP_WINDOW_US 150000u
#define CSL_FP_CHAIN_MAX 4u
#define CSL_FP_RESEAL_US 5000u
/* The follow-up's listen starts no earlier than this after the device's
 * ACK ends: the chip stays in RX after a packet (MCSM1 RXOFF_MODE 11,
 * src/radio_bringup.c) and its RSSI is valid again at most 229.6 us after
 * (docs/radio-runtime.md "Listen before the Enhanced ACK (#83)"); before
 * that it still reads the ACK's level, and the listen would be busy. */
#define CSL_FP_SETTLE_US 500u

/* A retry on the anchor: CSL_WIDE_GUARD_FACTOR (src/csl_guard.h). */
_Static_assert(CSL_GUARD_MAX_US == CSL_PERIOD_US / 2u, "the guard is at most half a period");

#define CSL_ANCHORS 64u /* owner decision 2026-12-10: 64 devices (docs/any-device-plan.md) */
/* Downlink frames that can wait at once, over all devices (owner decision
 * 2026-12-11: 64, was 24; docs/design.md "Capacity 64"). Job and queue
 * indexes are bytes (src/csl.c: JOB_NONE 0xFF, and static asserts). */
#define CSL_JOB_POOL 64u
/* Queues: one per device with frames queued, and one for broadcasts. A
 * queue holds at least one job and is freed once empty (src/csl.c), so no
 * more than CSL_JOB_POOL devices have one at a time: more queues than that
 * would never be used (#61; up to 16 devices this was CSL_ANCHORS + 1). */
#define CSL_NEIGHBORS (CSL_JOB_POOL + 1u)
#define CSL_BODY_MAX  MAC_BCAST_MAX_PKT /* 103 >= MAC_DATA_MAX_DGRAM (97) */

/* MAC sequence numbers (#66, docs/radio.md "Sequence numbers (#66)"). One global
 * counter for every frame we send, as stock: it starts at a random value
 * after every csl_init() (stock seeds its DSN from its PRNG on the first
 * send after boot), goes up by one per new frame and skips 0; a retry
 * keeps its seq, and a wake-up train carries the seq of its Data frame.
 * A device drops a frame whose (sender, seq) is in its history of the last
 * frames it took, very likely 6 deep with no age limit (the stock bridge's
 * own filter is exactly that), and ACKs it all the same. So the
 * coordinator keeps, for each device of the anchor table, the last
 * CSL_SEQ_HIST seqs it ACKed from us or may have taken unacknowledged (a
 * Data frame whose ACK never came, or whose send failed part way), and the
 * last CSL_SEQ_BCAST_HIST broadcast seqs (sent, or failed part way), which
 * enter every device's history; a new frame for a device skips both sets.
 * A new broadcast skips the broadcast set, and prefers a seq that no
 * device holds, looking at most CSL_SEQ_BCAST_SEARCH seqs ahead.
 * The broadcast set is twice as deep as a device's history: a device that
 * missed one of our last 6 broadcasts can still hold an older one. With 12,
 * a broadcast seq leaves the set only after 12 more broadcasts, and the
 * device still holds it only if it missed at least 7 of them. */
#define CSL_SEQ_HIST         6u
#define CSL_SEQ_BCAST_HIST   12u
#define CSL_SEQ_BCAST_SEARCH 32u
/* The first transaction after csl_init() waits at most this long for a
 * random start from csl_port_seq_seed(); then it starts from
 * csl_port_random(). The radio task never waits for it. */
#define CSL_SEQ_SEED_WAIT_US  2000000u
#define CSL_SEQ_SEED_RETRY_US 10000u

enum csl_key { CSL_KEY_NETWORK, CSL_KEY_PAIRING, CSL_KEY_COUNT };

struct csl_config {
    uint8_t  own[MAC_EUI_LEN];
    uint16_t pan; /* the network's PAN, in every wake-up frame (#43) */
    /* Keys by enum csl_key; a NULL or unset key fails the jobs that need
     * it. The pairing key is for #19. */
    const struct ccm_key *key[CSL_KEY_COUNT];
    uint32_t              counter;       /* first frame counter to use */
    uint32_t              counter_limit; /* first counter not reserved (#37) */
};

void csl_init(const struct csl_config *cfg);

/* The next frame counter that would be used (for the counter log, #37). */
uint32_t csl_counter(void);

/* Counter reservation (#37, docs/design.md "Counter log"): no transaction
 * starts while the next counter is at or above the limit, so no counter at
 * or above the value persisted in flash ever goes on the air. Jobs wait in
 * their queues until the limit moves up. The limit only moves up. */
void     csl_set_counter_limit(uint32_t limit);
uint32_t csl_counter_limit(void);

/* --- Queue ---------------------------------------------------------------- */
#define CSL_JOB_MORE    0x01u /* more fragments of the same datagram follow */
#define CSL_JOB_PAIRING 0x02u /* part of pairing: passed to the transmit gate (#19) */
/* A broadcast with Frame Pending set (59 e8): the first copy of a Router
 * Advertisement in a pairing window, which another copy under the pairing
 * key follows (freedo docs/PROTOCOL.md:668-672, #19). */
#define CSL_JOB_PENDING 0x04u
/* Admitted at AIRTIME_ADMIT_HIGH_US, like pairing and anchored downlinks
 * (csl.h "Airtime admission"): a Router Advertisement that answers a
 * solicitation or is overdue (src/link.c; fw-reviewer M1 of 6c58bde, #67). */
#define CSL_JOB_HIGH 0x08u

/* Free job slots; a fragmented datagram is queued only if all of its
 * fragments fit. */
unsigned csl_free_jobs(void);

/* Queue one unicast Data frame for dst: body is the datagram or one
 * fragment body, at most MAC_DATA_MAX_DGRAM bytes. id names the datagram;
 * when a job fails for good, the queued jobs with the same id and dst go
 * with it. False if the pool or the neighbour table is full. */
bool csl_enqueue_data(const uint8_t  dst[MAC_EUI_LEN],
                      const uint8_t *body,
                      size_t         len,
                      uint16_t       id,
                      unsigned       flags,
                      enum csl_key   key);

/* Queue one broadcast (a Router Advertisement): a full-period train to
 * ff ff, then the frame, no ACK. pkt at most MAC_BCAST_MAX_PKT bytes. */
bool csl_enqueue_broadcast(
    const uint8_t *pkt, size_t len, uint16_t id, unsigned flags, enum csl_key key);

/* Broadcasts queued (including one in flight), and whether n more fit the
 * pool now (#19: the two copies of a pairing-window Router Advertisement
 * are queued together or not at all). */
unsigned csl_broadcasts_queued(void);
bool     csl_room_for_broadcasts(unsigned n);

/* Jobs flagged CSL_JOB_PAIRING still queued, including one in flight. */
unsigned csl_pairing_jobs(void);

/* Drop queued jobs (#67, review of 6c58bde), each reported CSL_ABANDONED,
 * final, with no airtime. A job whose transaction is in flight but has put
 * nothing on the air yet (waiting for its listen, or listening) is ended
 * and dropped too; one on the air (train or ACK window) is left to finish,
 * and a retry of it is dropped by the next call. Return the jobs dropped.
 *   csl_drop_plain_broadcasts(): broadcasts without CSL_JOB_PAIRING (a
 *     Router Advertisement waiting for airtime, which would hold back a
 *     pairing window's advertisement pair; the pair's first copy, under
 *     the network key, serves the members as well).
 *   csl_drop_pairing(): every CSL_JOB_PAIRING job (d/pair, a window's
 *     advertisement pair), once the pairing window has closed. */
unsigned csl_drop_plain_broadcasts(void);
unsigned csl_drop_pairing(void);

/* Queues whose head job waits for airtime now (the minute log). */
unsigned csl_airtime_waiting(void);

/* Drop everything queued and the transaction in flight (radio re-init). */
void csl_flush(void);

/* The next MAC sequence number and frame counter, for a frame sent outside
 * the coordinator: the Enhanced Beacon that answers a Beacon Request takes
 * the bridge's next ones (freedo docs/PROTOCOL.md:651-656, #19). False, and
 * nothing taken, if the counter is at the reservation limit. A transaction
 * in flight that ends without sending keeps its counter used, so no counter
 * goes on the air twice. Constant time for the beacon's deadline: the seq
 * is the next one but 0, with no history check (a device's duplicate
 * filter holds Data and command frames only, #66), and if no seed has come
 * since csl_init() the counter is seeded from csl_port_random(), never from
 * csl_port_seq_seed(). */
bool csl_take_seq_counter(uint8_t *seq, uint32_t *counter);

/* --- State machine -------------------------------------------------------- */
/* Run the state machine once. Returns the time in microseconds until it
 * needs to run again (0: at once; UINT32_MAX: nothing to do until a frame
 * arrives or a job is queued). */
uint32_t csl_step(void);

/* A received frame (without the radio's CRC bytes), its radio CRC result
 * and the time its last bit arrived. Returns true if it was the Enhanced
 * ACK the transaction in flight was waiting for. */
bool csl_on_frame(const uint8_t *frame, size_t len, bool crc_ok, uint64_t end_us);

/* False while we wait for a device's Enhanced ACK or send a train: an ACK
 * of our own then would cover it (freedo README.md:110-117). */
bool csl_may_ack(void);

/* True while a transaction has reserved the air: from the start of its
 * listen to its end. Short work of the radio task (register checks, a
 * flash read) has to wait (docs/design.md "Sharing SPI1 with the radio");
 * flash programs and erases wait for csl_idle() instead. Same as
 * !csl_quiet_for(10000). */
bool csl_busy(void);

/* No transaction holds the air now, and the one waiting (if any) starts
 * its listen at least us microseconds from now. A frame sent outside the
 * coordinator that ends within us then cannot shorten that listen (#19:
 * the Enhanced Beacon). Idle with jobs queued counts as quiet: a new
 * transaction is set up only by csl_step(), and its listen starts after
 * that call. */
bool csl_quiet_for(uint32_t us);

/* No transaction set up: nothing scheduled that work outside the
 * coordinator could push late. Flash program and erase cycles start only
 * then (#22 bench finding, docs/design.md "Flash work and the
 * coordinator"): csl_step() does not run during flash work, so a job
 * waiting in its ST_WAIT, however far its listen, would start its train
 * late by the length of the work (a sector erase: up to 240 ms). Stays
 * true until the next csl_step(). Same as csl_quiet_for(UINT32_MAX). */
bool csl_idle(void);

/* Flash work is due (#22): while on, csl_step() starts no new transaction,
 * so the coordinator becomes idle once the one in flight has ended (as
 * usual, on its own timing; nothing is cut short) and the work cannot be
 * put off by a full queue. Queued jobs wait; nothing else changes (frames
 * are still taken and acknowledged, csl_take_seq_counter() still works).
 * The radio task sets it on every loop pass and clears it as soon as the
 * work is done; csl_init() clears it. */
void csl_hold(bool on);

/* --- Anchors -------------------------------------------------------------- */
/* The anchor table also holds each device's seq history (#66): an entry
 * stays with its device when the anchor is dropped (missed ACKs,
 * csl_anchor_forget()); only a csl_init() or, with all CSL_ANCHORS entries
 * taken, a new device evicts it (the least recently refreshed, an entry
 * without an anchor first). */
/* An Enhanced ACK from dev, with its CSL phase, ended at end_us. */
void csl_anchor_store(const uint8_t dev[MAC_EUI_LEN], uint16_t phase, uint64_t end_us);
bool csl_anchor_known(const uint8_t dev[MAC_EUI_LEN]);
/* Drop dev's anchor, if one is held: its next transaction goes on the full
 * train, and its next Enhanced ACK places a new anchor. For a device that
 * pairs again (#42): it moves its sample grid, and nothing it sends but an
 * Enhanced ACK shows the new phase. A transaction in flight keeps the
 * timing it was set up with. */
void csl_anchor_forget(const uint8_t dev[MAC_EUI_LEN]);

/* --- Port: implemented by src/radio_csl.c, and by tests/host --------------- */
/* Monotonic microseconds; must not wrap. */
uint64_t csl_port_now(void);

/* Send one frame and return when it has left the chip. flags: the
 * TXGATE_* flags for the transmit gate, and CSL_SEND_CCA. False if the
 * frame was refused or the transmission failed. The receiver is on again
 * afterwards. */
bool csl_port_send(const uint8_t *frame, size_t len, unsigned flags);
/* The first frame after a clear listen, sent in the same csl_step() as the
 * verdict: the port takes the listen's last RSSI sample right before it is
 * keyed (src/cc110l.h cc110l_tx_start_cca(); polite access G1, G9), and
 * refuses it if the channel is busy then; csl_port_send_cca_busy() then
 * says so, and the transaction ends as a busy listen. Not a TXGATE_ flag. */
#define CSL_SEND_CCA 0x100u
bool csl_port_send_cca_busy(void);

/* Listen before transmit: begin marks the start of the listen; busy says
 * whether a packet was on the air at any time since, or the channel was
 * not seen clear all the way (src/cca.h). */
void csl_port_listen_begin(void);
bool csl_port_listen_busy(void);

/* Polite spectrum access (RADIO_PSA builds, src/psa.h; #81): the earliest
 * time on csl_port_now() at which a new transmission of ours may start,
 * PSA_TOFF_US after our last one ended (Enhanced ACKs and beacons
 * included). No listen starts before it. Not called in 1 % builds.
 * Contract: an absolute time on csl_port_now()'s clock while some of Toff
 * is left, and 0 when a transmission may start now. The coordinator
 * compares it with the now it read at the start of csl_step(), and the
 * clock has moved on since, so "now plus nothing left" is never "free":
 * it would put every listen off for ever (bench 2026-12-16,
 * docs/radio-runtime.md). The port builds it with csl_tx_free_at() from
 * the driver's time left (cc110l_toff_left_us()) and the clock read after
 * it, which the host tests compile as well. */
uint64_t csl_port_tx_free_at(void);

static inline uint64_t csl_tx_free_at(uint64_t now, uint32_t left_us) {
    return left_us == 0u ? 0u : now + left_us;
}

#if RADIO_PSA && RADIO_FP_COALESCE
/* The Frame Pending follow-up in a dialogue (#76, owner decision
 * 2026-12-17; src/cc110l.h cc110l_tx_followup()):
 *   CSL_SEND_FOLLOWUP: csl_port_send() flag, set only by the coordinator's
 *     follow-up Data frame (send_data() after fp_start()), always with
 *     CSL_SEND_CCA. The port sends that frame through
 *     cc110l_tx_followup(), which may let it go within Toff as part of
 *     the dialogue with dst. Not a TXGATE_ flag.
 *   csl_port_fp_free_at(): csl_port_tx_free_at() for that frame, to dst,
 *     of len bytes, keyed at start_us: 0 if the dialogue lets it go then
 *     (cc110l_followup_toff_left_us()), else as csl_port_tx_free_at().
 *     Same contract. */
#define CSL_SEND_FOLLOWUP 0x200u
uint64_t csl_port_fp_free_at(const uint8_t dst[MAC_EUI_LEN], size_t len, uint64_t start_us);
#endif

/* Airtime charged in the last hour (src/airtime.h), for the admission of
 * a transaction. */
uint32_t csl_port_airtime_used_us(void);

/* Uniform random number for the backoff. */
uint32_t csl_port_random(void);

/* A random byte for the first MAC sequence number after csl_init() (#66),
 * without waiting: false if none is available now (the coordinator asks
 * again, and after CSL_SEQ_SEED_WAIT_US takes csl_port_random()). */
bool csl_port_seq_seed(uint8_t *seed);

enum csl_outcome {
    CSL_DELIVERED,  /* Enhanced ACK received (broadcast: sent) */
    CSL_NO_ACK,     /* no answer in the ACK window */
    CSL_BAD_ACK,    /* something that may have been a damaged ACK */
    CSL_TX_FAILED,  /* the radio did not send, or the transaction overran */
    CSL_BUSY,       /* the channel stayed busy */
    CSL_NO_KEY,     /* key not set, or the frame could not be built */
    CSL_ABANDONED,  /* an earlier fragment of the datagram failed */
    CSL_NO_AIRTIME, /* waited CSL_AIRTIME_LIFETIME_US for airtime: dropped, not sent */
};

/* The anchor error of an Enhanced ACK (S2-1, #68; docs/polite-access-plan.md
 * S2): where the device's sample really was (the new anchor, placed from
 * the ACK's CSL phase and its end-of-frame stamp) against where the anchor
 * it replaces put it (that anchor's sample plus whole periods). Positive:
 * the device sampled later than predicted. Worked out in the radio task
 * from values csl_on_frame() has anyway; nothing in the interrupt. */
enum csl_aerr {
    CSL_AERR_NONE,     /* no Enhanced ACK */
    CSL_AERR_OK,       /* err_us and age_ms hold the error */
    CSL_AERR_NO_STAMP, /* the ACK's end stamp was not usable: no error worked out */
    CSL_AERR_FIRST,    /* no anchor before this ACK (new device, or dropped): nothing predicted */
};
struct csl_anchor_err {
    uint8_t  kind;   /* enum csl_aerr */
    uint8_t  slot;   /* the device's entry in the anchor table (no address in logs) */
    int32_t  err_us; /* in [-CSL_PERIOD_US / 2, CSL_PERIOD_US / 2) */
    uint32_t age_ms; /* from the old anchor's refresh to this ACK's end */
};

struct csl_report {
    uint16_t         id;
    uint8_t          dst[MAC_EUI_LEN];
    enum csl_outcome outcome;
    bool             final;       /* false: the job stays queued for a retry */
    bool             anchored;    /* short train on a known anchor */
    uint8_t          attempt;     /* 1.. */
    uint16_t         wake_frames; /* sent in this attempt */
    uint8_t          seq;
    /* Airtime of this attempt's frames that the port sent (wake-up frames
     * and the frame), AIRTIME_FRAME_US each, as the driver charges them
     * (S2-2, #69). 0 for a report of a job that did not run (busy listen,
     * no key, abandoned, no airtime). */
    uint32_t              air_us;
    struct csl_anchor_err anchor; /* CSL_AERR_NONE unless delivered with an ACK */
#if RADIO_FP_COALESCE
    /* A Frame Pending follow-up without a train (#76): its Data frame
     * started follow_us after the end of the device's Enhanced ACK to the
     * frame before (0 for every other report). */
    bool     follow;
    uint32_t follow_us;
#endif
};
/* Every attempt and every dropped job is reported, after the fact. */
void csl_port_report(const struct csl_report *r);

/* Polite access counts since csl_init() (the minute log takes the change):
 *   deferrals: busy listens deferred at random (G3, both modes);
 *   toff_waits: listens moved later for PSA_TOFF_US (G4, PSA builds);
 *   capped: trains shortened to keep within PSA_TON_PLAN_US (G5, PSA).
 * Wake train phase (#91, src/csl_steer.h), both modes:
 *   anchored: trains started on an anchor (short and wide);
 *   steered: of those, the ones that start earlier for the phase;
 *   shift_us: the sum of those shifts (wraps; the minute log takes the
 *     change);
 *   no_drift: anchored trains with no drift estimate for the device;
 *   wide: of the anchored trains, the wide retries (one miss before),
 *     which aim at the retry phase (CSL_STEER_RETRY_PHASE_US);
 *   drift_kept: Enhanced ACKs whose new anchor kept a drift estimate that
 *     was dropped before 2026-12-17: an ACK to a full train, the first ACK
 *     after a dropped or forgotten anchor, an error taken as a moved grid. */
struct csl_stats {
    uint32_t deferrals, toff_waits, capped;
    uint32_t anchored, steered, shift_us, no_drift;
    uint32_t wide, drift_kept;
#if RADIO_FP_COALESCE
    /* Frame Pending coalescing (#76), totals:
     *   fp_pairs: a frame with Frame Pending ACKed while its device's next
     *     frame waited, so a follow-up was due;
     *   fp_ok: follow-ups ACKed without a train;
     *   fp_miss: follow-ups that fell back to the normal path, by reason:
     *     fp_no_ack (sent, no or a bad ACK, or the send failed), fp_busy
     *     (listen busy, or Toff moved it), fp_late (could not start within
     *     CSL_FP_WINDOW_US, the job went, or no airtime);
     *   fp_resealed: frames sealed again with Frame Pending in ST_WAIT;
     *   fp_chain_cut: pairs not followed up for CSL_FP_CHAIN_MAX.
     * fp_pairs = fp_ok + fp_miss + fp_chain_cut once nothing is in flight. */
    uint32_t fp_pairs, fp_ok, fp_miss, fp_no_ack, fp_busy, fp_late, fp_resealed, fp_chain_cut;
#endif
};
const struct csl_stats *csl_stats(void);

/* The drift estimate of anchor table entry slot (#91, src/csl_steer.h), in
 * thousandths of a ppm: false if the entry holds no anchor or no estimate
 * yet. For the minute log. */
bool csl_drift_of(unsigned slot, int16_t *mppm);

#endif
