/* CSL coordinator (#17).
 *
 * Ported from freedo's bridge firmware, firmware/cc1101_bridge/
 * cc1101_bridge.ino: anchors (:1033-1122), job pool and per-neighbour queues
 * (:1124-1212), the state machine (:1257-1599) and the wake-up frame
 * (:1350-1363); timing constants :176-199.
 * Copyright 2026 The freedo contributors. Licensed under the Apache License,
 * Version 2.0; see https://www.apache.org/licenses/LICENSE-2.0.
 *
 * Changes for this project:
 * - C, and the radio behind csl_port_* so the logic runs on the host.
 * - freedo's host builds the frames and retries; here the bridge is on its
 *   own, so a job holds the datagram, is sealed when its transaction
 *   starts (a retry keeps the MAC seq and takes the next frame counter,
 *   freedo docs/PROTOCOL.md:1317-1321), and is retried up to CSL_ATTEMPTS
 *   times.
 * - Every job may fall back to the full-period train (freedo's "bootstrap"
 *   flag is always on), so there is no "no anchor" failure.
 * - Listen before transmit before the first frame of every transaction
 *   (owner decision; freedo leaves it out).
 * - No follow window: the receiver keeps running and acknowledging after
 *   the transaction, so the device's reply is taken like any other uplink.
 * - Anchors are keyed by the full address, not the 16-bit short one.
 * - The wake-up frame cap is a runaway limit only (freedo: 253), so a train
 *   has no gap before its last frame however short the radio's turnaround
 *   is.
 * - The wake-up frame's PAN is the network record's (csl_config.pan, #43),
 *   not freedo's constant.
 * - Pairing (#19): a broadcast may carry Frame Pending (CSL_JOB_PENDING),
 *   and the body of a pairing job (a d/pair carries the network key in the
 *   clear) and the frame sealed from it are wiped as soon as they are no
 *   longer needed.
 * - An anchor can be dropped from outside (csl_anchor_forget(), #42): the
 *   link layer drops the anchor of a device that pairs again, which moves
 *   its sample grid.
 * - MAC sequence numbers (#66): freedo starts at 0 (tado/emu.go:5814); here
 *   the start is random after every csl_init() and 0 is skipped, as stock
 *   does, and a new frame skips the seqs that its device may still hold in
 *   its duplicate history (csl.h "MAC sequence numbers").
 * - Airtime admission (docs/open-questions.md row 46): a transaction starts
 *   only if its whole cost fits under its threshold (csl.h "Airtime
 *   admission", src/airtime.h); one that does not waits in its queue
 *   instead of being cut off by the driver part way, and expires after
 *   CSL_AIRTIME_LIFETIME_US. freedo's host has no such budget.
 * - After one missed ACK the retry goes on the anchor with twice the guard,
 *   and only after two on the full train (freedo: full train after one).
 * - The short train's guard is worked out in src/csl_guard.h (S3-1); its
 *   values are freedo's, 40 ms plus 30 ppm of the anchor's age (a 10 ms
 *   floor was tried in fa9331f and dropped).
 * - Wake train phase (#91): a train on an anchor starts up to one wake-up
 *   frame earlier, so that the device's predicted sample lands where the
 *   bench saw it taken (src/csl_steer.h), and the prediction follows each
 *   device's clock drift, estimated from its anchor errors. freedo starts
 *   the train at the anchor's sample less the guard.
 * - Polite access (docs/polite-access-plan.md stage S4): a busy listen is
 *   deferred at random (csl.h CSL_DEFER_*), the first frame follows the
 *   listen's verdict in the same step with the listen's last sample
 *   (CSL_SEND_CCA); in a RADIO_PSA build (src/psa.h) no listen starts
 *   within PSA_TOFF_US of our last transmission (csl_port_tx_free_at())
 *   and a train is cut to CSL_PSA_SPAN_MAX_US.
 * - Frame Pending coalescing (#76, RADIO_FP_COALESCE builds only, csl.h):
 *   after the Enhanced ACK to a frame with Frame Pending, the device's next
 *   frame follows without a train (freedo's coordinator, as stock, sends
 *   every frame behind a train); in a PSA build within Toff as part of the
 *   dialogue (owner decision 2026-12-17). */
#include "csl.h"

#include "airtime.h"
#include "csl_steer.h"
#include "txgate.h"

#include "mbedtls/platform_util.h"

#include <string.h>

#define JOB_NONE   0xFFu
#define POOL_SLOTS (CSL_JOB_POOL + 1u)
_Static_assert(POOL_SLOTS < JOB_NONE, "job index fits");
/* Queue indexes (cursor, nb_idx) and a queue's job count are bytes too. */
_Static_assert(CSL_NEIGHBORS <= 255u, "queue index fits");
_Static_assert(CSL_BODY_MAX >= MAC_DATA_MAX_DGRAM, "a job holds a full datagram");

enum { KIND_DATA, KIND_BROADCAST };

#if RADIO_FP_COALESCE
/* Internal job flag (#76): a follow-up of this job went (or may have gone)
 * on the air without a train; its trained attempts are CSL_ATTEMPTS more. */
#define JOB_FOLLOWED 0x80u
_Static_assert(((CSL_JOB_MORE | CSL_JOB_PAIRING | CSL_JOB_PENDING | CSL_JOB_HIGH) & JOB_FOLLOWED)
                   == 0u,
               "the internal flag is free");
/* A follow-up can happen in a PSA build even when the dialogue does not let
 * it go within Toff (csl_port_fp_free_at()): its Data frame fits the
 * window after Toff from our Data frame's end (the device's ACK ends after
 * it). */
_Static_assert(!RADIO_PSA || PSA_TOFF_US + CSL_FP_LISTEN_US + 20000u < CSL_FP_WINDOW_US,
               "the follow-up window outlasts Toff");
#endif

/* born: when the job was queued, in units of 2^20 us (1.05 s) of
 * csl_port_now(), for CSL_AIRTIME_LIFETIME_US; it wraps after 19 hours,
 * which only keeps a job longer. */
#define BORN_SHIFT    20u
#define BORN_LIFETIME ((CSL_AIRTIME_LIFETIME_US + (1u << BORN_SHIFT) - 1u) >> BORN_SHIFT)

struct job {
    uint8_t  next;
    uint8_t  kind, flags, key;
    uint8_t  attempts, busy;
    uint8_t  seq;
    bool     seq_set;
    uint16_t id;
    uint16_t born;
    uint8_t  len;
    uint8_t  body[CSL_BODY_MAX];
};

/* A queue keeps the index of its device's entry in the anchor table
 * (ANCHOR_NONE: none), so that schedule() finds each ready queue's anchor
 * without a table scan (fw-reviewer M1 of #65). Set when the queue is
 * created (nb_find()) and whenever an entry passes to another device
 * (anchor_bind()); the only other change to the table, csl_init(), drops
 * every queue too. It fits the padding before not_before: no RAM. */
struct neighbor {
    bool     used;
    uint8_t  dst[MAC_EUI_LEN];
    uint8_t  head, tail, count;
    uint8_t  anchor;
    bool     air_wait;   /* the head job waits for airtime (csl_airtime_waiting()) */
    uint64_t not_before; /* retry gap, listen-before-transmit retry, airtime recheck */
};
#define ANCHOR_NONE 0xFFu
_Static_assert(CSL_ANCHORS < ANCHOR_NONE, "anchor index fits");
_Static_assert(sizeof(struct neighbor) == 24u, "the anchor index and air_wait fit the padding");

/* A device of the anchor table (csl.h "Anchors"): its anchor, valid while
 * misses < CSL_ANCHOR_MISSES, and the seqs it last ACKed from us. 16 bytes
 * before the two stamps, as before the history: it takes no RAM. */
struct anchor {
    bool     used;
    uint8_t  dev[MAC_EUI_LEN];
    uint8_t  misses;
    uint8_t  seqs[CSL_SEQ_HIST]; /* newest first; 0: none (0 is never sent) */
    uint64_t sample_us, refresh_us;
};
_Static_assert(sizeof(struct anchor) == 32u, "the seq history fits the anchor's padding");

_Static_assert(CSL_STEER_FRAME_US == CSL_WAKE_AIR_US, "the step's frame is a wake-up frame");
_Static_assert(MAC_WAKE_LEN == 12u, "src/csl_steer.h counts a 12-byte wake-up frame");

enum state { ST_IDLE, ST_WAIT, ST_LISTEN, ST_WAKE, ST_ACK };

static const uint8_t bcast_dst[MAC_EUI_LEN] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

static struct {
    struct csl_config cfg;
    uint32_t          counter, counter_limit;
    uint8_t           seq; /* the next seq to look at; 0 is skipped */
    bool              seq_seeded;
    uint64_t          seed_by_us;                     /* then csl_port_random() seeds it */
    uint8_t           bcast_seqs[CSL_SEQ_BCAST_HIST]; /* newest first; 0: none */

    struct job      jobs[CSL_JOB_POOL + 1u]; /* one more, kept for a broadcast */
    uint8_t         free_head, free_count;
    struct neighbor nb[CSL_NEIGHBORS];
    uint8_t         cursor;
    struct anchor   anchors[CSL_ANCHORS];
    /* Each anchor entry's clock drift (#91, src/csl_steer.h), by index:
     * apart from struct anchor, whose 32 bytes it would make 40. */
    struct csl_drift drift[CSL_ANCHORS];
    /* A pairing window's advertisement with Frame Pending has started: its
     * pairing-key copy, behind it in the broadcast queue, was admitted with
     * it (csl.h "Airtime admission"). */
    bool pair_credit;

