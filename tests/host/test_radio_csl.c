/* Host tests of the coordinator's port, src/radio_csl.c (#90), compiled as
 * the firmware builds it, against a model of the driver (the rules of
 * src/cc110l.c for frames of ours, tests/host/drv_model.h) and a virtual
 * clock that moves on at every read, as the bridge's does. The PSA Toff
 * livelock of 2026-12-16 (bench cea6704, fixed in 5b066f3) was in this
 * file, which no host test compiled: the coordinator's tests run on a stub
 * port. Here the real port answers the real coordinator (src/csl.c).
 *   - csl_port_tx_free_at(): 0 once Toff is over, however the clock runs;
 *     else the end of Toff.
 *   - csl_port_send(): each refusal of the driver ends the frame with the
 *     chip untouched and is counted; the listen's last sample (CC_TX_CCA)
 *     is a busy listen, not a refusal; a frame of ours still on the air is
 *     waited out.
 *   - The listen (csl_port_listen_begin(), lbt_listen_spin(),
 *     csl_port_listen_busy()): busy for a packet, a frame of ours on the
 *     air, the RSSI, a listen too short, a gap in the samples, a failed
 *     read, or registers that do not read back; each counted once.
 *   - The coordinator over this port with the clock running: queued
 *     frames go out within a bounded number of steps, our trains are kept
 *     Toff apart without a refusal. With the port of before 5b066f3 every
 *     listen is put off for ever. */
#include "radio_internal.h"

#include "anchor_err.h"
#include "board.h"
#include "cc110l.h"
#include "cca.h"
#include "csl.h"
#include "drv_model.h"
#include "link.h"
#include "txgate.h"
#include "watchdog.h"

#include "test.h"
#include "vectors_freedo.h"

#include <stdarg.h>

/* --- The radio task's world, as far as the port sees it ------------------------ */
/* The virtual clock, microseconds. creep_us: every read moves it on by
 * that much (the bridge's clock runs while code runs; 0: it stands). */
static uint64_t clk = 5000000;
static uint32_t creep_us;

uint64_t now64(void) {
    clk += creep_us;
    return clk;
}
uint32_t timebase_us(void) {
    clk += creep_us;
    return (uint32_t)clk;
}
void delay_us(uint32_t us) {
    clk += us;
}

TaskHandle_t           radio_self;
uint32_t               pending_bits;
struct counters        radio_minute, radio_total;
struct anchor_err_minute radio_aerr;
volatile bool          gdo_irq_on = true;
volatile uint32_t      gdo0_edges;
struct radio_rx        radio_rx;
struct fe_sample       fe_sample;

static bool     pkt_arriving; /* a frame is being received */
static unsigned flushes, leds, checkins, reports, logs;

bool packet_arriving(void) {
    return pkt_arriving;
}
bool rx_flush_and_arm(void) {
    flushes++;
    return true;
}
int rssi_x2(uint8_t raw) {
    return cca_rssi_x2(raw);
}
void board_led(enum led led, bool on) {
    (void)led;
    (void)on;
    leds++;
}
void watchdog_checkin(enum wdg_task who) {
    (void)who;
    checkins++;
}
bool rng_try_bytes(void *out, size_t len) {
    (void)out;
    (void)len;
    return false;
}
uint16_t gpio_get(uint32_t gpioport, uint16_t gpios) {
    (void)gpioport;
    (void)gpios;
    return 0;
}
void log_printf(const char *fmt, ...) {
    (void)fmt;
    logs++;
}
static struct csl_report last_report;
void link_on_report(const struct csl_report *r) {
    last_report = *r;
    reports++;
}

/* --- The driver -------------------------------------------------------------------
 * The rules for frames of ours from tests/host/drv_model.h; the chip's
 * side as the port needs it: a frame of the task is on the air from its
 * stamp for its nominal time (MARCSTATE TX until then), then RX. */
