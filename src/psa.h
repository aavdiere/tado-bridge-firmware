/* Radio access mode: polite spectrum access (default) or the 1 % duty cycle
 * (EN 300 220, docs/polite-access-plan.md, stage S4, #78-#87).
 *
 * RADIO_PSA comes from the build, never from here: the CMake option
 * RADIO_PSA (cmake/CMakeLists.txt, default ON, OFF for a channel-26 build;
 * owner decision 2026-12-16, #87, docs/README.md "Project decisions"),
 * passed to every application source as RADIO_PSA=0 or 1. From the
 * top-level Makefile: `make RADIO_PSA=0` builds the 1 % mode, and the
 * channel-26 default is 0.
 *   0: the 1 % duty cycle of band L (EN 300 220-2 V3.3.1 Table 4, band 47
 *      of Decision (EU) 2017/1483): 30 s per rolling hour (src/airtime.h),
 *      charged per frame. Dense listen (src/cca.h) and random deferral
 *      after a busy listen (src/csl.c) are on as well, and the gaps
 *      between our transmissions are counted, but nothing of the polite
 *      access rules below gates a transmission.
 *   1: polite spectrum access (V3.3.1 4.6, Table 18; EN 300 220-1 V3.1.1
 *      5.21, Table 48): 90 s per rolling hour, trains charged by the time
 *      they hold the channel, at least PSA_TOFF_US between two of our
 *      transmissions (an Enhanced ACK included, unless it continues a
 *      dialogue, PSA_TON_DLG_US), at most PSA_TON_US per transmission, a
 *      listen before the Enhanced ACK, and the listen threshold
 *      PSA_CCA_BUSY_DBM. The default since the owner decision of
 *      2026-12-16 (#87), although the plan's gates G2, G6 and G8 cannot be
 *      closed on this bench (docs/polite-access-plan.md "Gaps").
 * A channel-26 build cannot select 1: the protected channel's rules do not
 * change (CLAUDE.md hard rules). Checked here, in the Makefile and in
 * CMake. */
#ifndef PSA_H
#define PSA_H

#include "txgate.h"

#ifndef RADIO_PSA
#error \
    "RADIO_PSA comes from the build: CMake option, default ON, OFF for channel 26 (make RADIO_PSA=0 builds the 1 % mode)"
#elif RADIO_PSA != 0 && RADIO_PSA != 1
#error "RADIO_PSA must be 0 or 1"
#endif
_Static_assert(!(RADIO_PSA && TXGATE_NET_ON_PROTECTED),
               "polite spectrum access is not for a channel-26 build (CLAUDE.md hard rules)");

/* Listen threshold, dBm (G2, #84). 1 % mode: -85 dBm as before, about 19
 * dB above the CC110L's typical sensitivity (-104 dBm at 38.4 kBaud,
 * cc110l.txt:600-603) and below the -41 to -72 dBm of the tado frames on
 * the bench (docs/radio-runtime.md, P2). PSA mode: -88 dBm. The limit is
 * the RX sensitivity limit + 15 dB: S = 10 log OCW[kHz] - 117 dBm (V3.3.1
 * Table 11, Table 17), -97 dBm at an estimated 100 kHz occupied width,
 * so -82 dBm; EN 300 220-1 V3.1.1 Table 32/45 with the 135 kHz RX filter:
 * -80.7 dBm. -88 dBm keeps 6-7 dB for the RSSI offset of this unit (74 dB
 * typical, no spread given, cc110l.txt:2140-2144) and the unknown antenna
 * gain [I] (docs/polite-access-plan.md G2). */
#if RADIO_PSA
#define PSA_CCA_BUSY_DBM (-88)
#else
#define PSA_CCA_BUSY_DBM (-85)
#endif

/* Polite access timing (V3.3.1 Table 18; EN 300 220-1 V3.1.1 Table 48),
 * the declared values (docs/radio-runtime.md "Polite spectrum access
 * declarations"):
 *   PSA_TOFF_US: Toff_min, 100 ms after every transmission of ours before
 *     the next one (G4), and after a dialogue (below) before the next
 *     transmission that is not part of it. Gate in PSA mode; counted in
 *     both.
 *   PSA_TON_DLG_US: Ton_max of a "dialogue or polling sequence", 4 s
 *     (V3.3.1 Table 18; EN 300 220-1 V3.1.1 Table 48; V2.4.1 9.2.5.1 b,
 *     "multiple transmissions and acknowledgements"), whose Toff comes
 *     "after a transmission or a communication dialogue" (V2.4.1 9.2.1.1).
 *     Owner decision 2026-12-16 (dialogue reading, docs/README.md "Project
 *     decisions"): an Enhanced ACK of ours may go within Toff when it
 *     continues a dialogue with the device it answers: our last
 *     transmission was to that same device (our Data frame or its train,
 *     or our ACK to it), it ended less than PSA_TOFF_US before, and the
 *     dialogue, from the start of its first frame (ours or the device's)
 *     to the end of this ACK, stays within PSA_TON_DLG_US
 *     (src/cc110l.c cc110l_ack_prepare()). Owner decision 2026-12-17
 *     (#76): in a RADIO_FP_COALESCE build the Frame Pending follow-up Data
 *     frame to the device that has just ACKed our Frame Pending frame is
 *     part of the same dialogue, under the same 4 s bound
 *     (src/cc110l.h cc110l_tx_followup()). Every other transmission keeps
 *     PSA_TOFF_US after our last one, dialogue ACK included. V3.3.1 does
 *     not define "dialogue"; a lab could take the strict reading
 *     (docs/polite-access-plan.md, Decisions item 2).
 *   PSA_TON_US: Ton_max, 1 s per transmission, the driver's hard limit
 *     (G5); the coordinator plans its trains to PSA_TON_PLAN_US.
 *   PSA_TDISREGARD_US: Tdisregard (EN 300 220-1 V3.1.1 3.1, 5.4.1): two
 *     emissions of ours less than this apart are one transmission. It
 *     covers the gaps between the frames of a wake-up train (about 0.37
 *     ms, docs/bench-radio.md:193; at most about 1 ms, one tick of
 *     src/radio_csl.c tx_wait_tick()) [I]; a train is then one
 *     transmission, charged by its span in PSA mode (G7). In 1 % mode the
 *     charge stays per frame. */
#define PSA_TOFF_US       100000u
#define PSA_TON_DLG_US    4000000u
#define PSA_TON_US        1000000u
#define PSA_TON_PLAN_US   990000u
#define PSA_TDISREGARD_US 5000u
/* Span charging (G7, src/cc110l.c psa_check()): a frame that continues a
 * transmission is charged its airtime plus the gap since the frame before,
 * measured from the driver's check, plus PSA_SETUP_US for the time from
 * that check to its STX: the airtime charge, a copy of up to 129 bytes,
 * the SIDLE/SFRX/SFTX access, the first FIFO chunk (up to 64 bytes at
 * 1.33 us each at 6 MHz) and the STX access, about 120 us when the chip
 * answers at once [I]. So a train is charged at least the time it holds
 * the channel. */
#define PSA_SETUP_US 200u
_Static_assert(PSA_TDISREGARD_US < PSA_TOFF_US && PSA_TON_PLAN_US < PSA_TON_US,
               "a gap is either inside a transmission or an off-time");
_Static_assert(PSA_TON_US < PSA_TON_DLG_US, "a dialogue holds more than one transmission");

#endif