    /* The transaction in flight. Its job stays at the head of its queue. */
    enum state            state;
    bool                  hold; /* csl_hold(): no new transaction (#22) */
    uint8_t               nb_idx;
    bool                  anchored, saw_invalid;
    uint16_t              sent;
    uint32_t              air_us; /* charge of the frames sent in this attempt (csl_report) */
    struct csl_anchor_err aerr;   /* of the ACK that ended it (csl_report) */
    uint32_t              counter_before;
    uint64_t listen_us, start_us, wake_end_us, window_end_us, deadline_us, data_sent_us;
    uint8_t  frame[MAC_FRAME_MAX];
    uint8_t  frame_len;

    struct csl_stats stats;
#if RADIO_FP_COALESCE
    /* Frame Pending coalescing (#76, csl.h): armed, a follow-up is due for
     * queue nb, whose device's Enhanced ACK ended at ack_end_us; active,
     * the transaction in flight is that follow-up (its Data frame started
     * at data_us); chain, the follow-ups in a row since the last frame
     * delivered behind a train; counter, the frame counter g.frame was
     * sealed with (fp_reseal()); dst, the device that ACKed, which queue
     * nb must still belong to when the follow-up starts. */
    struct {
        bool     armed, active;
        uint8_t  nb, chain;
        uint32_t counter;
        uint64_t ack_end_us, data_us;
        uint8_t  dst[MAC_EUI_LEN];
    } fp;
#endif
} g;

const struct csl_stats *csl_stats(void) {
    return &g.stats;
}

/* --- Anchors (freedo :1033-1122) ------------------------------------------- */
/* dev's entry, with or without an anchor. */
static struct anchor *dev_find(const uint8_t dev[MAC_EUI_LEN]) {
    for (unsigned i = 0; i < CSL_ANCHORS; i++) {
        if (g.anchors[i].used && memcmp(g.anchors[i].dev, dev, MAC_EUI_LEN) == 0) {
            return &g.anchors[i];
        }
    }
    return NULL;
}

static struct anchor *anchor_find(const uint8_t dev[MAC_EUI_LEN]) {
    struct anchor *a = dev_find(dev);
    return a && a->misses < CSL_ANCHOR_MISSES ? a : NULL;
}

/* The anchor table entry of n's device, with or without an anchor: no
 * scan. */
static struct anchor *nb_dev(const struct neighbor *n) {
    return n->anchor == ANCHOR_NONE ? NULL : &g.anchors[n->anchor];
}

/* Entry a now belongs to dev: the queue that pointed at it (its old
 * device's) points nowhere, and dev's queue, if one exists, points at it.
 * A scan of the queues, only when an entry passes to another device. */
static void anchor_bind(const struct anchor *a, const uint8_t dev[MAC_EUI_LEN]) {
    uint8_t idx = (uint8_t)(a - g.anchors);
    for (unsigned i = 0; i < CSL_NEIGHBORS; i++) {
        struct neighbor *n = &g.nb[i];
        if (n->anchor == idx) {
            n->anchor = ANCHOR_NONE;
        }
        if (n->used && memcmp(n->dst, dev, MAC_EUI_LEN) == 0) {
            n->anchor = idx;
        }
    }
}

bool csl_anchor_known(const uint8_t dev[MAC_EUI_LEN]) {
    return anchor_find(dev) != NULL;
}

void csl_anchor_forget(const uint8_t dev[MAC_EUI_LEN]) {
    struct anchor *a = anchor_find(dev);
    if (a) {
        a->misses = CSL_ANCHOR_MISSES; /* the seq history stays */
    }
}

/* The entry for a device not in the table: a free one, else the least
 * recently refreshed of those without an anchor, else of all. */
static struct anchor *dev_evict(void) {
    struct anchor *best = NULL;
    for (unsigned i = 0; i < CSL_ANCHORS; i++) {
        struct anchor *a = &g.anchors[i];
        if (!a->used) {
            return a;
        }
        bool none      = a->misses >= CSL_ANCHOR_MISSES;
        bool best_none = best && best->misses >= CSL_ANCHOR_MISSES;
        if (!best || (none && !best_none)
            || (none == best_none && a->refresh_us < best->refresh_us)) {
            best = a;
        }
    }
    return best;
}

/* csl_anchor_store(); returns dev's entry. The drift estimate (#91)
 * starts afresh only when the entry passes to dev from another device (or
 * was free): it is the rate of the device's crystal, which a dropped or
 * forgotten anchor (four misses, a device that pairs again) does not
 * change, only its grid (src/csl_steer.h "Drift"). */
static struct anchor *anchor_put(const uint8_t dev[MAC_EUI_LEN], uint16_t phase, uint64_t end_us) {
    struct anchor *a = dev_find(dev);
    if (!a) {
        a = dev_evict();
        memset(a->seqs, 0, sizeof a->seqs); /* another device's */
        csl_drift_reset(&g.drift[a - g.anchors]);
        anchor_bind(a, dev);
    }
    memcpy(a->dev, dev, MAC_EUI_LEN);
    /* A stamp from the future or more than a period old is a missed edge. */
    uint64_t now = csl_port_now();
    if (end_us > now || now - end_us > CSL_PERIOD_US) {
        end_us = now;
    }
    /* The phase counts back to a sample the device woke on; later samples
     * are whole periods apart, so only the phase modulo one period counts.
     * A phase larger than the uptime moves the anchor one period forward
     * instead of underflowing. */
    uint64_t back = ((uint64_t)phase * CSL_UNIT_US) % CSL_PERIOD_US;
    a->sample_us  = end_us >= back ? end_us - back : end_us + CSL_PERIOD_US - back;
    a->refresh_us = end_us;
    a->misses     = 0;
    a->used       = true;
    return a;
}

void csl_anchor_store(const uint8_t dev[MAC_EUI_LEN], uint16_t phase, uint64_t end_us) {
    (void)anchor_put(dev, phase, end_us);
}

/* The anchor error of the ACK that just placed a's anchor (csl.h struct
 * csl_anchor_err), against the anchor it replaced: sample `was`, refreshed
 * at `then`. The difference of the two samples modulo one period, centred
 * on 0. 32-bit arithmetic while the old sample is less than 71 minutes
 * back, as anchor_guard() (fw-reviewer M1 of #65); an anchor that old has
 * drifted by about 130 ms at 30 ppm, still inside half a period. */
static void anchor_error(const struct anchor *a, uint64_t was, uint64_t then, bool stamp_ok) {
    g.aerr.slot = (uint8_t)(a - g.anchors);
    if (!stamp_ok || a->refresh_us < then) {
        g.aerr.kind = CSL_AERR_NO_STAMP;
        return;
    }
    /* Two ACKs less than a period apart can place the new sample before
     * the old one. */
    bool     back = a->sample_us < was;
    uint64_t d    = back ? was - a->sample_us : a->sample_us - was;
    uint32_t mod  = d <= UINT32_MAX ? (uint32_t)d % CSL_PERIOD_US : (uint32_t)(d % CSL_PERIOD_US);
    if (back && mod != 0u) {
        mod = CSL_PERIOD_US - mod;
    }
    int32_t  err = mod >= CSL_PERIOD_US / 2u ? (int32_t)mod - (int32_t)CSL_PERIOD_US : (int32_t)mod;
    uint64_t age = a->refresh_us - then;
    g.aerr.kind  = CSL_AERR_OK;
    g.aerr.err_us = err;
    g.aerr.age_ms = age <= UINT32_MAX          ? (uint32_t)age / 1000u
                    : age / 1000u > UINT32_MAX ? UINT32_MAX
                                               : (uint32_t)(age / 1000u);
}

/* The fourth miss in a row drops the anchor (misses reaches
 * CSL_ANCHOR_MISSES); the seq history stays. */
static void anchor_miss(const struct neighbor *n) {
    struct anchor *a = nb_dev(n);
    if (a && a->misses < CSL_ANCHOR_MISSES) {
        a->misses++;
    }
}

/* The anchor a job of n may use, and whether its guard is widened. No
 * miss in a row: the anchor. One: the anchor again with
 * CSL_WIDE_GUARD_FACTOR times the guard, which costs about 44 wake-up
 * frames (11 with the 10 ms guard of fa9331f) instead of the full
 * train's 248 (row 46: a single lost ACK sent the retry on the full
 * train). Two or more: none, the full train, which
 * finds a device that rebooted at a new phase, since its uplinks do not
 * show it (freedo anchorForJob with the bootstrap flag goes there after
 * one). A device that pairs again loses its anchor at once (#42,
 * csl_anchor_forget()). */
static struct anchor *anchor_for(const struct neighbor *n, bool *wide) {
    struct anchor *a = nb_dev(n);
    if (!a || a->misses > 1u) {
        return NULL;
    }
    *wide = a->misses == 1u;
    return a;
}

/* Half the wake train around a sample: the base guard plus the clock error
 * that can have built up since the last refresh, times
 * CSL_WIDE_GUARD_FACTOR for a wide retry (src/csl_guard.h, S3-1). */
static uint32_t anchor_guard(const struct anchor *a, uint64_t sample_us, bool wide) {
    return csl_guard_us(sample_us > a->refresh_us ? sample_us - a->refresh_us : 0u, wide);
}

/* The wake window of a train on anchor a around its sample (S3-1 guard,
 * #91 phase): csl_steer_window() (src/csl_steer.h) with the device's
 * predicted drift since the anchor's refresh, on CSL_STEER_PHASE_US, or
 * for a wide retry (one miss before it) on CSL_STEER_RETRY_PHASE_US, so
 * that a first attempt whose sample fell in the dead zone does not put
 * the retry there as well (src/csl_steer.h "Retry phase"). The guard,
 * the window's end and the shift's bound (under one step) are the same on
 * either phase, so are coverage and cost. cap: the longest window
 * (CSL_PSA_SPAN_MAX_US in a PSA build, G5; UINT32_MAX: none); a cut one
 * never starts before the uncut one would, so a sample that schedule()
 * found with the uncut window is found by start() as well. */