static struct drv_model drv;
static enum cc110l_tx_result force = CC_TX_OK; /* a refusal of the checks before the rules */
static bool     task_active;                   /* the task's frame, until cc110l_tx_done() */
static uint64_t task_end;                      /* its end on the air */
static bool     rssi_busy, rssi_fail, verify_fail;
static unsigned starts, starts_cca, aborts, dones, frames_out;
static unsigned toff_asks; /* cc110l_toff_left_us() and the follow-up's */
static uint32_t air_us;
static uint8_t  last_frame[MAC_FRAME_MAX];
static uint64_t last_stamp;

static const uint8_t own[8] = {0x10, 0x20, 0x30, 0x40, 0x50, 0xC5, 0x1B, 0x00};
#define TEST_PAN 0x4E43u

bool cc110l_tx_expected(void) {
    return task_active || clk < drv_busy_until(&drv);
}

/* followup: cc110l_tx_followup()'s frame (PSA, RADIO_FP_COALESCE): a Toff
 * refusal lifted while the dialogue lets it go (owner decision
 * 2026-12-17). */
static enum cc110l_tx_result
tx_begin(const uint8_t *frame, size_t len, unsigned flags, bool cca, bool followup) {
    if (cc110l_tx_expected()) {
        return CC_TX_BUSY;
    }
    if (force != CC_TX_OK) {
        return force;
    }
    static const struct txgate_radio radio = {0x21, 0x32, 0x76, TXGATE_TEST_CHANNEL, 0x22, 0xF8, 0};
    CHECK_EQ(txgate_check_frame(&radio, own, TEST_PAN, frame, len, NULL, flags), TXGATE_OK);
    bool            cont  = false;
    uint32_t        extra = 0;
    enum drv_result rule  = drv_check(&drv, clk, len, &cont, &extra);
    bool            dlg   = false;
    if (rule == DRV_TOFF && followup && drv_followup_in_dialogue(&drv, frame + 3, len, clk)) {
        drv.toff--;
        rule = DRV_OK;
        dlg  = true;
    }
    if (rule == DRV_TOFF) {
        return CC_TX_TOFF;
    }
    if (rule == DRV_TON) {
        return CC_TX_TON;
    }
    if (cca && (rssi_busy || rssi_fail)) {
        return CC_TX_CCA;
    }
    air_us += AIRTIME_FRAME_US(len) + extra;
    last_stamp = clk;
    drv_task_sent(&drv, last_stamp, len, cont);
    drv_task_frame(&drv, frame, len, dlg);
    memcpy(last_frame, frame, len);
    task_active = true;
    task_end    = last_stamp + PHY_IDLE_TO_TX_US + (PHY_FRAME_EXTRA_BYTES + len) * PHY_BYTE_US;
    frames_out++;
    return CC_TX_OK;
}

