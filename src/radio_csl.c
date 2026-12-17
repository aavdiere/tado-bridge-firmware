/* Radio task, the coordinator's radio (src/csl.h "Port"): sending a frame
 * through the driver, listen before transmit, and the transaction reports.
 * Part of the radio task (src/radio.c); the state it shares,
 * src/radio_internal.h. */
#include "radio_internal.h"

#include "cc110l.h"
#include "cca.h"
#include "csl.h"
#include "link.h"
#include "log.h"
#include "rng.h"
#include "timebase.h"
#include "txgate.h"
#include "watchdog.h"

#include "FreeRTOS.h"
#include "task.h"

#include <libopencm3/stm32/gpio.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "board.h"

/* --- The coordinator's radio (src/csl.h "Port") ------------------------------- */
uint64_t csl_port_now(void) {
    return now64();
}

/* Backoff source: xorshift32, seeded once from the DRBG when it is ready
 * (rng_try_bytes never waits). Until then, and mixed in afterwards, the
 * microsecond clock: the backoff only has to differ between attempts. */
uint32_t lbt_state;
bool     lbt_seeded;

uint32_t csl_port_random(void) {
    uint32_t x = lbt_state ^ timebase_us();
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    lbt_state = x ? x : 1u;
    return x;
}

/* The DSN's random start (#66): one byte from the DRBG, which
 * rng_try_bytes() gives without waiting or reseeding (no ADC work in this
 * task); else, once the backoff source has been seeded from the DRBG, a
 * byte of it. Before that: none, and the coordinator asks again. */
bool csl_port_seq_seed(uint8_t *seed) {
    if (rng_try_bytes(seed, 1)) {
        return true;
    }
    if (lbt_seeded) {
        *seed = (uint8_t)(csl_port_random() >> 24);
        return true;
    }
    return false;
}

#define TX_TIMEOUT_US 100000u /* freedo TX_TMO_MS; the longest frame is 22 ms on the air */

/* A transmission failed part way: stop it, empty both FIFOs, receive again. */
static bool tx_failed(void) {
    COUNT(tx_fail);
    cc110l_tx_abort();
    rx_flush_and_arm();
    return false;
}

/* Sleep until a GDO edge or the next tick. Edges of our own frame are not
 * the receiver's business; anything else is kept for the task loop. */
static void tx_wait_tick(void) {
    uint32_t bits = 0;
    (void)xTaskNotifyWait(0, UINT32_MAX, &bits, 1);
    pending_bits |= bits & ~(NOTE_GDO0 | NOTE_SYNC | NOTE_CRCOK);
    watchdog_checkin(WDG_RADIO);
}

/* One frame through the driver: cc110l_tx_start(), or cc110l_tx_answer()
 * for a frame that answers a received one. mark: the pairing LED goes on
 * right after the STX strobe (#19, the beacon's scope marker), and *stx_us
 * (if not NULL) is the time just after it. */
/* csl_port_send() of the first frame after a listen (CSL_SEND_CCA): the
 * driver takes the listen's last sample (cca_next), and a refusal for it
 * (CC_TX_CCA) is told by csl_port_send_cca_busy() (cca_refused). Kept out
 * of send_frame()'s path for a beacon, whose timing does not change. */
static bool cca_next, cca_refused;
#if RADIO_PSA && RADIO_FP_COALESCE
/* csl_port_send() of the Frame Pending follow-up (CSL_SEND_FOLLOWUP, always
 * with CSL_SEND_CCA): through cc110l_tx_followup(), which may let it go
 * within Toff as part of the dialogue (owner decision 2026-12-17, #76). */
static bool followup_next;
#endif