struct window {
    uint64_t start, end;
    uint32_t shift;
    bool     capped, drift; /* drift: a drift estimate went into the prediction */
};

_Static_assert(CSL_GUARD_MAX_US * 2u + CSL_STEER_STEP_US < INT32_MAX, "the window is 32-bit");

/* False if the window would start before `from` (or before time 0). */
static bool anchor_window(const struct anchor *a,
                          uint64_t             sample,
                          uint32_t             guard,
                          bool                 wide,
                          uint32_t             cap,
                          uint64_t             from,
                          struct window       *w) {
    const struct csl_drift *d = &g.drift[a - g.anchors];
    int32_t drift = csl_drift_offset_us(d, sample > a->refresh_us ? sample - a->refresh_us : 0u);
    struct csl_steer_window sw =
        csl_steer_window(guard, drift, cap, wide ? CSL_STEER_RETRY_PHASE_US : CSL_STEER_PHASE_US);
    if (sample < from + sw.lead_us) {
        return false;
    }
    w->start  = sample - sw.lead_us;
    w->end    = w->start + sw.span_us;
    w->shift  = sw.shift;
    w->capped = sw.capped;
    w->drift  = d->weight_s != 0u;
    return true;
}

/* The first sample whose window (above) starts at or after `from`. A
 * closer one would get a train that starts late; the job waits one more
 * period. The periods since the anchor's sample are counted in 32 bits
 * while that sample is less than 71 minutes back (as above, M1). */
static uint64_t anchor_next_sample(
    const struct anchor *a, uint64_t from, bool wide, uint32_t cap, struct window *w) {
    uint64_t sample   = a->sample_us;
    uint64_t earliest = from + CSL_SAMPLE_GUARD_US;
    if (sample < earliest) {
        uint64_t behind  = earliest - sample - 1u; /* periods: ceil((behind + 1) / period) */
        uint64_t periods = behind <= UINT32_MAX ? (uint64_t)((uint32_t)behind / CSL_PERIOD_US)
                                                : behind / CSL_PERIOD_US;
        sample += (periods + 1u) * CSL_PERIOD_US;
    }
    /* A window starts at most half a period plus a step before its sample:
     * one more period at most. */
    while (!anchor_window(a, sample, anchor_guard(a, sample, wide), wide, cap, from, w)) {
        sample += CSL_PERIOD_US;
    }
    return sample;
}

/* --- MAC sequence numbers (#66, csl.h) --------------------------------------- */
static bool seq_in(const uint8_t *set, unsigned n, uint8_t seq) {
    for (unsigned i = 0; i < n; i++) {
        if (set[i] == seq) {
            return true;
        }
    }
    return false;
}

/* Newest first; the oldest drops out. A seq already held stays where it is
 * (a device does not record a duplicate either). */
static void seq_record(uint8_t *set, unsigned n, uint8_t seq) {
    if (!seq_in(set, n, seq)) {
        memmove(set + 1, set, n - 1u);
        set[0] = seq;
    }
}

/* The Data frame of job j to n went on the air, or may have (its send
 * failed part way), and no Enhanced ACK confirmed it: the seq may be held
 * anyway (#66 review L2, N2). A broadcast's goes in the broadcast set; a
 * unicast's in dst's history, as if ACKed (a lost ACK is the likely case,
 * and a retry keeps its seq, so recording it at once equals recording it
 * after the last attempt). A device without an entry gets a free one,
 * without an anchor; with the table full nothing is evicted for a seq it
 * may not hold. Not on the timing path: after the ACK window, or after a
 * failed send. */
static void seq_unconfirmed(const struct neighbor *n, const struct job *j) {
    if (j->kind == KIND_BROADCAST) {
        seq_record(g.bcast_seqs, CSL_SEQ_BCAST_HIST, j->seq);
        return;
    }
    struct anchor *a = nb_dev(n);
    for (unsigned i = 0; !a && i < CSL_ANCHORS; i++) {
        if (!g.anchors[i].used) {
            a = &g.anchors[i];
            memset(a, 0, sizeof *a);
            memcpy(a->dev, n->dst, MAC_EUI_LEN);
            csl_drift_reset(&g.drift[i]);      /* a free entry: none (csl_init()) */
            a->misses     = CSL_ANCHOR_MISSES; /* no anchor */
            a->refresh_us = csl_port_now();
            a->used       = true;
            anchor_bind(a, n->dst);
        }
    }
    if (a) {
        seq_record(a->seqs, CSL_SEQ_HIST, j->seq);
    }
}

/* The random start. seq_seed_try(): from csl_port_seq_seed(), if it has a
 * byte now. seq_seed_backoff(): from csl_port_random(), the backoff source,
 * in constant time. Neither waits. */
static void seq_seed_try(void) {
    uint8_t seed = 0;
    if (!g.seq_seeded && csl_port_seq_seed(&seed)) {
        g.seq        = seed;
        g.seq_seeded = true;
    }
}

static void seq_seed_backoff(void) {
    if (!g.seq_seeded) {
        uint32_t r   = csl_port_random();
        g.seq        = (uint8_t)(r ^ r >> 8 ^ r >> 16 ^ r >> 24);
        g.seq_seeded = true;
    }
}

/* The next seq but 0 (stock skips 0 as well, and a history slot of 0 means
 * empty). Seeded first if it is not yet. */
static uint8_t seq_next(void) {
    seq_seed_try();
    seq_seed_backoff();
    uint8_t seq = g.seq++;
    return seq ? seq : g.seq++;
}

/* The seq of a new frame. A unicast skips the seqs dst may still hold: the
 * ones it ACKed from us and the recent broadcasts; at most 18 are skipped
 * (and a 0), so this ends within 20 steps. A broadcast skips the recent
 * broadcasts and takes the first seq that no device holds within
 * CSL_SEQ_BCAST_SEARCH steps, else the first that only devices hold (a
 * device that holds it drops this broadcast; 64 devices may hold up to 384
 * entries, more than there are seqs). */
static uint8_t seq_take(const struct neighbor *n, bool broadcast) {
    if (!broadcast) {
        const struct anchor *a = nb_dev(n);
        for (;;) {
            uint8_t seq = seq_next();
            if (!seq_in(g.bcast_seqs, CSL_SEQ_BCAST_HIST, seq)
                && !(a && seq_in(a->seqs, CSL_SEQ_HIST, seq))) {
                return seq;
            }
        }
    }
    uint8_t held[256u / 8u] = {0};
    for (unsigned i = 0; i < CSL_ANCHORS; i++) {
        if (g.anchors[i].used) {
            for (unsigned k = 0; k < CSL_SEQ_HIST; k++) {
                uint8_t v = g.anchors[i].seqs[k];
                held[v >> 3] |= (uint8_t)(1u << (v & 7u));
            }
        }
    }
    uint8_t first = 0;
    for (unsigned step = 0; step < CSL_SEQ_BCAST_SEARCH || first == 0; step++) {
        uint8_t seq = seq_next();
        if (seq_in(g.bcast_seqs, CSL_SEQ_BCAST_HIST, seq)) {
            continue;
        }
        if (!(held[seq >> 3] & (1u << (seq & 7u)))) {
            return seq;
        }
        if (first == 0) {
            first = seq;
        }
    }
    return first;
}

/* --- Job pool and queues (freedo :1124-1212) -------------------------------- */
static void pool_init(void) {
    for (unsigned i = 0; i < POOL_SLOTS; i++) {
        mbedtls_platform_zeroize(g.jobs[i].body, sizeof g.jobs[i].body);
        g.jobs[i].next = i + 1u < POOL_SLOTS ? (uint8_t)(i + 1u) : JOB_NONE;
    }
    g.free_head  = 0;
    g.free_count = POOL_SLOTS;
    for (unsigned i = 0; i < CSL_NEIGHBORS; i++) {
        g.nb[i].used     = false;
        g.nb[i].head     = JOB_NONE;
        g.nb[i].tail     = JOB_NONE;
        g.nb[i].count    = 0;
        g.nb[i].anchor   = ANCHOR_NONE;
        g.nb[i].air_wait = false;
    }
    g.cursor      = 0;
    g.state       = ST_IDLE;
    g.pair_credit = false;
#if RADIO_FP_COALESCE
    g.fp.armed  = false;
    g.fp.active = false;
#endif
}

void csl_init(const struct csl_config *cfg) {
    memset(&g, 0, sizeof g);
    g.cfg           = *cfg;
    g.counter       = cfg->counter;
    g.counter_limit = cfg->counter_limit;
    /* Seeded on the next csl_step() or the first seq taken (#66). The
     * history goes too: the next seed is a new random start, as stock's
     * after a reboot. */
    g.seed_by_us = csl_port_now() + CSL_SEQ_SEED_WAIT_US;
    pool_init();
}

void csl_flush(void) {
    pool_init();
}

uint32_t csl_counter(void) {
    return g.counter;
}

void csl_set_counter_limit(uint32_t limit) {
    if (limit > g.counter_limit) {
        g.counter_limit = limit;
    }
}

uint32_t csl_counter_limit(void) {
    return g.counter_limit;
}

/* One slot stays free for a broadcast while none is queued, so that Data
 * frames for a device that does not answer cannot keep a Router
 * Advertisement out. Broadcasts use queue 0 (nb_find). */
static unsigned reserved(void) {
    return g.nb[0].count == 0 ? 1u : 0u;
}

unsigned csl_free_jobs(void) {
    return g.free_count > reserved() ? g.free_count - reserved() : 0u;
}

