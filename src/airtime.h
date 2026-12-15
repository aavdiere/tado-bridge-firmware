#ifndef AIRTIME_H
#define AIRTIME_H

#include "phy.h"
#include "psa.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Rolling airtime limit for the transmitter (#17, duty cycle).
 *
 * The test channel 16 (866.3242 MHz) lies in the 865-868 MHz SRD band:
 * Commission Implementing Decision (EU) 2017/1483, Annex, band 47: 25 mW
 * e.r.p. and a duty cycle of at most 1 %, unless "techniques to access
 * spectrum and mitigate interference" are used (checked 2026-12-15 [D],
 * docs/radio-runtime.md "Airtime"); band 47b (866.2-866.4 MHz) needs
 * Adaptive Power Control, which we do not have. Channel 26 is band 48,
 * also 1 %. The duty cycle is taken over one hour (EN 300 220 [I]): at
 * most 36 s of transmission per hour. The bridge's listen-before-transmit
 * (docs/radio-runtime.md) is not the regulated LBT+AFA, so the 1 % limit is
 * the one that applies.
 *
 * The limit here is AIRTIME_BUDGET_US = 30 s per rolling hour, 6 s below
 * the 1 % (90 s in a polite spectrum access build, RADIO_PSA=1, below). Every frame the driver
 * sends is charged before it is keyed: Enhanced ACKs, wake-up trains, Router Advertisements, Data
 * frames. A frame that does not fit is refused, not delayed.
 *
 * Below that hard limit, the coordinator admits a transaction only if its
 * whole cost (every wake-up frame and the frame) fits under an admission
 * threshold (src/csl.c, docs/open-questions.md row 46): the last 3 s are
 * kept for the Enhanced ACKs, so that a full hour never refuses an ACK nor
 * cuts a train part way. A transaction that does not fit waits in its
 * queue (CSL_AIRTIME_RECHECK_US), its attempts unchanged.
 *   - AIRTIME_ADMIT_HIGH_US, 27 s: short trains on a known anchor (server
 *     downlinks, zone answers, z/extui, relay hops), and pairing (the
 *     window's Router Advertisement pairs, d/pair, the Enhanced Beacon),
 *     and a Router Advertisement that answers a solicitation or comes 16
 *     minutes or more after the last one went (#74: 960 s, past the
 *     longest interval of 900 s) (CSL_JOB_HIGH, src/link.c
 *     RA_OVERDUE_MS; #67); the link's z/extui and zone relay gates
 *     (src/link.c) use it too.
 *   - AIRTIME_ADMIT_LOW_US, 24 s: other Router Advertisements outside
 *     pairing, unicast full trains (no anchor yet) and full-train retries.
 *   - AIRTIME_BUDGET_US, 30 s: the driver's hard limit, which the Enhanced
 *     ACK meets alone.
 *
 * Window: AIRTIME_BUCKETS one-minute buckets, the current one and 60 full
 * ones before it, so a charge is weighed against everything charged in at
 * least the last 60 minutes (at most 61). Time comes from the 32-bit
 * microsecond clock. Elapsed time is taken modulo 2^32: after a gap of
 * more than 71 minutes between two calls the limiter sees less time than
 * has passed and keeps old charges longer, never shorter. Between calls
 * nothing is charged, so this errs only towards refusing.
 *
 * Plain C, no locking: one caller context only (the radio task; the
 * Enhanced ACK is charged when the task prepares it, not in the interrupt
 * that sends it). */

#if RADIO_PSA
/* Polite spectrum access (src/psa.h, docs/polite-access-plan.md, #80): the
 * cap is 100 s of cumulative on-time per hour per 200 kHz (EN 300 220-2
 * V3.3.1 Table 18; EN 300 220-1 V3.1.1 Table 48). 90 s hard, 10 s under it
 * as 30 s is 6 s under the 1 %; admission 84 s and 75 s, the last 6 s kept
 * for the Enhanced ACKs as in 1 % mode. Trains are charged by their span
 * (src/cc110l.c, G7). */
#define AIRTIME_BUDGET_US     90000000u /* 90 s; PSA allows 100 s */
#define AIRTIME_ADMIT_HIGH_US 84000000u /* short anchored trains, pairing */
#define AIRTIME_ADMIT_LOW_US  75000000u /* RAs outside pairing, unicast full trains */
#else
#define AIRTIME_BUDGET_US     30000000u /* 30 s; 1 % of an hour would be 36 s */
#define AIRTIME_ADMIT_HIGH_US 27000000u /* short anchored trains, pairing */
#define AIRTIME_ADMIT_LOW_US  24000000u /* RAs outside pairing, unicast full trains */
#endif
_Static_assert(AIRTIME_ADMIT_LOW_US < AIRTIME_ADMIT_HIGH_US
                   && AIRTIME_ADMIT_HIGH_US < AIRTIME_BUDGET_US,
               "the Enhanced ACKs keep the last of the budget");
#define AIRTIME_BUCKET_US 60000000u
#define AIRTIME_BUCKETS   61u

/* Charge for a frame of len bytes (the MAC frame without the radio's
 * length byte and CRC): the bytes around it (PHY_FRAME_EXTRA_BYTES, 4
 * preamble, 4 sync, the length byte and 2 CRC), at 161 us per byte (8 bits
 * at 49.99 kBaud is 160.04 us), plus 100 us for the PA ramp from IDLE
 * (PHY_IDLE_TO_TX_US, 75.2 us). Both rounded up, on purpose: why this
 * differs from the TX watch window, src/phy.h "Two estimates". */
#define AIRTIME_US_PER_BYTE 161u
#define AIRTIME_RAMP_US     100u
#define AIRTIME_FRAME_US(len) \
    ((uint32_t)(PHY_FRAME_EXTRA_BYTES + (len)) * AIRTIME_US_PER_BYTE + AIRTIME_RAMP_US)
_Static_assert(8000000u <= AIRTIME_US_PER_BYTE * PHY_BAUD,
               "a byte is charged at least its airtime");
_Static_assert(AIRTIME_RAMP_US > PHY_IDLE_TO_TX_US, "the ramp is charged at least IDLE to TX");

struct airtime {
    uint32_t last_us; /* clock at the last call */
    uint32_t into_us; /* time spent in the current bucket */
    uint32_t used_us; /* sum of all buckets */
    uint32_t bucket[AIRTIME_BUCKETS];
    uint8_t  cur;
};

/* Zero-initialised is a valid, empty limiter. */

/* Let time pass. */
void airtime_advance(struct airtime *a, uint32_t now_us);

/* Charge cost_us if it fits in the budget: true and charged, or false and
 * nothing charged. */
bool airtime_charge(struct airtime *a, uint32_t now_us, uint32_t cost_us);

/* Airtime charged in the window, after advancing to now_us. */
uint32_t airtime_used_us(struct airtime *a, uint32_t now_us);

#endif