bool send_frame(const uint8_t *frame,
                size_t         len,
                const uint8_t *answered,
                unsigned       flags,
                bool           mark,
                uint32_t      *stx_us) {
#if RADIO_PSA && RADIO_FP_COALESCE
    /* Taken for this frame only, also when it goes no further. */
    bool followup = followup_next;
    followup_next = false;
#endif
    if (!gdo_irq_on) {
        /* The storm guard tripped or a re-init failed: the chip may have
         * reset and is not known to hold our configuration. Nothing goes
         * out until the bring-up has passed again. */
        COUNT(tx_refused);
        return false;
    }
    /* An Enhanced ACK of ours may still be on the air (it was sent before
     * the coordinator stopped the receiver's ACKs): at most its airtime and
     * margin, 8.5 ms. The driver refuses while one is. */
    for (unsigned i = 0; i < 16 && cc110l_tx_expected(); i++) {
        tx_wait_tick();
    }
#if RADIO_PSA && RADIO_FP_COALESCE
    enum cc110l_tx_result r = answered   ? cc110l_tx_answer(frame, len, answered, flags)
                              : followup ? cc110l_tx_followup(frame, len, flags)
                              : cca_next ? cc110l_tx_start_cca(frame, len, flags)
                                         : cc110l_tx_start(frame, len, flags);
#else
    enum cc110l_tx_result r = answered   ? cc110l_tx_answer(frame, len, answered, flags)
                              : cca_next ? cc110l_tx_start_cca(frame, len, flags)
                                         : cc110l_tx_start(frame, len, flags);
#endif
    cca_next = false;
    if (r == CC_TX_OK) {
        if (mark) {
            board_led(LED_PAIRING, true);
        }
        if (stx_us) {
            *stx_us = timebase_us();
        }
    }
    if (r == CC_TX_CCA) {
        /* The listen's last sample found the channel busy: not a refusal,
         * the transaction ends as a busy listen (csl.h CSL_SEND_CCA). */
        COUNT(lbt_final_busy);
        cca_refused = true;
        return false;
    }
    if (r == CC_TX_DISABLED || r == CC_TX_REFUSED || r == CC_TX_BUSY || r == CC_TX_NO_LOCK
        || r == CC_TX_DUTY || r == CC_TX_NO_PA || r == CC_TX_TOFF || r == CC_TX_TON) {
        /* The chip was not touched: still receiving. A frame refused for
         * airtime fails its transaction, which the coordinator's admission
         * (src/csl.h "Airtime admission") keeps from happening: it starts a
         * transaction only if all of it fits 3 s or more below the limit.
         * An Enhanced ACK or a beacon is refused here only if the hour is
         * full regardless. */
        COUNT(tx_refused);
        if (r == CC_TX_NO_LOCK) {
            COUNT(tx_no_lock);
        } else if (r == CC_TX_DUTY) {
            COUNT(tx_duty);
        } else if (r == CC_TX_TOFF) {
            COUNT(tx_toff);
        } else if (r == CC_TX_TON) {
            COUNT(tx_ton);
        }
        return false;
    }
    /* cc110l_tx_start() emptied the RX FIFO. */
    radio_rx.assembling = false;
    radio_rx.in_packet  = false;
    fe_sample.valid     = false;
    if (r != CC_TX_OK) {
        return tx_failed();
    }
    /* Feed a frame longer than the FIFO, then wait for the packet to leave
     * the chip: out of TX and TX_END with an empty TX FIFO. MCSM1 returns
     * the chip to RX, so it never shows IDLE (freedo .ino:608-625). */
    uint32_t t0 = timebase_us();
    for (;;) {
        size_t left = 0;
        if (!cc110l_tx_feed(&left)) {
            return tx_failed();
        }
        if (left == 0) {
            uint8_t m = 0, tb = 0xFF;
            if (cc110l_read_status_stable(CC_MARCSTATE, &m)
                && cc110l_read_status_stable(CC_TXBYTES, &tb)) {
                m &= 0x1F;
                if (m == CC_MARC_TXFIFO_UNF || m == CC_MARC_IDLE) {
                    return tx_failed(); /* IDLE: the chip lost its configuration */
                }
                if (m != CC_MARC_TX && m != CC_MARC_TX_END && (tb & 0x7Fu) == 0) {
                    break;
                }
            }
        }
        if ((uint32_t)(timebase_us() - t0) > TX_TIMEOUT_US) {
            return tx_failed();
        }
        tx_wait_tick();
    }
    /* The frame is out and the chip is on its way back to RX. Without this
     * the next frame of a train would wait out the margin of this one, and
     * its rendezvous count would be 2 ms old when it goes out. */
    cc110l_tx_done();
    COUNT(tx_frames);
    if (gpio_get(GPIOA, BOARD_GDO0_PIN)) {
        /* A sync word already: its edge went to tx_wait_tick(), which
         * drops the edges of our own frame. Pump every tick as for any
         * other packet. */
        radio_rx.in_packet = true;
        radio_rx.sync_us   = timebase_us();
    }
    return true;
}

bool csl_port_send(const uint8_t *frame, size_t len, unsigned flags) {
    cca_refused = false;
    cca_next    = (flags & CSL_SEND_CCA) != 0;
#if RADIO_PSA && RADIO_FP_COALESCE
    followup_next = cca_next && (flags & CSL_SEND_FOLLOWUP) != 0;
    flags &= ~CSL_SEND_FOLLOWUP;
#endif
    return send_frame(frame, len, NULL, flags & ~CSL_SEND_CCA, false, NULL);
}

bool csl_port_send_cca_busy(void) {
    return cca_refused;
}

/* src/csl.h contract: 0 when no Toff is left. The time left first, then
 * the clock: a later clock only moves the answer later, never earlier than
 * the end of Toff. Same time base: now64() extends timebase_us(), which
 * the driver's Toff uses. */