enum cc110l_tx_result cc110l_tx_start(const uint8_t *frame, size_t len, unsigned flags) {
    starts++;
    return tx_begin(frame, len, flags, false, false);
}
enum cc110l_tx_result cc110l_tx_start_cca(const uint8_t *frame, size_t len, unsigned flags) {
    starts_cca++;
    return tx_begin(frame, len, flags, true, false);
}
#if RADIO_PSA && RADIO_FP_COALESCE
static unsigned starts_fu;
static uint32_t fu_lead_us; /* the lead of the last cc110l_followup_toff_left_us() */
enum cc110l_tx_result cc110l_tx_followup(const uint8_t *frame, size_t len, unsigned flags) {
    starts_fu++;
    return tx_begin(frame, len, flags, true, true);
}
uint32_t cc110l_followup_toff_left_us(const uint8_t dst[MAC_EUI_LEN], size_t len, uint32_t lead_us) {
    toff_asks++;
    fu_lead_us    = lead_us;
    uint32_t left = drv_toff_left(&drv, clk);
    if (left != 0u
        && drv_followup_in_dialogue(&drv, dst, len, clk + lead_us + CC110L_FOLLOWUP_SLACK_US)) {
        return 0u;
    }
    return left;
}
#endif
enum cc110l_tx_result cc110l_tx_answer(const uint8_t *frame,
                                       size_t         len,
                                       const uint8_t  answered[MAC_HDR_LEN],
                                       unsigned       flags) {
    (void)frame;
    (void)len;
    (void)answered;
    (void)flags;
    CHECK(!"the coordinator's port answers no frame");
    return CC_TX_REFUSED;
}
bool cc110l_tx_feed(size_t *left) {
    *left = 0;
    return true;
}
bool cc110l_read_status_stable(uint8_t addr, uint8_t *val) {
    if (addr == CC_RSSI) {
        if (rssi_fail) {
            return false;
        }
        /* RSSI_dBm = signed / 2 - 74 (src/cca.h): -50 dBm busy, -100 quiet. */
        *val = (uint8_t)(int8_t)(rssi_busy ? 2 * (-50 + 74) : 2 * (-100 + 74));
        return true;
    }
    if (addr == CC_MARCSTATE) {
        *val = clk < task_end ? CC_MARC_TX : CC_MARC_RX;
        return true;
    }
    if (addr == CC_TXBYTES) {
        *val = 0;
        return true;
    }
    return false;
}
void cc110l_tx_done(void) {
    task_active = false;
    dones++;
}
void cc110l_tx_abort(void) {
    task_active = false;
    aborts++;
}
uint32_t cc110l_toff_left_us(void) {
    toff_asks++;
    return drv_toff_left(&drv, timebase_us());
}
uint32_t cc110l_airtime_used_us(void) {
    return air_us;
}
bool cc110l_tx_verify_channel(void) {
    return !verify_fail;
}
enum txgate_verdict cc110l_tx_verdict(void) {
    return TXGATE_OK;
}

/* The task's wait for a tick (src/radio_csl.c tx_wait_tick()): until the
 * frame on the air ends, at most a tick of 1 ms. */
BaseType_t xTaskNotifyWait(uint32_t clear_on_entry, uint32_t clear_on_exit, uint32_t *bits, TickType_t ticks) {
    (void)clear_on_entry;
    (void)clear_on_exit;
    (void)ticks;
    *bits        = 0;
    uint64_t end = clk + 1000u;
    if (task_active && task_end > clk && task_end < end) {
        end = task_end;
    }
    uint64_t own_end = drv_busy_until(&drv);
    if (own_end > clk && own_end < end) {
        end = own_end;
    }
    clk = end;
    return pdFALSE;
}

/* An Enhanced ACK of ours ends (its charge) at end_us: its edges on GDO0,
 * as the interrupt's ACK makes them. */
static void own_ack_ends(uint64_t end_us) {
    drv_own_frame_ends(&drv, end_us, MAC_ACK_LEN);
    gdo0_edges += 2u;
}

static void reset_world(void) {
    drv_reset(&drv);
    force       = CC_TX_OK;
    task_active = false;
    task_end    = 0;
    rssi_busy = rssi_fail = verify_fail = pkt_arriving = false;
    gdo_irq_on                                         = true;
    creep_us                                           = 0;
    starts = starts_cca = aborts = dones = frames_out = toff_asks = 0;
    air_us                                            = 0;
    memset(&radio_minute, 0, sizeof radio_minute);
    memset(&radio_total, 0, sizeof radio_total);
    clk += 10000000u; /* any frame of an earlier test long past */
}

/* A wake-up frame to a device, as the coordinator builds its trains. */
static size_t wake_frame(uint8_t *w) {
    static const uint8_t dst[2] = {0xA2, 0xA1};
    mac_build_wakeup(w, TEST_PAN, 0x40, dst, 10);
    return MAC_WAKE_LEN;
}

