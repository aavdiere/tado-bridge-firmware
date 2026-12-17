/* The radio driver's rules for frames of ours, as the host tests' coordinator
 * ports need them (#90): what src/cc110l.c refuses and what it reports, so
 * that a stub port answers the coordinator as the bridge's port does
 * (src/radio_csl.c over src/cc110l.c). The PSA Toff livelock of 2026-12-16
 * (fixed in 5b066f3) passed the host tests because the stub's answers were
 * not the driver's; docs/radio-runtime.md.
 *
 * Modelled, each from the driver:
 *   - the last frame of ours on the air (last_emission()): its stamp, just
 *     before its STX, and its charged end, the stamp plus
 *     AIRTIME_FRAME_US(len) (src/airtime.h), from which Toff counts; not
 *     the end of the frame on the air, which comes earlier;
 *   - cc110l_toff_left_us(): Toff left after that end, 0 once it is over;
 *     and csl_port_tx_free_at() of the port built on it with the same
 *     csl_tx_free_at() (src/csl.h);
 *   - psa_check(): a frame of the task less than PSA_TDISREGARD_US less
 *     PSA_SETUP_US after the task's own last frame continues its
 *     transmission (a wake-up train), is refused for Ton (CC_TX_TON) if the
 *     transmission would pass PSA_TON_US, and is charged the gap and
 *     PSA_SETUP_US; any other frame within PSA_TOFF_US of the last one's
 *     charged end is a new transmission inside Toff, refused (CC_TX_TOFF)
 *     in a PSA build and counted as a close start in a 1 % build;
 *   - cc110l_tx_expected(): an Enhanced ACK or beacon of ours is on the air
 *     from its stamp for its nominal time plus TX_MARGIN_US (2 ms); the
 *     port waits that out, up to 16 ticks, before a frame (CC_TX_BUSY
 *     after that), and a listen that overlaps it is busy;
 *   - the dialogue of a PSA build for the Frame Pending follow-up
 *     (cc110l_tx_followup(), cc110l_followup_toff_left_us(); owner
 *     decision 2026-12-17, #76): our last Data frame's device and
 *     transmission start, whether it carried Frame Pending; an ACK of ours
 *     set with drv_own_frame_ends() belongs to no dialogue (a beacon, or an
 *     ACK to another device), one set with drv_own_ack_in_dialogue()
 *     continues it.
 * The checks of the driver that come before these (calibration, PA,
 * registers, the transmit gate) and after (the CCA sample, the hour's
 * airtime) stay with each test. Plain C over a 64-bit virtual clock. */
#ifndef DRV_MODEL_H
#define DRV_MODEL_H

#include "airtime.h"
#include "csl.h"
#include "phy.h"
#include "psa.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* src/cc110l.c TX_MARGIN_US; the port's wait for a frame of ours still on
 * the air (src/radio_csl.c send_frame(): 16 ticks of 1 ms). */
#define DRV_TX_MARGIN_US 2000u
#define DRV_BUSY_WAIT_US 16000u

enum drv_result { DRV_OK, DRV_TOFF, DRV_TON };

struct drv_model {
    bool     recent;   /* sent_recent: a frame of ours may have ended < Toff ago */
    bool     task;     /* the last frame was the task's (else an ACK or beacon) */
    uint64_t stamp_us; /* its stamp, just before its STX */
    size_t   len;      /* its length */
    uint64_t trans_us; /* stamp of the first frame of the task's transmission */
    /* Refusals and close starts (a 1 % build's count of what PSA refuses). */
    unsigned toff, ton, busy, close;
    /* PSA: the longest transmission checked for Ton, from its first stamp
     * to a frame's charged end, by the driver's own measure. */
    uint32_t ton_max_us;
    /* The dialogue (src/cc110l.c dlg_valid, dlg_fp, dlg_peer,
     * dlg_start_us) and the follow-ups it let go within Toff. */
    bool     dlg_valid, dlg_fp;
    uint8_t  dlg_peer[8];
    uint64_t dlg_start_us;
    unsigned dlg_followups;
};

static inline void drv_reset(struct drv_model *m) {
    *m = (struct drv_model){0};
}

/* The last frame's charged end (last_emission()). */
static inline uint64_t drv_end(const struct drv_model *m) {
    return m->stamp_us + AIRTIME_FRAME_US(m->len);
}

/* cc110l_toff_left_us() at now. */
static inline uint32_t drv_toff_left(struct drv_model *m, uint64_t now) {
    if (!m->recent) {
        return 0;
    }
    uint64_t end = drv_end(m);
    if (now < end) {
        return PSA_TOFF_US + (uint32_t)(end - now);
    }
    if (now - end < PSA_TOFF_US) {
        return PSA_TOFF_US - (uint32_t)(now - end);
    }
    m->recent = false;
    return 0;
}

/* csl_port_tx_free_at() of src/radio_csl.c: the time left first, then the
 * clock (*now, which the caller may move on in between, as the bridge's
 * clock runs), through the firmware's csl_tx_free_at(). */