uint64_t csl_port_tx_free_at(void) {
    uint32_t left = cc110l_toff_left_us();
    return csl_tx_free_at(now64(), left);
}

#if RADIO_PSA && RADIO_FP_COALESCE
/* The same for the Frame Pending follow-up (src/csl.h): the lead to its
 * start from a first clock read, the driver's answer for that lead, then
 * the clock again, as above. */
uint64_t csl_port_fp_free_at(const uint8_t dst[MAC_EUI_LEN], size_t len, uint64_t start_us) {
    uint64_t now  = now64();
    uint64_t lead = start_us > now ? start_us - now : 0u;
    uint32_t left = cc110l_followup_toff_left_us(
        dst, len, lead > PSA_TON_DLG_US ? PSA_TON_DLG_US : (uint32_t)lead);
    return csl_tx_free_at(now64(), left);
}
#endif

uint32_t csl_port_airtime_used_us(void) {
    return cc110l_airtime_used_us();
}

/* Listen before transmit (owner decision 2026-11-11; dense since stage S4,
 * #78, docs/polite-access-plan.md G1, G9). Busy if:
 *   - a packet was on the air at any time during the listen: a sync word
 *     (GDO0 edges), a frame still being read, or a frame of our own (an
 *     Enhanced ACK) on the air;
 *   - the chip's frequency registers do not read back as written (the
 *     driver would refuse every frame anyway; it reads them again for each);
 *   - the RSSI (src/cca.h) was at or above LBT_RSSI_BUSY_DBM at any
 *     sample, or the samples left a gap of more than CCA_GAP_MAX_US, or a
 *     read failed;
 *   - the listen lasted less than CCA_MIN_US (160 us): csl_step() reached
 *     ST_WAIT late, at or close to the train's start (the task held off,
 *     the spin's hint about 0), so the verdict came right after the
 *     listen's first sample. Counted as "short"; the transaction ends as
 *     any busy listen (deferral, no attempt).
 * The radio task samples the whole listen: the loop spins in
 * lbt_listen_spin(), at most LBT_SAMPLE_US apart, from the listen's start
 * to its verdict, and the first frame follows the verdict in the same
 * csl_step() with one more sample in the driver right before its STX
 * (cc110l_tx_start_cca(), about 50 us before it [I]).
 * Sync words show tado frames; the RSSI also shows other users of the band,
 * which the sync words miss (bench-radio.md: LoRaWAN-like bursts on
 * neighbouring channels). In RX the RSSI register updates continuously, about
 * every 59 us, until a sync word freezes it (cc110l.txt:2113-2115, :2123-2127).
 * Threshold (PSA_CCA_BUSY_DBM, src/psa.h): -85 dBm, -88 dBm in a PSA build.
 * Statistics: the minute log (src/radio.c). */
#define LBT_SAMPLE_US 40u
_Static_assert(LBT_SAMPLE_US + 30u < CCA_GAP_MAX_US, "a stable RSSI read fits between samples");
_Static_assert(CSL_LBT_LISTEN_US >= 10u * CCA_MIN_US,
               "a listen on time is far longer than the minimum");
/* The Frame Pending follow-up's listen (#76, src/csl.h): shorter, still
 * several times the minimum CCA interval. */
_Static_assert(CSL_FP_LISTEN_US >= 5u * CCA_MIN_US, "a follow-up's listen is a real listen");

static uint32_t   lbt_edges;
static bool       lbt_busy;
static struct cca lbt_cca;

static bool on_air_now(void) {
    return packet_arriving() || cc110l_tx_expected();
}

void lbt_sample_rssi(void) {
    uint8_t raw = 0;
    bool    ok  = cc110l_read_status_stable(CC_RSSI, &raw);
    if (!ok) {
        COUNT(spi_err);
    }
    cca_sample(&lbt_cca, timebase_us(), ok, cca_rssi_x2(raw));
    if (ok) {
        int x2 = rssi_x2(raw);
        if (!lbt_rssi_seen || x2 > lbt_rssi_max_x2) {
            lbt_rssi_max_x2 = x2;
            lbt_rssi_seen   = true;
        }
    }
}

void csl_port_listen_begin(void) {
    COUNT(lbt_listens);
    lbt_edges     = gdo0_edges;
    lbt_listening = true;
    lbt_busy      = on_air_now() || !cc110l_tx_verify_channel();
    cca_begin(&lbt_cca, timebase_us(), LBT_RSSI_BUSY_DBM);
    lbt_sample_rssi();
}