/* --- csl_port_tx_free_at() ---------------------------------------------------------- */
/* src/csl.h contract: 0 when a transmission may start now, whatever the
 * clock did since the coordinator read it; else an absolute time no
 * earlier than the end of Toff. With the port of before 5b066f3 (now64()
 * plus the time left) the first check fails: it answered a time after the
 * coordinator's now, which put every listen off. */
static void test_free_at(void) {
    reset_world();
    creep_us = 3;
    CHECK_EQ(csl_port_tx_free_at(), 0u); /* nothing sent since boot */

    uint8_t w[MAC_WAKE_LEN];
    size_t  n = wake_frame(w);
    CHECK(csl_port_send(w, n, 0));
    uint64_t end = last_stamp + AIRTIME_FRAME_US(n); /* the charged end */
    uint64_t at  = csl_port_tx_free_at();
    CHECK(at >= end + PSA_TOFF_US);
    CHECK(at <= end + PSA_TOFF_US + 10u * creep_us);
    /* Toff over: 0 at once, with the clock still running. */
    clk = end + PSA_TOFF_US;
    CHECK_EQ(csl_port_tx_free_at(), 0u);
    CHECK_EQ(csl_port_tx_free_at(), 0u);

    /* An Enhanced ACK of ours: from its charged end. */
    own_ack_ends(clk + 2000u);
    end = clk + 2000u;
    at  = csl_port_tx_free_at();
    CHECK(at >= end + PSA_TOFF_US && at <= end + PSA_TOFF_US + 10u * creep_us);
    clk = end + PSA_TOFF_US - 50u;
    CHECK(csl_port_tx_free_at() >= end + PSA_TOFF_US);
    clk = end + PSA_TOFF_US + 1u;
    CHECK_EQ(csl_port_tx_free_at(), 0u);
}