/* The queue of dst. Slot 0 is kept for broadcasts, so that devices
 * with queued frames cannot keep a Router Advertisement out. */
static struct neighbor *nb_find(const uint8_t dst[MAC_EUI_LEN], bool create) {
    bool             bcast = memcmp(dst, bcast_dst, MAC_EUI_LEN) == 0;
    unsigned         lo = bcast ? 0u : 1u, hi = bcast ? 1u : CSL_NEIGHBORS;
    struct neighbor *free_slot = NULL;
    for (unsigned i = lo; i < hi; i++) {
        struct neighbor *n = &g.nb[i];
        if (n->used && memcmp(n->dst, dst, MAC_EUI_LEN) == 0) {
            return n;
        }
        if (!n->used && !free_slot) {
            free_slot = n;
        }
    }
    if (!create || !free_slot) {
        return NULL;
    }
    free_slot->used = true;
    memcpy(free_slot->dst, dst, MAC_EUI_LEN);
    free_slot->head       = JOB_NONE;
    free_slot->tail       = JOB_NONE;
    free_slot->count      = 0;
    free_slot->not_before = 0;
    free_slot->air_wait   = false;
    /* The one scan of the anchor table for this queue; anchor_bind() keeps
     * the index from here on. */
    struct anchor *a  = dev_find(dst);
    free_slot->anchor = a ? (uint8_t)(a - g.anchors) : ANCHOR_NONE;
    return free_slot;
}

#if RADIO_FP_COALESCE
static void fp_reseal(const uint8_t dst[MAC_EUI_LEN], unsigned flags);
#endif

static bool enqueue(const uint8_t  dst[MAC_EUI_LEN],
                    uint8_t        kind,
                    const uint8_t *body,
                    size_t         len,
                    size_t         max,
                    uint16_t       id,
                    unsigned       flags,
                    enum csl_key   key) {
    if (len == 0 || len > max || key >= CSL_KEY_COUNT || g.free_head == JOB_NONE
        || (kind == KIND_DATA && csl_free_jobs() == 0)) {
        return false;
    }
    struct neighbor *n = nb_find(dst, true);
    if (!n) {
        return false;
    }
    uint8_t     idx = g.free_head;
    struct job *j   = &g.jobs[idx];
    g.free_head     = j->next;
    g.free_count--;

    memset(j, 0, offsetof(struct job, body));
    j->next  = JOB_NONE;
    j->kind  = kind;
    j->flags = (uint8_t)flags;
    j->key   = (uint8_t)key;
    j->id    = id;
    j->born  = (uint16_t)(csl_port_now() >> BORN_SHIFT);
    j->len   = (uint8_t)len;
    memcpy(j->body, body, len);

    if (n->tail == JOB_NONE) {
        n->head = idx;
    } else {
        g.jobs[n->tail].next = idx;
    }
    n->tail = idx;
    n->count++;
    return true;
}

bool csl_enqueue_data(const uint8_t  dst[MAC_EUI_LEN],
                      const uint8_t *body,
                      size_t         len,
                      uint16_t       id,
                      unsigned       flags,
                      enum csl_key   key) {
    if (memcmp(dst, bcast_dst, MAC_EUI_LEN) == 0 || memcmp(dst, g.cfg.own, MAC_EUI_LEN) == 0) {
        return false;
    }
#if RADIO_FP_COALESCE
    if (!enqueue(dst, KIND_DATA, body, len, MAC_DATA_MAX_DGRAM, id, flags, key)) {
        return false;
    }
    fp_reseal(dst, flags);
    return true;
#else
    return enqueue(dst, KIND_DATA, body, len, MAC_DATA_MAX_DGRAM, id, flags, key);
#endif
}

bool csl_enqueue_broadcast(
    const uint8_t *pkt, size_t len, uint16_t id, unsigned flags, enum csl_key key) {
    return enqueue(bcast_dst, KIND_BROADCAST, pkt, len, MAC_BCAST_MAX_PKT, id, flags, key);
}

unsigned csl_broadcasts_queued(void) {
    return g.nb[0].used ? g.nb[0].count : 0u;
}

bool csl_room_for_broadcasts(unsigned n) {
    return g.free_count >= n;
}

unsigned csl_pairing_jobs(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < CSL_NEIGHBORS; i++) {
        if (!g.nb[i].used) {
            continue;
        }
        for (uint8_t idx = g.nb[i].head; idx != JOB_NONE; idx = g.jobs[idx].next) {
            n += (g.jobs[idx].flags & CSL_JOB_PAIRING) != 0;
        }
    }
    return n;
}

static void nb_pop(struct neighbor *n);

/* A job dropped from outside a transaction (csl_drop_*): its report
 * carries nothing of the transaction in flight, which may be another
 * queue's. */
static void report_dropped(const struct neighbor *n, const struct job *j) {
    struct csl_report r = {
        .id      = j->id,
        .outcome = CSL_ABANDONED,
        .final   = true,
        .attempt = j->attempts,
        .seq     = j->seq,
    };
    memcpy(r.dst, n->dst, MAC_EUI_LEN);
    csl_port_report(&r);
}

/* Take job idx out of n; prev is the job before it (JOB_NONE: the head). */
static void nb_unlink(struct neighbor *n, uint8_t prev, uint8_t idx) {
    if (prev == JOB_NONE) {
        nb_pop(n);
        n->air_wait = false; /* a new head: schedule() looks again */
        return;
    }
    g.jobs[prev].next = g.jobs[idx].next;
    if (n->tail == idx) {
        n->tail = prev;
    }
    n->count--; /* prev stays: the queue is not empty */
    if (g.jobs[idx].flags & CSL_JOB_PAIRING) {
        mbedtls_platform_zeroize(g.jobs[idx].body, sizeof g.jobs[idx].body);
    }
    g.jobs[idx].next = g.free_head;
    g.free_head      = idx;
    g.free_count++;
}

/* csl.h "Drop queued jobs": the jobs of queues [0, queues) that match()
 * accepts. */
static unsigned drop_where(unsigned queues, bool (*match)(const struct job *)) {
    unsigned dropped = 0;
    for (unsigned i = 0; i < queues; i++) {
        struct neighbor *n    = &g.nb[i];
        uint8_t          prev = JOB_NONE;
        uint8_t          idx  = n->used ? n->head : JOB_NONE;
        while (idx != JOB_NONE) {
            struct job *j    = &g.jobs[idx];
            uint8_t     next = j->next;
            bool        mine = prev == JOB_NONE && g.state != ST_IDLE && g.nb_idx == i;
            if (!match(j) || (mine && g.state != ST_WAIT && g.state != ST_LISTEN)) {
                prev = idx;
                idx  = next;
                continue;
            }
            if (mine) {
                /* Set up, nothing on the air: end it. Its counter stays
                 * used (csl_take_seq_counter()). */
                g.state = ST_IDLE;
#if RADIO_FP_COALESCE
                if (g.fp.active) { /* a follow-up whose job goes: not sent */
                    g.fp.active = false;
                    g.stats.fp_miss++;
                    g.stats.fp_late++;
                }
#endif
                if (j->flags & CSL_JOB_PAIRING) {
                    mbedtls_platform_zeroize(g.frame, sizeof g.frame);
                }
            }
            if (j->kind == KIND_BROADCAST && (j->flags & CSL_JOB_PAIRING)) {
                g.pair_credit = false; /* the copy it admitted is going too */
            }
            report_dropped(n, j);
            nb_unlink(n, prev, idx);
            dropped++;
            idx = next;
        }
    }
    return dropped;
}

static bool plain_broadcast(const struct job *j) {
    return j->kind == KIND_BROADCAST && !(j->flags & CSL_JOB_PAIRING);
}

static bool pairing_job(const struct job *j) {
    return (j->flags & CSL_JOB_PAIRING) != 0;
}

unsigned csl_drop_plain_broadcasts(void) {
    return drop_where(1u, plain_broadcast); /* queue 0 holds the broadcasts */
}

unsigned csl_drop_pairing(void) {
    return drop_where(CSL_NEIGHBORS, pairing_job);
}

unsigned csl_airtime_waiting(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < CSL_NEIGHBORS; i++) {
        n += g.nb[i].used && g.nb[i].air_wait;
    }
    return n;
}

bool csl_take_seq_counter(uint8_t *seq, uint32_t *counter) {
    if (g.counter >= g.counter_limit) {
        return false;
    }
    /* Not seeded yet (an idle csl_step() normally has): the backoff source,
     * so that the beacon's deadline never waits for the DRBG. */
    seq_seed_backoff();
    *seq     = seq_next();
    *counter = g.counter++;
    if (g.state != ST_IDLE) {
        /* finish(CSL_BUSY) puts the counter back to counter_before; from
         * now on that would hand out this one again. */
        g.counter_before = g.counter;
    }
    return true;
}

/* Remove the head job of a queue. */
static void nb_pop(struct neighbor *n) {
    uint8_t idx = n->head;
    n->head     = g.jobs[idx].next;
    if (n->head == JOB_NONE) {
        n->tail = JOB_NONE;
    }
    n->count--;
    if (n->count == 0) {
        n->used = false;
    }
    if (g.jobs[idx].flags & CSL_JOB_PAIRING) {
        mbedtls_platform_zeroize(g.jobs[idx].body, sizeof g.jobs[idx].body);
    }
    g.jobs[idx].next = g.free_head;
    g.free_head      = idx;
    g.free_count++;
}