static inline uint64_t drv_free_at(struct drv_model *m, uint64_t now) {
    return csl_tx_free_at(now, drv_toff_left(m, now));
}

/* Until when an Enhanced ACK or beacon of ours is on the air by the
 * driver's watch (cc110l_tx_expected()); 0 if none. The task's own frames
 * are done when the port returns (cc110l_tx_done()). */
static inline uint64_t drv_busy_until(const struct drv_model *m) {
    if (!m->recent || m->task) {
        return 0;
    }
    return m->stamp_us + (PHY_FRAME_EXTRA_BYTES + m->len) * PHY_BYTE_US + PHY_IDLE_TO_TX_US
           + DRV_TX_MARGIN_US;
}

/* psa_check() for a frame of len bytes the task is about to send, checked
 * at now (up to PSA_SETUP_US before its STX). *cont: it continues the
 * task's transmission; *extra_us: the gap charged with it (PSA). */
static inline enum drv_result
drv_check(struct drv_model *m, uint64_t now, size_t len, bool *cont, uint32_t *extra_us) {
    *cont     = false;
    *extra_us = 0;
    if (!m->recent) {
        return DRV_OK;
    }
    uint64_t end = drv_end(m);
    uint64_t gap = now > end ? now - end : 0u;
    if (gap < PSA_TDISREGARD_US - (RADIO_PSA ? PSA_SETUP_US : 0u) && m->task) {
        *cont = true;
#if RADIO_PSA
        uint64_t ton = now - m->trans_us + AIRTIME_FRAME_US(len);
        if (ton > m->ton_max_us) {
            m->ton_max_us = ton > UINT32_MAX ? UINT32_MAX : (uint32_t)ton;
        }
        if (ton > PSA_TON_US) {
            m->ton++;
            return DRV_TON;
        }
        *extra_us = (uint32_t)gap + PSA_SETUP_US;
#else
        (void)len;
#endif
        return DRV_OK;
    }
    if (gap < PSA_TOFF_US) {
#if RADIO_PSA
        m->toff++;
        return DRV_TOFF;
#else
        m->close++;
#endif
    }
    return DRV_OK;
}

/* A frame of the task went out, stamped at stamp; cont from drv_check(). */
static inline void drv_task_sent(struct drv_model *m, uint64_t stamp, size_t len, bool cont) {
    m->recent   = true;
    m->task     = true;
    m->stamp_us = stamp;
    m->len      = len;
    if (!cont) {
        m->trans_us = stamp;
    }
}

/* An Enhanced ACK (or beacon) of ours, sent by the interrupt, whose charged
 * end is end_us: the test names the end, the model works out its stamp. It
 * belongs to no dialogue the follow-up could continue. */
static inline void drv_own_frame_ends(struct drv_model *m, uint64_t end_us, size_t len) {
    m->recent    = true;
    m->task      = false;
    m->len       = len;
    m->stamp_us  = end_us - AIRTIME_FRAME_US(len);
    m->dlg_valid = false;
}

/* The same for an Enhanced ACK of ours inside the dialogue (to the device
 * of our last transmission): the dialogue stays as it is. */
static inline void drv_own_ack_in_dialogue(struct drv_model *m, uint64_t end_us) {
    m->recent   = true;
    m->task     = false;
    m->len      = MAC_ACK_LEN;
    m->stamp_us = end_us - AIRTIME_FRAME_US(MAC_ACK_LEN);
}

/* src/cc110l.c followup_in_dialogue(): a follow-up to dst of len bytes,
 * checked at at_us, continues the dialogue. */
static inline bool drv_followup_in_dialogue(const struct drv_model *m,
                                            const uint8_t          *dst,
                                            size_t                  len,
                                            uint64_t                at_us) {
    return m->dlg_valid && m->dlg_fp && memcmp(m->dlg_peer, dst, 8) == 0
           && at_us - m->dlg_start_us + PSA_SETUP_US + AIRTIME_FRAME_US(len) <= PSA_TON_DLG_US;
}

/* The task's frame went out (after drv_task_sent()): the dialogue as
 * tx_begin() leaves it; in_dlg: a follow-up the dialogue let go. */
static inline void
drv_task_frame(struct drv_model *m, const uint8_t *frame, size_t len, bool in_dlg) {
    enum mac_class k = mac_classify(frame, len);
    bool           d = k == MAC_DATA || k == MAC_DATA_PENDING;
    m->dlg_valid     = d;
    m->dlg_fp        = k == MAC_DATA_PENDING;
    if (d && !in_dlg) {
        memcpy(m->dlg_peer, frame + 3, 8);
        m->dlg_start_us = m->trans_us;
    }
    m->dlg_followups += in_dlg;
}

/* A frame of ours (not the task's) was on the air at some time in
 * [from, to]. */
static inline bool drv_own_on_air(const struct drv_model *m, uint64_t from, uint64_t to) {
    uint64_t until = drv_busy_until(m);
    return until != 0 && m->stamp_us <= to && until > from;
}

#endif