/* --- csl_port_send() ------------------------------------------------------------------ */
static void test_send(void) {
    uint8_t w[MAC_WAKE_LEN];
    size_t  n = wake_frame(w);

    /* A frame goes out through cc110l_tx_start() and is done when it has
     * left the chip; the first frame after a listen (CSL_SEND_CCA) through
     * cc110l_tx_start_cca(). */
    reset_world();
    CHECK(csl_port_send(w, n, 0));
    CHECK_EQ(starts, 1);
    CHECK_EQ(starts_cca, 0);
    CHECK_EQ(dones, 1);
    CHECK(clk >= task_end);
    CHECK_EQ(radio_minute.tx_frames, 1);
    CHECK(!csl_port_send_cca_busy());
    clk += PSA_TOFF_US + AIRTIME_FRAME_US(n);
    CHECK(csl_port_send(w, n, CSL_SEND_CCA));
    CHECK_EQ(starts_cca, 1);
    CHECK_EQ(radio_minute.tx_frames, 2);

    /* The listen's last sample busy: not sent, a busy listen; the next
     * send clears it. */
    clk += PSA_TOFF_US + AIRTIME_FRAME_US(n);
    rssi_busy = true;
    CHECK(!csl_port_send(w, n, CSL_SEND_CCA));
    CHECK(csl_port_send_cca_busy());
    CHECK_EQ(radio_minute.lbt_final_busy, 1);
    CHECK_EQ(radio_minute.tx_refused, 0);
    rssi_busy = false;
    CHECK(csl_port_send(w, n, CSL_SEND_CCA));
    CHECK(!csl_port_send_cca_busy());

    /* Each refusal of the driver: false, the chip untouched (no abort, no
     * flush), counted, and not a busy listen. */
    static const enum cc110l_tx_result refusals[] = {CC_TX_DISABLED,
                                                     CC_TX_REFUSED,
                                                     CC_TX_BUSY,
                                                     CC_TX_NO_LOCK,
                                                     CC_TX_DUTY,
                                                     CC_TX_NO_PA,
                                                     CC_TX_TOFF,
                                                     CC_TX_TON};
    for (unsigned i = 0; i < sizeof refusals / sizeof refusals[0]; i++) {
        reset_world();
        force = refusals[i];
        CHECK(!csl_port_send(w, n, CSL_SEND_CCA));
        CHECK(!csl_port_send_cca_busy());
        CHECK_EQ(radio_minute.tx_refused, 1);
        CHECK_EQ(radio_minute.tx_no_lock, refusals[i] == CC_TX_NO_LOCK);
        CHECK_EQ(radio_minute.tx_duty, refusals[i] == CC_TX_DUTY);
        CHECK_EQ(radio_minute.tx_toff, refusals[i] == CC_TX_TOFF);
        CHECK_EQ(radio_minute.tx_ton, refusals[i] == CC_TX_TON);
        CHECK_EQ(radio_minute.tx_frames + radio_minute.tx_fail, 0);
        CHECK_EQ(aborts + flushes, 0);
    }

    /* The driver's own rules. A frame 6 ms after the last one (past
     * Tdisregard) is a new transmission inside Toff: refused in a PSA
     * build, sent in a 1 % build (a close start). 3 ms after it: it
     * continues the train. */
    reset_world();
    CHECK(csl_port_send(w, n, 0));
    clk += 3000u;
    CHECK(csl_port_send(w, n, 0));
    clk += PSA_TDISREGARD_US + 1000u;
    bool sent = csl_port_send(w, n, 0);
    CHECK_EQ(sent, !RADIO_PSA);
    CHECK_EQ(radio_minute.tx_toff, RADIO_PSA);
    CHECK_EQ(drv.toff, RADIO_PSA);
    CHECK_EQ(drv.close, !RADIO_PSA);

    /* An Enhanced ACK of ours still on the air: waited out (the driver's
     * watch, its nominal time and 2 ms), then the frame. A PSA build then
     * refuses it for Toff (nothing continues an ACK); a 1 % build sends
     * it after the ACK. */
    reset_world();
    uint64_t ack_end = clk + 1500u;
    own_ack_ends(ack_end);
    uint64_t watch = drv_busy_until(&drv);
    sent           = csl_port_send(w, n, 0);
    CHECK(clk >= watch);
    CHECK_EQ(sent, !RADIO_PSA);
    CHECK_EQ(radio_minute.tx_toff, RADIO_PSA);
    if (sent) {
        CHECK(last_stamp >= watch);
    }

    /* The GDO interrupts off (storm guard, failed bring-up): nothing. */
    reset_world();
    gdo_irq_on = false;
    CHECK(!csl_port_send(w, n, 0));
    CHECK_EQ(starts + starts_cca, 0);
    CHECK_EQ(radio_minute.tx_refused, 1);
}

/* --- The listen ----------------------------------------------------------------------- */
/* One listen of the coordinator's length, as the radio task runs it: begin,
 * the spin (sampling) until the verdict, the verdict. mid: called once,
 * half way. Returns the verdict (true: busy). */
static bool listen(void (*mid)(void)) {
    csl_port_listen_begin();
    CHECK(lbt_listening);
    uint64_t t0 = clk;
    (void)lbt_listen_spin(CSL_LBT_LISTEN_US / 2u);
    if (mid) {
        mid();
    }
    uint64_t done = t0 + CSL_LBT_LISTEN_US;
    for (unsigned guard = 0; guard < 100 && clk < done; guard++) {
        if (!lbt_listen_spin((uint32_t)(done - clk))) {
            /* Busy already: the task serves the receiver, then comes back
             * at the verdict's time. */
            clk = done;
        }
    }
    bool busy = csl_port_listen_busy();
    CHECK(!lbt_listening);
    return busy;
}

static void mid_rssi(void) {
    rssi_busy = true;
    (void)lbt_listen_spin(100u);
    rssi_busy = false;
}
static void mid_gap(void) {
    clk += CCA_GAP_MAX_US + 50u; /* the task away, no sample */
}
static void mid_ack(void) {
    own_ack_ends(clk + 1500u);
}
static void mid_packet(void) {
    pkt_arriving = true;
    (void)lbt_listen_spin(100u);
    pkt_arriving = false;
    gdo0_edges += 2u;
}
static void mid_read_fail(void) {
    rssi_fail = true;
    (void)lbt_listen_spin(100u);
    rssi_fail = false;
}