/* --- Transaction ----------------------------------------------------------- */
static void
report(const struct neighbor *n, const struct job *j, enum csl_outcome outcome, bool final) {
    struct csl_report r = {
        .id          = j->id,
        .outcome     = outcome,
        .final       = final,
        .anchored    = g.anchored,
        .attempt     = j->attempts,
        .wake_frames = g.sent,
        .seq         = j->seq,
        .air_us      = g.air_us,
        .anchor      = g.aerr,
    };
#if RADIO_FP_COALESCE
    if (g.fp.active && outcome != CSL_ABANDONED) {
        r.follow = true;
        r.follow_us =
            g.fp.data_us > g.fp.ack_end_us ? (uint32_t)(g.fp.data_us - g.fp.ack_end_us) : 0u;
    }
#endif
    memcpy(r.dst, n->dst, MAC_EUI_LEN);
    csl_port_report(&r);
}

/* Drop the head job for good, and with it the rest of its datagram. */
static void drop_datagram(struct neighbor *n, enum csl_outcome outcome) {
    uint16_t id = g.jobs[n->head].id;
    if (g.jobs[n->head].kind == KIND_BROADCAST) {
        g.pair_credit = false; /* the copy behind it, if any, goes with it (same id) */
    }
    report(n, &g.jobs[n->head], outcome, true);
    nb_pop(n);
    g.sent   = 0;
    g.air_us = 0; /* the rest of the datagram never ran */
    while (n->used && n->head != JOB_NONE && g.jobs[n->head].id == id) {
        report(n, &g.jobs[n->head], CSL_ABANDONED, true);
        nb_pop(n);
    }
}

/* End the transaction in flight. */
#if RADIO_FP_COALESCE
/* A follow-up (#76) is counted, and its job, once a follow-up went or may
 * have gone as an attempt (anything but a busy listen, which is none),
 * gets its CSL_ATTEMPTS trained attempts on top (JOB_FOLLOWED). The
 * transaction's own end is finish_txn(), which reads g.fp.active for the
 * report, the retry gap and the attempts. */
static void finish_txn(enum csl_outcome outcome);

static void finish(enum csl_outcome outcome) {
    if (g.fp.active) {
        struct job *j = &g.jobs[g.nb[g.nb_idx].head];
        if (outcome == CSL_DELIVERED) {
            g.stats.fp_ok++;
        } else {
            g.stats.fp_miss++;
            if (outcome == CSL_BUSY) {
                g.stats.fp_busy++;
            } else {
                g.stats.fp_no_ack++;
            }
            if (outcome != CSL_BUSY || j->busy + 1u >= CSL_LBT_BUSY_MAX) {
                j->flags |= JOB_FOLLOWED;
            }
        }
    }
    finish_txn(outcome);
    g.fp.active = false;
}