bool lbt_listen_spin(uint32_t us) {
    uint32_t t0 = timebase_us();
    if (us > CSL_LBT_LISTEN_US + 1000u) {
        us = CSL_LBT_LISTEN_US + 1000u; /* never longer than a listen */
    }
    for (;;) {
        if (lbt_busy || lbt_cca.hit || lbt_cca.read_failed || gdo0_edges != lbt_edges
            || on_air_now()) {
            return false; /* busy already: the loop serves the receiver */
        }
        uint32_t el = timebase_us() - t0;
        if (el >= us) {
            return true;
        }
        uint32_t left = us - el;
        delay_us(left < LBT_SAMPLE_US ? left : LBT_SAMPLE_US);
        lbt_sample_rssi();
    }
}

bool csl_port_listen_busy(void) {
    lbt_sample_rssi();
    lbt_listening        = false;
    enum cca_verdict v   = cca_verdict(&lbt_cca, timebase_us());
    bool             pkt = lbt_busy || gdo0_edges != lbt_edges || on_air_now();
    /* One cause per busy listen: RSSI first (as before S4), then a packet
     * (whose listen the task stopped sampling to serve the receiver, so
     * it has gaps too), then a listen too short, then a gap or a failed
     * read alone. */
    if (v == CCA_BUSY_RSSI) {
        COUNT(lbt_rssi_busy);
    } else if (pkt) {
        COUNT(lbt_sync_busy);
    } else if (v == CCA_BUSY_SHORT) {
        COUNT(lbt_short_busy);
    } else if (v != CCA_CLEAR) {
        COUNT(lbt_gap_busy);
    }
    return pkt || v != CCA_CLEAR;
}

bool lbt_listening;
bool lbt_rssi_seen; /* lbt_rssi_max_x2 holds a value this minute */
int  lbt_rssi_max_x2;

static const char *const outcome_name[] = {
    [CSL_DELIVERED]  = "delivered",
    [CSL_NO_ACK]     = "no ack",
    [CSL_BAD_ACK]    = "bad ack",
    [CSL_TX_FAILED]  = "tx failed",
    [CSL_BUSY]       = "channel busy",
    [CSL_NO_KEY]     = "no key",
    [CSL_ABANDONED]  = "abandoned",
    [CSL_NO_AIRTIME] = "no airtime, dropped",
};

/* After the fact: the transaction is over when this runs. No address in the
 * log, only the MAC seq and our own datagram id. */
void csl_port_report(const struct csl_report *r) {
    link_on_report(r); /* transmissions by kind (S2-2, #69) */
    /* The anchor error (S2-1, #68): worked out by the coordinator in this
     * task from the ACK's stamp and phase; nothing on the interrupt's path. */
    if (r->anchor.kind == CSL_AERR_OK) {
        anchor_err_add(&radio_aerr, r->anchor.slot, r->anchor.err_us, r->anchor.age_ms);
    } else if (r->anchor.kind == CSL_AERR_NO_STAMP) {
        radio_aerr.no_stamp += radio_aerr.no_stamp < UINT16_MAX;
    } else if (r->anchor.kind == CSL_AERR_FIRST) {
        radio_aerr.first += radio_aerr.first < UINT16_MAX;
    }
    if (r->outcome == CSL_NO_AIRTIME) {
        COUNT(air_expired);
    }
    if (r->outcome == CSL_BUSY && !r->final) {
        return; /* a busy listen is retried 20 ms later; the outcome gets its line */
    }
#if RADIO_FP_COALESCE
    if (r->follow) {
        /* A Frame Pending follow-up without a train (#76): its Data frame's
         * start after the device's ACK, for the device's listen window. */
        LOG("tx: datagram %u seq %02x attempt %u: %s%s, frame pending follow-up, no train, "
            "%lu us after the ack%s",
            (unsigned)r->id,
            r->seq,
            (unsigned)r->attempt,
            outcome_name[r->outcome],
            r->final ? "" : ", will retry",
            (unsigned long)r->follow_us,
            r->outcome == CSL_TX_FAILED || r->outcome == CSL_NO_KEY
                ? cc110l_tx_verdict() == TXGATE_OK ? "" : " (transmit gate refused)"
                : "");
        return;
    }
#endif
    LOG("tx: datagram %u seq %02x attempt %u: %s%s, %u wake frames, %s train%s",
        (unsigned)r->id,
        r->seq,
        (unsigned)r->attempt,
        outcome_name[r->outcome],
        r->final ? "" : ", will retry",
        (unsigned)r->wake_frames,
        r->anchored ? "short" : "full",
        r->outcome == CSL_TX_FAILED || r->outcome == CSL_NO_KEY
            ? cc110l_tx_verdict() == TXGATE_OK ? "" : " (transmit gate refused)"
            : "");
}