static void test_listen(void) {
    /* Clear: sampled all through, at most every LBT_SAMPLE_US (40 us). */
    reset_world();
    CHECK(!listen(NULL));
    CHECK_EQ(radio_minute.lbt_listens, 1);
    CHECK_EQ(radio_minute.lbt_rssi_busy + radio_minute.lbt_sync_busy + radio_minute.lbt_short_busy
                 + radio_minute.lbt_gap_busy,
             0);

    struct {
        void (*mid)(void);
        uint32_t *count;
    } cases[] = {
        {mid_rssi, &radio_minute.lbt_rssi_busy},
        {mid_packet, &radio_minute.lbt_sync_busy},
        {mid_ack, &radio_minute.lbt_sync_busy},
        {mid_gap, &radio_minute.lbt_gap_busy},
        {mid_read_fail, &radio_minute.lbt_gap_busy},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        reset_world();
        CHECK(listen(cases[i].mid));
        CHECK_EQ(*cases[i].count, 1);
        CHECK_EQ(radio_minute.lbt_rssi_busy + radio_minute.lbt_sync_busy + radio_minute.lbt_short_busy
                     + radio_minute.lbt_gap_busy,
                 1);
    }

    /* Too short: the verdict right after the start (the task came back at
     * the train's start), however quiet. */
    reset_world();
    csl_port_listen_begin();
    clk += CCA_MIN_US / 2u;
    CHECK(csl_port_listen_busy());
    CHECK_EQ(radio_minute.lbt_short_busy, 1);
    /* Just long enough, sampled through: clear. */
    csl_port_listen_begin();
    CHECK(lbt_listen_spin(CCA_MIN_US + 10u));
    CHECK(!csl_port_listen_busy());

    /* Busy at its start: an Enhanced ACK of ours still on the air (within
     * the driver's 2 ms watch after it ended), a frame arriving, or
     * registers that do not read back. */
    reset_world();
    own_ack_ends(clk - 500u);
    CHECK(listen(NULL));
    CHECK_EQ(radio_minute.lbt_sync_busy, 1);
    reset_world();
    pkt_arriving = true;
    csl_port_listen_begin();
    pkt_arriving = false;
    CHECK(!lbt_listen_spin(CSL_LBT_LISTEN_US));
    clk += CSL_LBT_LISTEN_US;
    CHECK(csl_port_listen_busy());
    reset_world();
    verify_fail = true;
    CHECK(listen(NULL));
    verify_fail = false;
}

/* --- The coordinator over this port -------------------------------------------------- */
static struct ccm_key key;

#if RADIO_PSA && RADIO_FP_COALESCE
/* The Frame Pending follow-up through the port (owner decision 2026-12-17,
 * #76): csl_port_fp_free_at() hands the driver the lead to the frame's
 * start; CSL_SEND_FOLLOWUP with CSL_SEND_CCA, and only then, goes through
 * cc110l_tx_followup(); the mark is not kept for the next frame. Within
 * Toff of our Data frame with Frame Pending only the marked frame to the
 * same device goes. */