static void finish_txn(enum csl_outcome outcome) {
#else
static void finish(enum csl_outcome outcome) {
#endif
    struct neighbor *n   = &g.nb[g.nb_idx];
    struct job      *j   = &g.jobs[n->head];
    uint64_t         now = csl_port_now();
    g.state              = ST_IDLE;
    if (j->flags & CSL_JOB_PAIRING) {
        mbedtls_platform_zeroize(g.frame, sizeof g.frame); /* a retry seals it again */
    }
    if (outcome == CSL_DELIVERED) {
        report(n, j, outcome, true);
        nb_pop(n);
        return;
    }
    if (outcome == CSL_BUSY && ++j->busy < CSL_LBT_BUSY_MAX) {
        /* Nothing went out: the counter is free again, and this was no
         * attempt. The next listen comes after a random deferral (csl.h
         * CSL_DEFER_*): on an anchor one of the device's next samples, else
         * a multiple of CSL_LBT_RETRY_US. */
        g.counter = g.counter_before;
        j->attempts--;
        report(n, j, outcome, false);
        uint32_t r    = csl_port_random();
        n->not_before = now + CSL_LBT_RETRY_US
                        + (g.anchored ? (uint64_t)(r % CSL_DEFER_PERIODS) * CSL_PERIOD_US
                                      : (uint64_t)(r % CSL_DEFER_SLOTS) * CSL_LBT_RETRY_US);
        g.stats.deferrals++;
        return;
    }
    j->busy = 0;
#if RADIO_FP_COALESCE
    if (outcome == CSL_NO_KEY
        || j->attempts >= CSL_ATTEMPTS + ((j->flags & JOB_FOLLOWED) ? 1u : 0u)) {
        drop_datagram(n, outcome);
        return;
    }
    report(n, j, outcome, false);
    /* A follow-up that got no ACK: the device most likely slept; its train
     * goes on the next sample (csl.h "Frame Pending coalescing"). */
    n->not_before = now + (g.fp.active ? 0u : CSL_RETRY_GAP_US);
#else
    if (outcome == CSL_NO_KEY || j->attempts >= CSL_ATTEMPTS) {
        drop_datagram(n, outcome);
        return;
    }
    report(n, j, outcome, false);
    n->not_before = now + CSL_RETRY_GAP_US;
#endif
}

/* Seal the head job of n into g.frame. */
static bool build_frame(struct neighbor *n, struct job *j) {
    const struct ccm_key *k = g.cfg.key[j->key];
    if (!k || !k->set) {
        return false;
    }
    if (!j->seq_set) { /* a retry keeps its seq */
        j->seq     = seq_take(n, j->kind == KIND_BROADCAST);
        j->seq_set = true;
    }
    g.counter_before = g.counter;
    uint32_t counter = g.counter++;
    size_t   len;
    if (j->kind == KIND_BROADCAST) {
        len = mac_build_broadcast(k,
                                  g.frame,
                                  sizeof g.frame,
                                  (j->flags & CSL_JOB_PENDING) != 0,
                                  j->seq,
                                  g.cfg.own,
                                  counter,
                                  j->body,
                                  j->len);
    } else {
        /* Frame Pending: more fragments follow, or another frame for this
         * device waits behind this one (freedo docs/PROTOCOL.md:1326-1330). */
        bool pending = (j->flags & CSL_JOB_MORE) || n->count > 1;
        len          = mac_build_data(k,
                                      g.frame,
                                      sizeof g.frame,
                                      pending,
                                      j->seq,
                                      n->dst,
                                      g.cfg.own,
                                      counter,
                                      j->body,
                                      j->len);
    }
    g.frame_len = (uint8_t)len;
    return len != 0;
}

/* Set up the timing of the head job of neighbour i (freedo cslStart). No
 * listen before from (now, or later in a PSA build: csl_port_tx_free_at()). */
static void start(unsigned i, uint64_t now, uint64_t from) {
    struct neighbor *n = &g.nb[i];
    struct job      *j = &g.jobs[n->head];

    g.nb_idx      = (uint8_t)i;
    g.cursor      = (uint8_t)((i + 1u) % CSL_NEIGHBORS);
    g.sent        = 0;
    g.air_us      = 0;
    g.aerr.kind   = CSL_AERR_NONE;
    g.saw_invalid = false;
    g.anchored    = false;
    n->air_wait   = false;
    if (j->kind == KIND_BROADCAST) {
        /* Admitted with its copy, or the copy that was (csl.h "Airtime
         * admission"). */
        g.pair_credit = (j->flags & CSL_JOB_PENDING) != 0;
    }
    j->attempts++;
    if (!build_frame(n, j)) {
        g.state = ST_WAIT; /* finish() expects a transaction */
        finish(CSL_NO_KEY);
        return;
    }
#if RADIO_FP_COALESCE
    g.fp.counter = g.counter - 1u; /* build_frame() took it */
#endif

    uint32_t       lead = csl_port_random() % CSL_LBT_SLOTS * CSL_LBT_SLOT_US + CSL_LBT_LISTEN_US;
    bool           wide = false;
    struct anchor *a    = j->kind == KIND_DATA ? anchor_for(n, &wide) : NULL;
    /* Ton (csl.h CSL_PSA_SPAN_MAX_US, G5): a full train keeps its start,
     * an anchored one stays centred on the sample (anchor_window()). */
#if RADIO_PSA
    uint32_t cap = CSL_PSA_SPAN_MAX_US(g.frame_len);
#else
    uint32_t cap = UINT32_MAX;
#endif
    if (a) {
        struct window w;
        (void)anchor_next_sample(a, from + lead, wide, cap, &w);
        g.start_us    = w.start;
        g.wake_end_us = w.end;
        g.anchored    = true;
        g.stats.anchored++;
        g.stats.steered += w.shift != 0u;
        g.stats.shift_us += w.shift;
        g.stats.no_drift += !w.drift;
        g.stats.wide += wide;
        g.stats.capped += w.capped;
    } else {
        g.start_us    = from + lead;
        g.wake_end_us = g.start_us + (j->kind == KIND_DATA ? CSL_BOOTSTRAP_US : CSL_PERIOD_US);
        if (g.wake_end_us - g.start_us > cap) {
            g.wake_end_us = g.start_us + cap;
            g.stats.capped++;
        }
    }
    (void)now;
    g.listen_us   = g.start_us - CSL_LBT_LISTEN_US;
    g.deadline_us = g.wake_end_us + CSL_ACK_WINDOW_US + CSL_TXN_MARGIN_US;
    g.state       = ST_WAIT;
}

/* --- Airtime admission (csl.h, src/airtime.h) ------------------------------ */
/* The most a train of span_us can charge, with its frame (csl.h "Airtime
 * admission"). 32-bit: span_us is at most CSL_BOOTSTRAP_US, the result
 * at most 301 x 3.8 ms + 22 ms. */
static uint32_t train_cost(uint32_t span_us) {
    uint32_t frames = span_us / CSL_WAKE_AIR_US + 2u;
    if (frames > CSL_WAKE_CAP + 1u) {
        frames = CSL_WAKE_CAP + 1u;
    }
#if RADIO_PSA
    /* Charged by span (src/cc110l.c psa_check(), G7): from the first wake-up
     * frame's start to the frame's end, at most the span plus what can
     * follow it (csl.h CSL_PSA_SPAN_MAX_US) and at most PSA_TON_PLAN_US for
     * a train start() cut, plus PSA_SETUP_US for every frame after the
     * first. */
    uint32_t held = span_us + 2u * AIRTIME_FRAME_US(MAC_WAKE_LEN) + AIRTIME_FRAME_US(MAC_FRAME_MAX)
                    + CSL_PSA_SLACK_US;
    if (held > PSA_TON_PLAN_US) {
        held = PSA_TON_PLAN_US;
    }
    return held + frames * PSA_SETUP_US;
#else
    return frames * AIRTIME_FRAME_US(MAC_WAKE_LEN) + AIRTIME_FRAME_US(MAC_FRAME_MAX);
#endif
}
_Static_assert((uint64_t)(CSL_WAKE_CAP + 1u) * AIRTIME_FRAME_US(MAC_WAKE_LEN) * 2u
                       + 2u * AIRTIME_FRAME_US(MAC_FRAME_MAX)
                   < UINT32_MAX / 2u,
               "a pair's cost fits 32 bits");

/* The pairing-key copy of a window's advertisement whose first copy (Frame
 * Pending) has started: admitted with it. */
static bool pair_copy(const struct job *j) {
    return g.pair_credit && j->kind == KIND_BROADCAST && (j->flags & CSL_JOB_PAIRING)
           && !(j->flags & CSL_JOB_PENDING);
}

/* Airtime still promised to such a copy while it waits in the broadcast
 * queue: counted against every other transaction. */
static uint32_t pair_reserve(void) {
    const struct neighbor *b = &g.nb[0];
    return b->used && b->head != JOB_NONE && pair_copy(&g.jobs[b->head]) ? train_cost(CSL_PERIOD_US)
                                                                         : 0u;
}

/* May the head job j start a train of span_us now? anchored: on an anchor
 * (wide or not). *used: the hour's airtime, asked of the port once per
 * schedule() (UINT32_MAX: not yet). Thresholds: src/airtime.h. */
static bool admitted(const struct job *j, uint32_t span_us, bool anchored, uint32_t *used) {
    if (pair_copy(j)) {
        return true;
    }
    uint64_t cost = train_cost(span_us);
    uint64_t held = pair_reserve();
    if (j->flags & CSL_JOB_PENDING) {
        cost *= 2u; /* its pairing-key copy follows */
        held = 0u;  /* the reserve is its own, from an earlier attempt */
    }
    bool     high  = (j->flags & (CSL_JOB_PAIRING | CSL_JOB_PENDING | CSL_JOB_HIGH))
                     || (j->kind == KIND_DATA && anchored);
    uint32_t limit = high ? AIRTIME_ADMIT_HIGH_US : AIRTIME_ADMIT_LOW_US;
    if (*used == UINT32_MAX) {
        *used = csl_port_airtime_used_us();
    }
    return (uint64_t)*used + held + cost <= limit;
}

/* The head job of n did not get its airtime: it waits, or, once it has
 * waited CSL_AIRTIME_LIFETIME_US since it was queued, it is dropped with
 * the rest of its datagram (csl.h "Airtime admission"). Not an attempt.
 * Returns when n should be looked at again. */
static uint64_t airtime_wait(struct neighbor *n, uint64_t now) {
    const struct job *j   = &g.jobs[n->head];
    uint16_t          age = (uint16_t)((uint16_t)(now >> BORN_SHIFT) - j->born);
    if (age >= BORN_LIFETIME) {
        g.sent      = 0; /* report() reads the last transaction's */
        g.air_us    = 0;
        g.aerr.kind = CSL_AERR_NONE;
        g.anchored  = false;
        drop_datagram(n, CSL_NO_AIRTIME);
        return now; /* the next datagram of n, if any, at once */
    }
    n->air_wait   = true;
    n->not_before = now + CSL_AIRTIME_RECHECK_US;
    return n->not_before;
}

#if RADIO_FP_COALESCE
/* --- Frame Pending coalescing (#76, csl.h) ----------------------------------- */
/* A job that may follow another without a train, and be followed: a
 * unicast Data frame, not part of pairing. */
static bool fp_eligible(const struct job *j) {
    return j->kind == KIND_DATA && !(j->flags & CSL_JOB_PAIRING);
}

/* The Enhanced ACK of queue idx's device ended at ack_end_us and closed a
 * frame with Frame Pending (had_fp) that was eligible (eligible), sent
 * behind a train (after_follow false) or as a follow-up: arm the next
 * frame's follow-up, if the queue still holds one that may follow. */
static void
fp_arm(uint8_t idx, uint64_t ack_end_us, bool had_fp, bool eligible, bool after_follow) {
    if (!after_follow) {
        g.fp.chain = 0;
    }
    const struct neighbor *n = &g.nb[idx];
    if (!had_fp || !eligible || !n->used || n->head == JOB_NONE || !fp_eligible(&g.jobs[n->head])) {
        return;
    }
    g.stats.fp_pairs++;
    if (g.fp.chain >= CSL_FP_CHAIN_MAX) {
        g.stats.fp_chain_cut++; /* the next one goes behind a train */
        return;
    }
    g.fp.armed      = true;
    g.fp.nb         = idx;
    g.fp.ack_end_us = ack_end_us;
    memcpy(g.fp.dst, n->dst, MAC_EUI_LEN);
}

/* Set up the follow-up of queue i's head job: no backoff, a listen of
 * CSL_FP_LISTEN_US from listen_us, then the Data frame alone (send_data()). */
static void fp_start(unsigned i, uint64_t listen_us) {
    struct neighbor *n = &g.nb[i];
    struct job      *j = &g.jobs[n->head];

    g.nb_idx      = (uint8_t)i;
    g.cursor      = (uint8_t)((i + 1u) % CSL_NEIGHBORS);
    g.sent        = 0;
    g.air_us      = 0;
    g.aerr.kind   = CSL_AERR_NONE;
    g.saw_invalid = false;
    g.anchored    = false;
    n->air_wait   = false;
    g.fp.active   = true;
    g.fp.data_us  = 0;
    g.fp.chain++;
    j->attempts++;
    if (!build_frame(n, j)) {
        g.state = ST_WAIT; /* finish() expects a transaction */
        finish(CSL_NO_KEY);
        return;
    }
    g.fp.counter  = g.counter - 1u;
    g.listen_us   = listen_us;
    g.start_us    = listen_us + CSL_FP_LISTEN_US;
    g.wake_end_us = g.start_us; /* no train */
    g.deadline_us = g.wake_end_us + CSL_ACK_WINDOW_US + CSL_TXN_MARGIN_US;
    g.state       = ST_WAIT;
}

/* The follow-up that is due (g.fp.armed): set up if its Data frame can
 * start within CSL_FP_WINDOW_US of the device's ACK and it fits the hour's
 * airtime as an anchored downlink would (AIRTIME_ADMIT_HIGH_US, the cost
 * of one frame of MAC_FRAME_MAX bytes: no train); else it is a miss and
 * the job goes the normal way. No listen before from (Toff) or before
 * CSL_FP_SETTLE_US after the ACK. True if set up. */
static bool fp_try(uint64_t now, uint64_t from) {
    g.fp.armed         = false;
    struct neighbor *n = &g.nb[g.fp.nb];
#if RADIO_PSA
    /* Not from (Toff after our last transmission): the follow-up is part
     * of the dialogue with the device (owner decision 2026-12-17), so the
     * port says when it may go, csl_port_fp_free_at() below. */
    (void)from;
    uint64_t lst = now;
#else
    uint64_t lst = from > now ? from : now;
#endif
    if (lst < g.fp.ack_end_us + CSL_FP_SETTLE_US) {
        lst = g.fp.ack_end_us + CSL_FP_SETTLE_US;
    }
#if RADIO_PSA
    {
        /* Its Data frame, of at most MAC_FRAME_MAX bytes (not built yet),
         * after the listen: within Toff if the dialogue lets it go then,
         * else at the end of Toff, as any frame. */
        uint64_t fa = csl_port_fp_free_at(g.fp.dst, MAC_FRAME_MAX, lst + CSL_FP_LISTEN_US);
        if (fa > lst) {
            lst = fa;
        }
    }
#endif
    /* The queue is still the device's: it cannot empty and pass to another
     * device before this (no API drops an eligible head job but
     * csl_flush(), which disarms), but a frame without a train goes only to
     * the device that has just ACKed. */
    bool ok = n->used && n->head != JOB_NONE && memcmp(n->dst, g.fp.dst, MAC_EUI_LEN) == 0
              && fp_eligible(&g.jobs[n->head])
              && lst + CSL_FP_LISTEN_US <= g.fp.ack_end_us + CSL_FP_WINDOW_US;
    if (ok) {
        uint64_t used = csl_port_airtime_used_us();
        ok = used + pair_reserve() + AIRTIME_FRAME_US(MAC_FRAME_MAX) <= AIRTIME_ADMIT_HIGH_US;
    }
    if (!ok) {
        g.stats.fp_miss++;
        g.stats.fp_late++;
        return false;
    }
    fp_start(g.fp.nb, lst);
    return true;
}
#endif

/* Pick the neighbour whose train starts first, round-robin on a tie
 * (freedo cslScheduleNext), among those whose transaction fits the hour's
 * airtime. Returns the wait until a queue becomes ready when none is. */
/* Wait between checks while the counter reservation is used up. */
#define COUNTER_WAIT_US 100000u

static uint32_t schedule(uint64_t now) {
    /* Each start() takes one counter (build_frame), so this check covers
     * every attempt (#37). */
    if (g.counter >= g.counter_limit) {
        return COUNTER_WAIT_US;
    }
    /* Flash work is due: stay idle until the radio task has done it and
     * released the hold; it calls csl_step() again on its next pass. */
    if (g.hold) {
        return UINT32_MAX;
    }
    int      best       = -1;
    uint64_t best_start = 0, soonest = UINT64_MAX;
    uint32_t used = UINT32_MAX;
    /* No listen before from: PSA_TOFF_US after our last transmission in a
     * PSA build (G4); start() gets the same value. */
    uint64_t from = now;
#if RADIO_PSA
    uint64_t free_at = csl_port_tx_free_at();
    if (free_at > from) {
        from = free_at;
    }
#endif
#if RADIO_FP_COALESCE
    /* A follow-up goes first: the device listens for it now. */
    if (g.fp.armed && fp_try(now, from)) {
        return 0;
    }
#endif
    for (unsigned step = 0; step < CSL_NEIGHBORS; step++) {
        unsigned         i = (g.cursor + step) % CSL_NEIGHBORS;
        struct neighbor *n = &g.nb[i];
        if (!n->used || n->count == 0) {
            continue;
        }
        if (n->not_before > now) {
            soonest = n->not_before < soonest ? n->not_before : soonest;
            continue;
        }
        const struct job *j    = &g.jobs[n->head];
        uint64_t          st   = from;
        bool              wide = false;
        struct anchor    *a    = j->kind == KIND_DATA ? anchor_for(n, &wide) : NULL;
        uint32_t          span = j->kind == KIND_DATA ? CSL_BOOTSTRAP_US : CSL_PERIOD_US;
        if (a) {
            /* start() takes a lead of at most CSL_LBT_MAX_US, and its window
             * (cut to Ton in a PSA build) never starts before this uncut
             * one: its sample is this one or earlier, so its guard is at
             * most this one, and its span at most twice that plus the
             * steering's shift, under one step (#91). */
            struct window w;
            uint64_t sample = anchor_next_sample(a, from + CSL_LBT_MAX_US, wide, UINT32_MAX, &w);
            st              = w.start;
            span            = 2u * anchor_guard(a, sample, wide) + CSL_STEER_STEP_US - 1u;
        }
        if (!admitted(j, span, a != NULL, &used)) {
            uint64_t again = airtime_wait(n, now);
            soonest        = again < soonest ? again : soonest;
            continue;
        }
        n->air_wait = false;
        if (best < 0 || st < best_start) {
            best       = (int)i;
            best_start = st;
        }
    }
    if (best >= 0) {
        /* The first seq after csl_init() is random (#66): the job waits
         * for csl_port_seq_seed() for up to CSL_SEQ_SEED_WAIT_US; then
         * seq_next() seeds from csl_port_random(). */
        if (!g.seq_seeded && now < g.seed_by_us) {
            seq_seed_try();
            if (!g.seq_seeded) {
                uint64_t left = g.seed_by_us - now;
                return left < CSL_SEQ_SEED_RETRY_US ? (uint32_t)left : CSL_SEQ_SEED_RETRY_US;
            }
        }
        start((unsigned)best, now, from);
        return 0;
    }
    if (soonest == UINT64_MAX) {
        return UINT32_MAX;
    }
    return soonest - now > UINT32_MAX - 1u ? UINT32_MAX - 1u : (uint32_t)(soonest - now);
}

static unsigned tx_flags(const struct job *j) {
    return (j->flags & CSL_JOB_PAIRING) ? TXGATE_PAIRING : 0u;
}

/* csl_port_send(), and the frame's charge counted for the report (S2-2):
 * only a frame the port says it sent, as the driver charges only those it
 * keys. */
static bool port_send(const uint8_t *frame, size_t len, unsigned flags) {
    if (!csl_port_send(frame, len, flags)) {
        return false;
    }
    g.air_us += AIRTIME_FRAME_US(len);
    return true;
}

static bool send_wake(const struct neighbor *n, const struct job *j, uint16_t rendezvous) {
    uint8_t w[MAC_WAKE_LEN];
    /* The short address is the first two address bytes swapped (freedo
     * tado/net.go:57-64, cslParseTx :1696); ff ff wakes every device. */
    uint8_t dst_short[2] = {n->dst[1], n->dst[0]};
    mac_build_wakeup(w, g.cfg.pan, j->seq, dst_short, rendezvous);
    /* The first frame of the train carries the listen's last sample. */
    return port_send(w, sizeof w, tx_flags(j) | (g.sent == 0 ? CSL_SEND_CCA : 0u));
}

#if RADIO_PSA && RADIO_FP_COALESCE
/* csl_port_tx_free_at() for the transaction set up; for a follow-up, the
 * dialogue's answer for its Data frame at its start (g.start_us, or now if
 * later): csl_port_fp_free_at() (owner decision 2026-12-17). */
static uint64_t txn_free_at(uint64_t now) {
    if (g.fp.active) {
        return csl_port_fp_free_at(g.fp.dst, g.frame_len, g.start_us > now ? g.start_us : now);
    }
    return csl_port_tx_free_at();
}
#endif

#if RADIO_PSA
/* Our last transmission (an Enhanced ACK, a beacon) ended less than
 * PSA_TOFF_US ago: the transaction set up does not start; it waits until
 * free_at, with no attempt counted and nothing reported (G4). */
static void toff_wait(struct neighbor *n, struct job *j, uint64_t free_at) {
    g.state   = ST_IDLE;
    g.counter = g.counter_before;
    j->attempts--;
    if (j->flags & CSL_JOB_PAIRING) {
        mbedtls_platform_zeroize(g.frame, sizeof g.frame);
    }
    n->not_before = free_at;
    g.stats.toff_waits++;
#if RADIO_FP_COALESCE
    if (g.fp.active) { /* an ACK of ours came first: the job goes the normal way */
        g.fp.active = false;
        g.stats.fp_miss++;
        g.stats.fp_busy++;
    }
#endif
}
#endif

/* The last wake-up frame, then the Data frame at once (freedo cslSendData). */
static void send_data(void) {
    struct neighbor *n = &g.nb[g.nb_idx];
    struct job      *j = &g.jobs[n->head];
#if RADIO_FP_COALESCE
    if (g.fp.active) {
        /* A follow-up: the Data frame alone, first after its listen, with
         * the listen's last sample (CSL_SEND_CCA); in a PSA build marked as
         * the follow-up (CSL_SEND_FOLLOWUP), the one frame of the task the
         * driver may let go within Toff as part of the dialogue. */
        unsigned fl = tx_flags(j) | CSL_SEND_CCA;
#if RADIO_PSA
        fl |= CSL_SEND_FOLLOWUP;
#endif
        g.fp.data_us = csl_port_now();
        if (!port_send(g.frame, g.frame_len, fl)) {
            if (csl_port_send_cca_busy()) {
                finish(CSL_BUSY);
                return;
            }
            seq_unconfirmed(n, j); /* part of it may have gone out */
            finish(CSL_TX_FAILED);
            return;
        }
        g.data_sent_us  = csl_port_now();
        g.window_end_us = g.data_sent_us + CSL_ACK_WINDOW_US;
        g.state         = ST_ACK;
        return;
    }
#endif
    if (g.sent == 0 || !send_wake(n, j, 0)) {
        finish(CSL_TX_FAILED);
        return;
    }
    if (!port_send(g.frame, g.frame_len, tx_flags(j))) {
        seq_unconfirmed(n, j); /* part of it may have gone out (#66 review L2, N2) */
        finish(CSL_TX_FAILED);
        return;
    }
    g.sent++;
    if (j->kind == KIND_BROADCAST) {
        seq_unconfirmed(n, j); /* every device may take it */
        finish(CSL_DELIVERED);
        return;
    }
    g.data_sent_us  = csl_port_now();
    g.window_end_us = g.data_sent_us + CSL_ACK_WINDOW_US;
    g.state         = ST_ACK;
}

static uint32_t until(uint64_t t, uint64_t now) {
    return t > now ? (uint32_t)(t - now) : 0u;
}

#if RADIO_FP_COALESCE
/* A frame for dst was just queued (csl.h "Frame Pending coalescing"): if
 * dst's transaction waits for its listen, at least CSL_FP_RESEAL_US away,
 * and its frame has no Frame Pending, seal it again with it. Same seq and
 * counter: nothing of the transaction has been on the air, so the first
 * sealing never was (a retry, or a busy listen, seals again with the same
 * counter too). Not for pairing. */
static void fp_reseal(const uint8_t dst[MAC_EUI_LEN], unsigned flags) {
    if (g.state != ST_WAIT || (flags & CSL_JOB_PAIRING)) {
        return;
    }
    struct neighbor *n = &g.nb[g.nb_idx];
    struct job      *j = &g.jobs[n->head];
    if (memcmp(n->dst, dst, MAC_EUI_LEN) != 0 || n->count < 2u || !fp_eligible(j)
        || mac_classify(g.frame, g.frame_len) != MAC_DATA
        || until(g.listen_us, csl_port_now()) < CSL_FP_RESEAL_US) {
        return;
    }
    const struct ccm_key *k = g.cfg.key[j->key];
    if (!k || !k->set) {
        return;
    }
    uint8_t f[MAC_FRAME_MAX];
    size_t  len = mac_build_data(
        k, f, sizeof f, true, j->seq, n->dst, g.cfg.own, g.fp.counter, j->body, j->len);
    if (len != 0u && len == g.frame_len) {
        memcpy(g.frame, f, len);
        g.stats.fp_resealed++;
    }
}

/* A follow-up whose listen would start too late for the window: not
 * started, no attempt, nothing reported (as toff_wait()); the job goes the
 * normal way. */
static void fp_too_late(struct job *j) {
    g.state   = ST_IDLE;
    g.counter = g.counter_before;
    j->attempts--;
    g.fp.active = false;
    g.stats.fp_miss++;
    g.stats.fp_late++;
}
#endif

uint32_t csl_step(void) {
    uint64_t now = csl_port_now();
    if (g.state == ST_IDLE) {
        seq_seed_try(); /* while idle, so that the beacon's take finds it seeded */
        uint32_t wait = schedule(now);
        if (g.state == ST_IDLE) {
            return wait;
        }
    }
    if (now >= g.deadline_us) { /* never while idle: a transaction overran */
        finish(CSL_TX_FAILED);
        return 0;
    }
    struct neighbor *n = &g.nb[g.nb_idx];
    struct job      *j = &g.jobs[n->head];
    switch (g.state) {
        case ST_WAIT:
            if (now < g.listen_us) {
                return until(g.listen_us, now);
            }
#if RADIO_FP_COALESCE
            if (g.fp.active && now + CSL_FP_LISTEN_US > g.fp.ack_end_us + CSL_FP_WINDOW_US) {
                fp_too_late(j);
                return 0;
            }
#endif
#if RADIO_PSA
            {
#if RADIO_FP_COALESCE
                uint64_t free_at = txn_free_at(now);
#else
                uint64_t free_at = csl_port_tx_free_at();
#endif
                if (free_at > now) {
                    toff_wait(n, j, free_at);
                    return 0;
                }
            }
#endif
            csl_port_listen_begin();
            g.state = ST_LISTEN;
            return until(g.start_us, now);

        case ST_LISTEN:
            if (now < g.start_us) {
                return until(g.start_us, now);
            }
            if (csl_port_listen_busy()) {
                finish(CSL_BUSY);
                return 0;
            }
#if RADIO_PSA
            {
#if RADIO_FP_COALESCE
                uint64_t free_at = txn_free_at(now);
#else
                uint64_t free_at = csl_port_tx_free_at();
#endif
                if (free_at > now) {
                    toff_wait(n, j, free_at);
                    return 0;
                }
            }
#endif
            /* The first wake-up frame now, in this step, with the listen's
             * last sample (CSL_SEND_CCA): nothing of the task runs between
             * the verdict and its STX (polite access G9). */
            g.state = ST_WAKE;
            /* fall through */

        case ST_WAKE: {
            /* The wake window closes on time: the Data frame has to land on
             * the device's sample. */
            if (now >= g.wake_end_us) {
                send_data();
                return 0;
            }
            uint64_t left = g.wake_end_us - now;
            if (left < CSL_UNIT_US || g.sent >= CSL_WAKE_CAP) {
                return (uint32_t)left;
            }
            uint32_t rendezvous = (uint32_t)(left / CSL_UNIT_US);
            if (j->kind == KIND_BROADCAST) {
                /* The first frame announces a whole period, the rest count
                 * down (freedo cslStepWake). */
                if (g.sent == 0 || rendezvous > MAC_CSL_UNITS) {
                    rendezvous = MAC_CSL_UNITS;
                }
            }
            if (!send_wake(n, j, (uint16_t)rendezvous)) {
                /* The first frame refused at the listen's last sample: a
                 * busy listen, not a failed attempt. */
                finish(g.sent == 0 && csl_port_send_cca_busy() ? CSL_BUSY : CSL_TX_FAILED);
                return 0;
            }
            g.sent++;
            return 0;
        }

        case ST_ACK:
            if (now < g.window_end_us) {
                return until(g.window_end_us, now);
            }
#if RADIO_FP_COALESCE
            if (!g.fp.active) { /* a follow-up's miss says nothing of the anchor */
                anchor_miss(n);
            }
#else
            anchor_miss(n);
#endif
            seq_unconfirmed(n, &g.jobs[n->head]); /* the ACK may be what was lost (#66 review L2) */
            finish(g.saw_invalid ? CSL_BAD_ACK : CSL_NO_ACK);
            return 0;

        default:
            return UINT32_MAX;
    }
}

bool csl_on_frame(const uint8_t *frame, size_t len, bool crc_ok, uint64_t end_us) {
    if (g.state != ST_ACK) {
        return false;
    }
    if (!crc_ok || !mac_ack_answers(frame, len, g.frame)) {
        /* Only a frame that can be a damaged Enhanced ACK turns "no ACK"
         * into "bad ACK": a CRC failure or the Enhanced ACK frame control.
         * An uplink of another device says nothing about this Data frame. */
        if (!crc_ok || mac_classify(frame, len) == MAC_ENH_ACK) {
            g.saw_invalid = true;
        }
        return false;
    }
    /* An end-of-frame stamp from before our Data frame is not this ACK's:
     * an anchor placed on it misses by up to a period. */
    bool stamp_ok = end_us >= g.data_sent_us;
    if (!stamp_ok) {
        end_us = csl_port_now();
    }
    struct neighbor *n = &g.nb[g.nb_idx];
#if RADIO_FP_COALESCE
    if (g.fp.active) {
        /* A follow-up's ACK (#76): the seq is the device's; the anchor stays
         * as the last trained ACK placed it. */
        struct anchor *fa = nb_dev(n);
        if (fa) {
            seq_record(fa->seqs, CSL_SEQ_HIST, g.jobs[n->head].seq);
        }
        bool    fp_had = mac_classify(g.frame, g.frame_len) == MAC_DATA_PENDING;
        uint8_t idx    = g.nb_idx;
        finish(CSL_DELIVERED);
        fp_arm(idx, end_us, fp_had, true, true);
        return true;
    }
#endif
    /* The anchor this ACK replaces, for the anchor error (S2-1); and
     * whether the device's entry had an anchor that was dropped (four
     * misses, or forgotten on pairing again), for the drift (#91). */
    const struct anchor *entry   = dev_find(n->dst);
    bool                 dropped = entry && entry->misses >= CSL_ANCHOR_MISSES;
    const struct anchor *old     = dropped ? NULL : entry; /* anchor_find() */
    uint64_t             was     = old ? old->sample_us : 0u;
    uint64_t             then    = old ? old->refresh_us : 0u;
    struct anchor       *a = anchor_put(n->dst, (uint16_t)(frame[21] | frame[22] << 8), end_us);
    /* anchor_put() replaces a stamp from the future or over a period old by
     * now: then the anchor is not the ACK's own either. */
    stamp_ok = stamp_ok && a->refresh_us == end_us;
    if (old) {
        anchor_error(a, was, then, stamp_ok);
    } else {
        g.aerr.kind = CSL_AERR_FIRST;
        g.aerr.slot = (uint8_t)(a - g.anchors);
    }
    /* The device's drift (#91, src/csl_steer.h "Drift"): from this error,
     * if it is one; a moved grid is left out and the estimate kept. The
     * ACK to a full train (two misses: the device may have moved its grid)
     * gives drift only within 30 ppm of the age (csl_drift_on_grid());
     * until 2026-12-17 it started the estimate afresh, which left a valve's
     * next short train and its wide retry unpredicted over a 489 s anchor
     * (run-1216d-psa, 02:21:53). drift_kept counts the new anchors after
     * which an estimate stays that was dropped before: the full train's,
     * the first after a dropped anchor, and a moved grid. */
    struct csl_drift *d     = &g.drift[a - g.anchors];
    bool              had   = d->weight_s != 0u;
    bool              moved = false;
    if (g.aerr.kind == CSL_AERR_OK) {
        if (!g.anchored && !csl_drift_on_grid(g.aerr.err_us, g.aerr.age_ms)) {
            moved = true;
        } else {
            moved = csl_drift_add(d, g.aerr.err_us, g.aerr.age_ms) == CSL_DRIFT_MOVED;
        }
    }
    g.stats.drift_kept += had && (dropped || !g.anchored || moved);
    /* The device took this seq (or had it already): it is in its history. */
    seq_record(a->seqs, CSL_SEQ_HIST, g.jobs[n->head].seq);
#if RADIO_FP_COALESCE
    {
        /* Before finish(), which wipes a pairing job's frame. */
        bool    fp_had = mac_classify(g.frame, g.frame_len) == MAC_DATA_PENDING;
        bool    elig   = fp_eligible(&g.jobs[n->head]);
        uint8_t idx    = g.nb_idx;
        finish(CSL_DELIVERED);
        fp_arm(idx, end_us, fp_had, elig, false);
    }
#else
    finish(CSL_DELIVERED);
#endif
    return true;
}

bool csl_may_ack(void) {
    return g.state != ST_WAKE && g.state != ST_ACK;
}

#if RADIO_FP_COALESCE
/* A follow-up is due and still may start: csl_quiet_for() and csl_idle()
 * treat it as a transaction set up (no flash work, no beacon before it). */
static bool fp_due(void) {
    return g.fp.armed && csl_port_now() < g.fp.ack_end_us + CSL_FP_WINDOW_US;
}
#endif

bool csl_quiet_for(uint32_t us) {
    if (g.state == ST_IDLE) {
#if RADIO_FP_COALESCE
        return !fp_due();
#else
        return true;
#endif
    }
    return g.state == ST_WAIT && until(g.listen_us, csl_port_now()) >= us;
}

bool csl_busy(void) {
    /* Waiting for a sample that is still far away leaves the bus free. */
    return !csl_quiet_for(10000u);
}

bool csl_idle(void) {
#if RADIO_FP_COALESCE
    return g.state == ST_IDLE && !fp_due();
#else
    return g.state == ST_IDLE;
#endif
}

void csl_hold(bool on) {
    g.hold = on;
}

bool csl_drift_of(unsigned slot, int16_t *mppm) {
    if (slot >= CSL_ANCHORS || !g.anchors[slot].used || g.anchors[slot].misses >= CSL_ANCHOR_MISSES
        || g.drift[slot].weight_s == 0u) {
        return false;
    }
    *mppm = g.drift[slot].mppm;
    return true;
}