static void test_followup_port(void) {
    static const uint8_t dev[8]   = {0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xC5, 0x1B, 0x00};
    static const uint8_t other[8] = {0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xC5, 0x1B, 0x00};
    static const uint8_t body[20] = {0x60, 1, 2, 3};
    uint8_t              dfp[MAC_FRAME_MAX], dn[MAC_FRAME_MAX], dx[MAC_FRAME_MAX];
    size_t nfp = mac_build_data(&key, dfp, sizeof dfp, true, 1, dev, own, 1, body, sizeof body);
    size_t nn  = mac_build_data(&key, dn, sizeof dn, false, 2, dev, own, 2, body, sizeof body);
    size_t nx  = mac_build_data(&key, dx, sizeof dx, false, 3, other, own, 3, body, sizeof body);
    CHECK(nfp > 0 && nn > 0 && nx > 0);
    reset_world();
    starts_fu = 0;
    CHECK(csl_port_send(dfp, nfp, CSL_SEND_CCA)); /* opens the dialogue */
    clk += 7000u;                                 /* the device's ACK */
    CHECK_EQ(csl_port_fp_free_at(dev, nn, clk + 1500u), 0u);
    CHECK(fu_lead_us >= 1400u && fu_lead_us <= 1500u);
    CHECK(csl_port_fp_free_at(other, nx, clk) > clk);
    CHECK(csl_port_tx_free_at() > clk);
    /* Without the mark, or the mark without CSL_SEND_CCA: an ordinary
     * frame, refused for Toff. */
    CHECK(!csl_port_send(dn, nn, CSL_SEND_CCA));
    CHECK(!csl_port_send(dn, nn, CSL_SEND_FOLLOWUP));
    CHECK_EQ(starts_fu, 0);
    CHECK_EQ(radio_minute.tx_toff, 2);
    /* To another device: through cc110l_tx_followup(), refused. */
    CHECK(!csl_port_send(dx, nx, CSL_SEND_CCA | CSL_SEND_FOLLOWUP));
    CHECK_EQ(starts_fu, 1);
    CHECK_EQ(radio_minute.tx_toff, 3);
    /* The follow-up: within Toff, as part of the dialogue. */
    CHECK(csl_port_send(dn, nn, CSL_SEND_CCA | CSL_SEND_FOLLOWUP));
    CHECK_EQ(starts_fu, 2);
    CHECK_EQ(drv.dlg_followups, 1);
    CHECK(memcmp(last_frame, dn, nn) == 0);
    /* Its frame had no Frame Pending: a second one is refused. */
    clk += 7000u;
    CHECK(!csl_port_send(dn, nn, CSL_SEND_CCA | CSL_SEND_FOLLOWUP));
    CHECK_EQ(drv.dlg_followups, 1);
    /* The mark does not stick: after Toff the next frame goes the
     * ordinary way. */
    clk += PSA_TOFF_US + 30000u;
    unsigned c0 = starts_cca;
    CHECK(csl_port_send(dx, nx, CSL_SEND_CCA));
    CHECK_EQ(starts_cca, c0 + 1u);
    CHECK_EQ(starts_fu, 3);
    CHECK_EQ(drv.dlg_followups, 1);
}
#endif

/* The radio task's loop as far as the coordinator goes: csl_step(), and its
 * wait spent sampling while a listen runs (lbt_listen_spin()), else
 * asleep, at most 100 ms. Steps until n reports more, or max steps.
 * ack_after_setup: once a transaction is set up, an Enhanced ACK of ours
 * goes on the air, ending 300 us later (before its listen can start). */
static bool ack_after_setup;

static unsigned run_to_reports(unsigned n, unsigned max) {
    unsigned r0 = reports, steps = 0;
    while (reports < r0 + n && steps < max) {
        bool     was_idle = csl_idle();
        uint32_t wait     = csl_step();
        steps++;
        if (ack_after_setup && was_idle && !csl_idle()) {
            own_ack_ends(clk + 300u);
            ack_after_setup = false;
        }
        if (wait == 0) {
            continue;
        }
        if (wait > 100000u) {
            wait = 100000u;
        }
        if (lbt_listening) {
            (void)lbt_listen_spin(wait);
        } else {
            clk += wait;
        }
    }
    return steps;
}

/* Advertisements queued one after another and at once, with the clock
 * running between csl_step()'s now and every port call (the bench's
 * cea6704 case: 27,000 "listens moved for toff" a minute, nothing sent):
 * each goes out within a bounded number of steps, no listen is moved for
 * Toff without a frame of ours outside the coordinator, and the driver
 * refuses nothing, so each train starts Toff or more after the last one's
 * charged end. An Enhanced ACK of ours just before a listen moves that
 * listen once in a PSA build. A 1 % build never asks for Toff. */
static void test_coordinator_clock_runs(void) {
    reset_world();
    creep_us              = 2;
    struct csl_config cfg = {.pan = TEST_PAN, .key = {&key, NULL}, .counter = 1000, .counter_limit = UINT32_MAX};
    memcpy(cfg.own, own, 8);
    csl_init(&cfg);
    static const uint8_t ra[20] = {0x7B, 0x3B, 58, 134};
    uint32_t             w0     = csl_stats()->toff_waits;
    for (uint16_t id = 1; id <= 4; id++) {
        CHECK(csl_enqueue_broadcast(ra, sizeof ra, id, 0, CSL_KEY_NETWORK));
        unsigned f0    = frames_out;
        unsigned steps = run_to_reports(1, 20000u);
        CHECK(steps < 20000u);
        if (steps >= 20000u) {
            printf("test_radio_csl: listens put off for ever (%u moved for Toff, nothing sent)\n",
                   (unsigned)(csl_stats()->toff_waits - w0));
            return;
        }
        CHECK_EQ(last_report.outcome, CSL_DELIVERED);
        CHECK(frames_out > f0 + 200u); /* a full train */
    }
    CHECK_EQ(csl_stats()->toff_waits, w0);
    CHECK_EQ(drv.toff + drv.ton + drv.busy, 0);

    /* Two at once: the second waits for Toff by the schedule, no refusal. */
    CHECK(csl_enqueue_broadcast(ra, sizeof ra, 5, 0, CSL_KEY_NETWORK));
    CHECK(csl_enqueue_broadcast(ra, sizeof ra, 6, 0, CSL_KEY_NETWORK));
    CHECK(run_to_reports(2, 40000u) < 40000u);
    CHECK_EQ(last_report.outcome, CSL_DELIVERED);
    CHECK_EQ(csl_stats()->toff_waits, w0);
    CHECK_EQ(drv.toff + drv.ton + drv.busy, 0);

    /* An Enhanced ACK of ours ends just before the next listen: that
     * listen moves once, then the frame goes. */
    clk += 1000000u;
    CHECK(csl_enqueue_broadcast(ra, sizeof ra, 7, 0, CSL_KEY_NETWORK));
    ack_after_setup = true;
    CHECK(run_to_reports(1, 20000u) < 20000u);
    CHECK(!ack_after_setup);
    if (!RADIO_PSA && last_report.outcome == CSL_BUSY) {
        /* No Toff in a 1 % build: the ACK (2 ms in the driver's watch) was
         * on the air in the listen, a busy one; deferred, then sent. */
        CHECK(!last_report.final);
        CHECK_EQ(radio_minute.lbt_sync_busy, 1);
        CHECK(run_to_reports(1, 20000u) < 20000u);
    }
    CHECK_EQ(last_report.outcome, CSL_DELIVERED);
    CHECK_EQ(csl_stats()->toff_waits, w0 + (RADIO_PSA ? 1u : 0u));
    CHECK_EQ(drv.toff + drv.ton + drv.busy, 0);
    if (!RADIO_PSA) {
        CHECK_EQ(toff_asks, 0);
    }
    printf("test_radio_csl: clock running %u us a read: 7 advertisements, %u frames, %u listens, "
           "%u moved for Toff\n",
           (unsigned)creep_us,
           frames_out,
           (unsigned)radio_minute.lbt_listens,
           (unsigned)(csl_stats()->toff_waits - w0));
}

int main(void) {
    ccm_set_key(&key, v_key.p);
    test_free_at();
    test_send();
    test_listen();
    test_coordinator_clock_runs();
#if RADIO_PSA && RADIO_FP_COALESCE
    test_followup_port();
#endif
    return TEST_REPORT(TEST_NAME);
}
