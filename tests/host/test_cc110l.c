/* Host tests for the transmit functions of the radio driver, src/cc110l.c
 * (#17), with the transmitter switched ON, against a simulated CC110L
 * (cc110l_model.h). The question each test asks is what reaches the chip:
 * an STX strobe, on which carrier by the chip's own registers, with which
 * bytes.
 *
 * The firmware's switch RADIO_TX_ALLOWED is a build option, ON by default
 * (cmake/CMakeLists.txt, owner decision 2026-11-17): this program tests the
 * driver as the default firmware builds it, and tests/host/Makefile
 * compiles it with RADIO_TX_ALLOWED=1. test_cc110l_off.c tests a
 * receive-only build (RADIO_TX_ALLOWED=0).
 *
 * The network channel is a build option too (RADIO_NET_CHANNEL, stage
 * P7.1, src/txgate.h): test_cc110l runs the default channel 16,
 * test_cc110l_ch26 the channel-26 build with its opt-in RADIO_ALLOW_CH26
 * (tests/host/Makefile). In that one every STX must be on channel 26's own
 * carrier, and its neighbours stay refused. */
#include "../../src/cc110l.c"

#include "cc110l_model.h"
#include "test.h"

_Static_assert(RADIO_TX_ALLOWED == 1, "this program tests the driver with the transmitter built in");

#define CH16_HZ 866324157ll /* the test channel 16 (src/txgate.h) */
#define CH26_HZ 868323668ll /* the protected channel */
#if RADIO_NET_CHANNEL == 16 && !TXGATE_NET_ON_PROTECTED
#define TEST_HZ   CH16_HZ
#define OTHER_CH  26u /* a channel the chip may be moved to behind the shadow */
#define PROT_DIST 999000 /* every STX at least this far from channel 26 */
#elif RADIO_NET_CHANNEL == 26 && TXGATE_NET_ON_PROTECTED
#define TEST_HZ   CH26_HZ
#define OTHER_CH  16u
#define PROT_DIST 0 /* channel 26's own carrier; TEST_HZ checks it */
#else
#error "test_cc110l covers the channel 16 and channel 26 builds"
#endif
#define MIN_US  60000000u

#if RADIO_PSA
/* In a PSA build (src/psa.h) the scripted tests let Toff pass before each
 * new frame, ACK read-back or beacon unless a frame of ours is still on the
 * air (those tests look at CC_TX_BUSY), so that each one is a transmission
 * of its own and the guard is what they test. The calls in parentheses,
 * (cc110l_tx_start)(...), bypass this: test_psa(), test_duty() and
 * test_random() test the polite access rules themselves. */
static void psa_wait_toff(void) {
    if (!cc110l_tx_expected()) {
        uint32_t left = cc110l_toff_left_us();
        if (left) {
            delay_us(left);
        }
    }
}
static enum cc110l_tx_result psa_tx_start(const uint8_t *f, size_t n, unsigned fl) {
    psa_wait_toff();
    return (cc110l_tx_start)(f, n, fl);
}
static enum cc110l_tx_result
psa_tx_answer(const uint8_t *f, size_t n, const uint8_t *a, unsigned fl) {
    psa_wait_toff();
    return (cc110l_tx_answer)(f, n, a, fl);
}
static bool psa_verify(void) {
    while (cc110l_tx_expected()) {
        delay_us(1000u); /* an ACK of ours still on the air */
    }
    psa_wait_toff();
    return (cc110l_tx_verify_channel)();
}
#define cc110l_tx_start(f, n, fl)     psa_tx_start(f, n, fl)
#define cc110l_tx_answer(f, n, a, fl) psa_tx_answer(f, n, a, fl)
#define cc110l_tx_verify_channel()    psa_verify()
#endif

static const uint8_t own[8]     = {0x11, 0x22, 0x33, 0x44, 0x55, 0xC5, 0x1B, 0x00};
#if TXGATE_NET_ON_PROTECTED
/* The channel-26 build sends unicast to its pairing target only (src/txgate.h
 * rule 6): the device is the target of provision/peer/provision.h. */
static const uint8_t device[8] = {0x0b, 0xb1, 0xce, 0xfa, 0x07, 0xc5, 0x1b, 0x00};
#else
static const uint8_t device[8] = {0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xC5, 0x1B, 0x00};
#endif
static const uint8_t another[8] = {0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xC5, 0x1B, 0x00};
static const uint8_t key_bytes[CCM_KEY_LEN] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
static struct ccm_key key;

/* The carrier registers of src/radio_bringup.c's table, on channel ch; MCSM1 and
 * PKTCTRL0 as there, because the driver's guard looks at them. */
static uint8_t table[CC_NUM_CONFIG_REGS];

static void make_table(unsigned ch) {
    memset(table, 0, sizeof table);
    table[CC_FREQ2]    = 0x21;
    table[CC_FREQ1]    = 0x32;
    table[CC_FREQ0]    = 0x76;
    table[CC_CHANNR]   = (uint8_t)ch;
    table[CC_MDMCFG1]  = 0x22;
    table[CC_MDMCFG0]  = 0xF8;
    table[CC_MCSM1]    = 0x3F;
    table[CC_PKTCTRL0] = 0x05;
}

/* What the radio task's bring-up does: reset, the whole table, calibrate,
 * RX. */
static void bring_up_table(void) {
    uint8_t  fs[3];
    unsigned tries = 0;
    CHECK(cc110l_reset());
    CHECK(cc110l_write_burst(0x00, table, sizeof table));
    CHECK(cc110l_set_pa(RADIO_PA_LEVEL));
    CHECK_EQ(cc110l_calibrate(fs, &tries), CC_CAL_LOCKED);
    CHECK(cc110l_strobe(CC_SRX, NULL));
}

static void bring_up(unsigned ch) {
    make_table(ch);
    bring_up_table();
}

static long long dist(long long a, long long b) {
    return a > b ? a - b : b - a;
}

/* Every STX the chip has seen was on the test channel by the chip's own
 * registers, and nowhere near the protected one; no forbidden access and
 * no strobe in a wrong state ever. Called after every step. */
static void check_chip(void) {
    for (unsigned i = 0; i < chip.stx_count && i < MODEL_MAX_STX; i++) {
        CHECK(dist(chip.stx[i].carrier_hz, TEST_HZ) <= 51000);
        CHECK(dist(chip.stx[i].carrier_hz, CH26_HZ) >= PROT_DIST);
        CHECK_EQ(chip.stx[i].pa, RADIO_PA_LEVEL);
    }
    CHECK_EQ(chip.forbidden, 0);
    CHECK_EQ(chip.misuse, 0);
}

/* The same, and no strobe was lost behind an SIDLE: the scripted tests
 * never leave the chip in a state where the driver has to give one up. */
static void check_clean(void) {
    check_chip();
    CHECK_EQ(chip.dropped, 0);
}

static size_t wake_frame(uint8_t *out) {
    uint8_t dst_short[2] = {device[1], device[0]};
    mac_build_wakeup(out, MAC_PAN_TADO, 7, dst_short, 100);
    return MAC_WAKE_LEN;
}

static size_t data_frame(uint8_t *out, const uint8_t *dst, const uint8_t *src, size_t body_len) {
    uint8_t body[MAC_DATA_MAX_DGRAM];
    for (size_t i = 0; i < sizeof body; i++) {
        body[i] = (uint8_t)(i * 7u + 1u);
    }
    return mac_build_data(&key, out, MAC_FRAME_MAX, false, 9, dst, src, 1, body, body_len);
}

/* Let the frame on the air finish, and tell the driver, as the radio task
 * does once MARCSTATE has left TX with an empty TX FIFO. */
static void finish_frame(void) {
    model_air(300);
    CHECK_EQ(chip.st, M_RX);
    cc110l_tx_done();
}

static void sent_is(unsigned index, const uint8_t *frame, size_t len) {
    CHECK(chip.stx_count == index + 1u);
    if (chip.stx_count != index + 1u) {
        return;
    }
    const struct model_stx *x = &chip.stx[index];
    CHECK_EQ(x->air_n, len + 1u);
    CHECK_EQ(x->air[0], len);
    CHECK_MEM(x->air + 1, frame, len);
    CHECK(dist(x->carrier_hz, TEST_HZ) <= 1);
}

/* --- Nothing without table, identity and gate ---------------------------------- */
static void test_preconditions(void) {
    uint8_t f[MAC_FRAME_MAX];
    size_t  n = wake_frame(f);

    /* Driver state at boot: no table written, no calibration. */
    model_init();
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_NO_LOCK);
    CHECK(!cc110l_tx_verify_channel());
    CHECK_EQ(chip.stx_count, 0);
    CHECK_EQ(chip.tx_fifo_writes, 0);

    /* Table on the test channel, but no identity yet. */
    bring_up(TXGATE_TEST_CHANNEL);
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_REFUSED);
    CHECK_EQ(cc110l_tx_verdict(), TXGATE_NO_IDENTITY);
    CHECK_EQ(chip.stx_count, 0);
    CHECK_EQ(chip.tx_fifo_writes, 0);

    /* A partial table after a reset is not a table: even the calibration
     * fails on it, since the carrier registers cannot be checked. */
    cc110l_set_identity(own);
    cc110l_set_pan(MAC_PAN_TADO);
    CHECK(cc110l_reset());
    CHECK(cc110l_write_burst(CC_CHANNR, table + CC_CHANNR, 6));
    uint8_t  fs[3];
    unsigned tries;
    CHECK_EQ(cc110l_calibrate(fs, &tries), CC_CAL_ERROR);
    CHECK(cc110l_strobe(CC_SRX, NULL));
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_NO_LOCK);
    CHECK_EQ(chip.stx_count, 0);
    check_clean();
}

/* --- One frame, as approved ----------------------------------------------------- */
static void test_send(void) {
    uint8_t f[MAC_FRAME_MAX];
    size_t  n = wake_frame(f);

    model_init();
    bring_up(TXGATE_TEST_CHANNEL);
    /* Our network's PAN (#43, rule 7): without one, and for another PAN,
     * no wake-up frame goes out and the chip is not keyed. */
    cc110l_set_pan(MAC_PAN_NONE);
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_REFUSED);
    CHECK_EQ(cc110l_tx_verdict(), TXGATE_BAD_PAN);
    cc110l_set_pan(0x4E43u);
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_REFUSED);
    CHECK_EQ(cc110l_tx_verdict(), TXGATE_BAD_PAN);
    CHECK_EQ(chip.stx_count, 0);
    cc110l_set_pan(MAC_PAN_TADO);
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
    CHECK_EQ(chip.st, M_TX);
    CHECK(cc110l_tx_expected());
    size_t left = 99;
    CHECK(cc110l_tx_feed(&left));
    CHECK_EQ(left, 0);
    finish_frame();
    sent_is(0, f, n);
    CHECK(!cc110l_tx_expected());

    /* A Data frame of ours. */
    n = data_frame(f, device, own, 20);
    CHECK(n > 0);
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
    finish_frame();
    sent_is(1, f, n);
    check_clean();
}

/* --- One transmission at a time -------------------------------------------------- */
static void test_busy(void) {
    uint8_t f[MAC_FRAME_MAX];
    size_t  n = wake_frame(f);

    model_init();
    bring_up(TXGATE_TEST_CHANNEL);
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);

    /* A second frame while the first is on the air: refused, and the chip
     * is not touched (SIDLE would cut the first frame). */
    unsigned bytes = chip.spi_bytes;
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_BUSY);
    CHECK_EQ(chip.spi_bytes, bytes);
    CHECK_EQ(chip.frames_cut, 0);
    CHECK_EQ(chip.stx_count, 1);

    /* The frame has left the chip, but nobody has told the driver: its
     * margin still holds the next frame back... */
    model_air(300);
    CHECK_EQ(chip.st, M_RX);
    CHECK(cc110l_tx_expected());
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_BUSY);
    /* ...until cc110l_tx_done(): a wake-up train sends its frames back to
     * back, not 2 ms apart. */
    cc110l_tx_done();
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
    CHECK_EQ(chip.stx_count, 2);

    /* Without the report the margin runs out by itself: airtime of the 12
     * bytes plus preamble, sync, length and CRC, IDLE to TX, 2 ms. */
    model_air(300);
    delay_us((11u + 12u) * 160u + 75u + 2000u);
    CHECK(!cc110l_tx_expected());
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
    finish_frame();
    CHECK_EQ(chip.frames_cut, 0);
    check_clean();
}

/* --- Channels -------------------------------------------------------------------- */
static void test_channels(void) {
    uint8_t f[MAC_FRAME_MAX];
    size_t  n = wake_frame(f);

    model_init();
    for (unsigned ch = 0; ch < 256; ch++) {
        bring_up(ch);
        enum cc110l_tx_result r = cc110l_tx_start(f, n, 0);
        if (ch == TXGATE_TEST_CHANNEL) {
            CHECK_EQ(r, CC_TX_OK);
            finish_frame();
        } else {
            CHECK_EQ(r, CC_TX_REFUSED);
            CHECK_EQ(chip.st, M_RX);
        }
    }
    CHECK_EQ(chip.stx_count, 1);
    CHECK_EQ(chip.tx_fifo_writes, n + 1u);

    /* The protected channel by name, with the verdict (in the channel-26
     * build: a neighbour of it). */
#if TXGATE_NET_ON_PROTECTED
    bring_up(TXGATE_PROTECTED_CHANNEL - 1u);
#else
    bring_up(TXGATE_PROTECTED_CHANNEL);
#endif
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_REFUSED);
    CHECK_EQ(cc110l_tx_verdict(), TXGATE_PROTECTED);

    /* "Channel 16" moved onto 868.3 MHz by the base frequency: 10 channels
     * of 199.951 kHz are 0x13B0 FREQ units up. Refused in every build: as
     * the protected channel, or (channel-26 build) as off the plan. */
    make_table(16u);
    table[CC_FREQ1] = 0x46;
    table[CC_FREQ0] = 0x26;
    bring_up_table();
    CHECK(dist(model_carrier_hz(), CH26_HZ) <= 1);
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_REFUSED);
    CHECK_EQ(cc110l_tx_verdict(), TXGATE_NET_ON_PROTECTED ? TXGATE_OFF_PLAN : TXGATE_PROTECTED);
    CHECK_EQ(chip.stx_count, 1);
    check_clean();
}

/* --- The chip no longer holds what was written ------------------------------------ */
static void test_chip_changed(void) {
    uint8_t f[MAC_FRAME_MAX];
    size_t  n = wake_frame(f);

    /* A reset of the chip that the driver did not do (brown-out): the
     * registers are at their reset values, 800 MHz. */
    model_init();
    bring_up(TXGATE_TEST_CHANNEL);
    model_chip_reset();
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_REFUSED);
    CHECK_EQ(chip.stx_count, 0);
    CHECK_EQ(chip.tx_fifo_writes, 0);
    /* Refused until the table has been written again, even if the chip
     * reads right by then. */
    memcpy(chip.reg, table, sizeof table);
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_REFUSED);
    CHECK(!cc110l_tx_verify_channel());
    bring_up(TXGATE_TEST_CHANNEL);
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
    finish_frame();
    CHECK_EQ(chip.stx_count, 1);

    /* One bit in any register that sets the carrier, in the middle of a
     * train: the next frame does not go out. */
    static const uint8_t regs[] = {CC_CHANNR,  CC_FSCTRL0, CC_FREQ2,  CC_FREQ1,
                                   CC_FREQ0,   CC_MDMCFG1, CC_MDMCFG0};
    for (unsigned i = 0; i < sizeof regs; i++) {
        for (unsigned bit = 0; bit < 8; bit++) {
            bring_up(TXGATE_TEST_CHANNEL);
            unsigned before = chip.stx_count;
            CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
            finish_frame();
            chip.reg[regs[i]] ^= (uint8_t)(1u << bit);
            CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_REFUSED);
            CHECK_EQ(chip.stx_count, before + 1u);
        }
    }

    /* The chip on the protected channel behind a shadow that says 16 (in
     * the channel-26 build: on channel 16 behind a shadow that says 26). */
    bring_up(TXGATE_TEST_CHANNEL);
    unsigned before          = chip.stx_count;
    chip.reg[CC_CHANNR]      = OTHER_CH;
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_REFUSED);
    uint8_t ackf[MAC_ACK_LEN], up[MAC_FRAME_MAX];
    CHECK(data_frame(up, own, device, 10) > 0);
    CHECK(mac_ack_for_data(ackf, up, own, 0));
    CHECK(!cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_REFUSED);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
    CHECK_EQ(chip.stx_count, before);
    check_clean();
}

/* --- Frame rules, at the driver --------------------------------------------------- */
static void test_frames(void) {
    uint8_t f[MAC_FRAME_MAX];

    model_init();
    bring_up(TXGATE_TEST_CHANNEL);

    /* Somebody else's source address. */
    size_t n = data_frame(f, device, another, 20);
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_REFUSED);
    CHECK_EQ(cc110l_tx_verdict(), TXGATE_NOT_OUR_SRC);

    /* An Enhanced ACK through the frame path: there is no frame it answers. */
    uint8_t ackf[MAC_ACK_LEN], up[MAC_FRAME_MAX];
    CHECK(data_frame(up, own, device, 10) > 0);
    CHECK(mac_ack_for_data(ackf, up, own, 0));
    CHECK_EQ(cc110l_tx_start(ackf, sizeof ackf, 0), CC_TX_REFUSED);
    CHECK_EQ(cc110l_tx_verdict(), TXGATE_NO_ANSWER);

    /* Not a frame at all. */
    memset(f, 0xAA, sizeof f);
    CHECK_EQ(cc110l_tx_start(f, 40, 0), CC_TX_REFUSED);

    CHECK_EQ(chip.stx_count, 0);
    CHECK_EQ(chip.tx_fifo_writes, 0);
    CHECK_EQ(chip.st, M_RX);
    check_clean();

    /* A Data frame and a wake-up frame of ours to a device other than the
     * pairing target: refused in the channel-26 build (rule 6), the chip
     * not keyed; sent in the channel-16 build. */
    n            = data_frame(f, another, own, 20);
    unsigned stx = chip.stx_count;
#if TXGATE_NET_ON_PROTECTED
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_REFUSED);
    CHECK_EQ(cc110l_tx_verdict(), TXGATE_NOT_PEER);
    CHECK_EQ(chip.stx_count, stx);
    uint8_t other_short[2] = {another[1], another[0]};
    mac_build_wakeup(f, MAC_PAN_TADO, 7, other_short, 100);
    CHECK_EQ(cc110l_tx_start(f, MAC_WAKE_LEN, 0), CC_TX_REFUSED);
    CHECK_EQ(cc110l_tx_verdict(), TXGATE_NOT_PEER);
    CHECK_EQ(chip.stx_count, stx);
#else
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
    finish_frame();
    CHECK_EQ(chip.stx_count, stx + 1u);
#endif
    check_clean();
}

/* --- Enhanced Beacon (#19) ---------------------------------------------------------- */
/* freedo's request and beacon (tado/beacon_test.go:62, 90): the beacon goes
 * out only through cc110l_tx_answer(), as a pairing frame answering that
 * request, on the test channel; the driver's copy is wiped afterwards. */
/* An Enhanced Beacon of a bridge, the Beacon Request it answers, and the
 * joiner that sent it (also the dialogue test's, #90). */
static const uint8_t bridge[8] = {0x09, 0xa1, 0xce, 0xfa, 0x07, 0xc5, 0x1b, 0x00};
static const uint8_t joiner[8] = {0x0b, 0xb1, 0xce, 0xfa, 0x07, 0xc5, 0x1b, 0x00};
static const uint8_t ebr[27]   = {
    0x0b, 0xe8, 0x7b, 0xff, 0xff, 0xff, 0xff, 0x0b, 0xb1, 0xce, 0xfa, 0x07, 0xc5, 0x1b,
    0x00, 0x04, 0x58, 0x14, 0x63, 0xf9, 0x01, 0x47, 0xed, 0x74, 0xca, 0xf1, 0xbd,
};
static const uint8_t eb[32] = {
    0x18, 0xec, 0x59, 0xcd, 0xab, 0x0b, 0xb1, 0xce, 0xfa, 0x07, 0xc5,
    0x1b, 0x00, 0x09, 0xa1, 0xce, 0x08, 0x5a, 0x08, 0x64, 0xb7, 0x71,
    0x9c, 0x19, 0xe3, 0x42, 0x85, 0xc9, 0xcd, 0xed, 0x7e, 0xc2,
};

static void test_beacon(void) {
    model_init();
    bring_up(TXGATE_TEST_CHANNEL);
    cc110l_set_identity(bridge);
    CHECK_EQ(cc110l_tx_start(eb, sizeof eb, TXGATE_PAIRING), CC_TX_REFUSED);
    CHECK_EQ(cc110l_tx_verdict(), TXGATE_NO_ANSWER);
    CHECK_EQ(cc110l_tx_answer(eb, sizeof eb, NULL, TXGATE_PAIRING), CC_TX_REFUSED);
    CHECK_EQ(cc110l_tx_verdict(), TXGATE_NO_ANSWER);
    CHECK_EQ(cc110l_tx_answer(eb, sizeof eb, ebr, 0), CC_TX_REFUSED);
    CHECK_EQ(cc110l_tx_verdict(), TXGATE_NOT_TEST_CHANNEL);
    CHECK_EQ(chip.stx_count, 0);
    CHECK_EQ(chip.tx_fifo_writes, 0);

    CHECK_EQ(cc110l_tx_answer(eb, sizeof eb, ebr, TXGATE_PAIRING), CC_TX_OK);
    CHECK(cc110l_tx_expected());
    size_t left = 99;
    CHECK(cc110l_tx_feed(&left));
    CHECK_EQ(left, 0);
    CHECK(tx.buf[0] == sizeof eb);
    finish_frame();
    sent_is(0, eb, sizeof eb);
    static const uint8_t zero[sizeof tx.buf];
    CHECK_MEM(tx.buf, zero, sizeof tx.buf);

    /* Any other channel: refused before the chip is touched. */
    unsigned writes = chip.tx_fifo_writes;
    for (unsigned ch = 0; ch <= 49; ch++) {
        if (ch == TXGATE_TEST_CHANNEL) {
            continue;
        }
        bring_up(ch);
        CHECK_EQ(cc110l_tx_answer(eb, sizeof eb, ebr, TXGATE_PAIRING), CC_TX_REFUSED);
        CHECK(cc110l_tx_verdict() == TXGATE_NOT_TEST_CHANNEL
              || cc110l_tx_verdict() == TXGATE_PROTECTED);
    }
    CHECK_EQ(chip.tx_fifo_writes, writes);
    cc110l_set_identity(own);
    check_clean();
}

/* --- Enhanced ACK ------------------------------------------------------------------ */
static void test_ack(void) {
    uint8_t ackf[MAC_ACK_LEN], up[MAC_FRAME_MAX], other[MAC_FRAME_MAX];
    CHECK(data_frame(up, own, device, 10) > 0);        /* a device to us */
    CHECK(data_frame(other, another, device, 10) > 0); /* a device to another node */

    model_init();
    bring_up(TXGATE_TEST_CHANNEL);
    CHECK(mac_ack_for_data(ackf, up, own, 0));

    /* Nothing prepared: the interrupt sends nothing. */
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);

    /* Not without a read-back of the frequency registers since the reset. */
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_REFUSED);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);

    /* The normal case, and at most once. */
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    CHECK_EQ(chip.stx_count, 0);
    CHECK_EQ(chip.tx_fifo_writes, 0); /* the chip sees nothing before the interrupt */
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_SENT);
    CHECK(cc110l_tx_expected());
    model_air(300);
    sent_is(0, ackf, sizeof ackf);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
    CHECK_EQ(chip.stx_count, 1);
    delay_us(10000);

    /* A frame for another node: no ACK can be prepared for it, whatever
     * the caller passes as the ACK. */
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, other), CC_TX_REFUSED);
    CHECK_EQ(cc110l_tx_verdict(), TXGATE_NOT_FOR_US);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
    uint8_t forged[MAC_ACK_LEN];
    mac_build_enh_ack(forged, other[2], device, another, 0);
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(forged, other), CC_TX_REFUSED);
    CHECK_EQ(cc110l_tx_verdict(), TXGATE_NOT_FOR_US);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
    /* The right frame, the wrong answer (another sequence number). */
    mac_build_enh_ack(forged, (uint8_t)(up[2] + 1u), device, own, 0);
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(forged, up), CC_TX_REFUSED);
    CHECK_EQ(cc110l_tx_verdict(), TXGATE_WRONG_ANSWER);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
    /* A refused prepare also drops the ACK prepared before it. */
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, other), CC_TX_REFUSED);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);

    /* One read-back covers one ACK: the next prepare needs its own. */
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_REFUSED);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);

    /* Cancelled. */
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    cc110l_ack_cancel();
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);

    /* The read-back is from another frame's reception: too old. */
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    delay_us(50001);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    delay_us(49000);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_SENT);
    model_air(300);
    CHECK_EQ(chip.stx_count, 2);
    delay_us(10000);

    /* A frame of ours started by the task drops the prepared ACK. */
    uint8_t w[MAC_WAKE_LEN];
    wake_frame(w);
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    CHECK_EQ(cc110l_tx_start(w, sizeof w, 0), CC_TX_OK);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
    finish_frame();
    CHECK_EQ(chip.stx_count, 3);

    /* While a frame of the task is on the air the interrupt sends no ACK
     * over it (the chip cannot have received anything then). */
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    cc110l_ack_cancel();
    CHECK_EQ(cc110l_tx_start(w, sizeof w, 0), CC_TX_OK);
    CHECK((cc110l_tx_verify_channel)());
    /* A PSA build refuses it already (Toff, #81). */
    CHECK_EQ(cc110l_ack_prepare(ackf, up), RADIO_PSA ? CC_TX_TOFF : CC_TX_OK);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
    CHECK_EQ(chip.frames_cut, 0);
    finish_frame();
    CHECK_EQ(chip.stx_count, 4);

    /* While the interrupt's ACK is on the air the task cannot start a
     * frame over it. */
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_SENT);
    CHECK_EQ(cc110l_tx_start(w, sizeof w, 0), CC_TX_BUSY);
    CHECK_EQ(chip.frames_cut, 0);
    model_air(300);
    CHECK_EQ(chip.stx_count, 5);
    CHECK_MEM(chip.stx[4].air + 1, ackf, sizeof ackf);
    delay_us(10000);

    /* A status byte that wrongly reports a transmit state at the
     * interrupt's SIDLE: no ACK, nothing in the TX FIFO, and the chip is
     * receiving again with what it had received. */
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    unsigned fifo = chip.tx_fifo_writes;
    chip.rxn      = 3;
    /* At the SIDLE itself (a PSA build reads the RSSI first, #83). */
    chip.lie_sidle = true;
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
    CHECK_EQ(chip.st, M_RX);
    CHECK_EQ(chip.rxn, 3);
    CHECK_EQ(chip.tx_fifo_writes, fifo);
    CHECK_EQ(chip.stx_count, 5);
    CHECK(!cc110l_tx_expected());
    chip.rxn = 0;

    /* A reset by the driver, a re-configuration: the prepared ACK is gone. */
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    bring_up(TXGATE_TEST_CHANNEL);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
    CHECK_EQ(chip.stx_count, 5);
    check_clean();
}

/* --- The ACK interrupt fails part way ------------------------------------------------ */
/* The chip as the interrupt finds it: receiving, with the end of the Data
 * frame still in the RX FIFO. */
static void prepared_in_rx(const uint8_t *ackf, const uint8_t *up) {
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    CHECK_EQ(chip.st, M_RX);
    chip.rxn = 5;
}

static void test_ack_failures(void) {
    uint8_t ackf[MAC_ACK_LEN], up[MAC_FRAME_MAX];
    CHECK(data_frame(up, own, device, 10) > 0);
    CHECK(mac_ack_for_data(ackf, up, own, 0));
    model_init();
    bring_up(TXGATE_TEST_CHANNEL);
    /* A PSA build listens first (#83): the chip selects of that listen,
     * the same every time in this model, come before the accesses that the
     * failures below are injected into. */
    unsigned pre = 0;
#if RADIO_PSA
    prepared_in_rx(ackf, up);
    unsigned s0 = chip.selects;
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_SENT);
    pre = chip.selects - s0 - 2u; /* less the two accesses of the ACK */
    CHECK(pre > 30u);
    model_air(300);
    chip.stx_count = 0;
    chip.rxn       = 0;
#endif

    /* The chip not ready for the first access: nothing reaches it. */
    prepared_in_rx(ackf, up);
    unsigned writes = chip.tx_fifo_writes;
    chip.so_skip    = pre;
    chip.so_high    = 1;
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
    CHECK_EQ(chip.st, M_RX);
    CHECK_EQ(chip.rxn, 5);
    CHECK_EQ(chip.tx_fifo_writes, writes);

    /* Not ready for the STX access: the interrupt puts the chip back in RX
     * itself, the ACK out of the TX FIFO, the frame still in the RX FIFO. */
    prepared_in_rx(ackf, up);
    chip.so_skip = pre + 1u;
    chip.so_high = 1;
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_FAILED);
    CHECK_EQ(chip.st, M_RX);
    CHECK_EQ(chip.txn, 0);
    CHECK_EQ(chip.rxn, 5);
    CHECK(!cc110l_tx_expected());

    /* The bus refused for the STX access: the same. */
    prepared_in_rx(ackf, up);
    chip.isr_skip   = pre + 1u;
    chip.isr_refuse = 1;
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_FAILED);
    CHECK_EQ(chip.st, M_RX);
    CHECK_EQ(chip.txn, 0);
    CHECK_EQ(chip.rxn, 5);

    /* Neither the STX access nor the one after it: the chip is IDLE with
     * the ACK in its TX FIFO, and the task is told to re-arm. What the task
     * then does (tx_abort, flush and re-arm) brings it back to RX empty. */
    prepared_in_rx(ackf, up);
    chip.so_skip = pre + 1u;
    chip.so_high = 2;
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_REARM);
    CHECK_EQ(chip.st, M_IDLE);
    CHECK_EQ(chip.txn, sizeof ackf + 1u);
    CHECK(!cc110l_tx_expected());
    cc110l_tx_abort();
    CHECK(cc110l_strobe(CC_SIDLE, NULL));
    CHECK(cc110l_strobe(CC_SFRX, NULL));
    CHECK(cc110l_strobe(CC_SRX, NULL));
    CHECK_EQ(chip.st, M_RX);
    CHECK_EQ(chip.txn, 0);
    CHECK_EQ(chip.rxn, 0);

    /* Bus refused twice in a row (STX and recovery): re-arm too. */
    prepared_in_rx(ackf, up);
    chip.isr_skip   = pre + 1u;
    chip.isr_refuse = 2;
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_REARM);
    CHECK_EQ(chip.st, M_IDLE);
    cc110l_tx_abort();
    CHECK(cc110l_strobe(CC_SFRX, NULL));
    CHECK(cc110l_strobe(CC_SRX, NULL));

    /* No STX in any of this, and the next ACK goes out whole. */
    CHECK_EQ(chip.stx_count, 0);
    chip.rxn = 0;
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_SENT);
    model_air(300);
    sent_is(0, ackf, sizeof ackf);
    check_clean();
}

/* --- Our own frame on the air, hours later -------------------------------------------- */
static void test_tx_expected_wrap(void) {
    uint8_t ackf[MAC_ACK_LEN], up[MAC_FRAME_MAX], v;
    CHECK(data_frame(up, own, device, 10) > 0);
    CHECK(mac_ack_for_data(ackf, up, own, 0));
    model_init();
    bring_up(TXGATE_TEST_CHANNEL);
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_SENT);
    model_air(300);
    CHECK(cc110l_tx_expected());

    /* Nobody looks for 40 minutes (a quiet network). The ACK is long over:
     * a TX state now is not ours and must be flagged. Until 2026-11-17 a
     * signed end-time compare read "still on the air" from 35.8 minutes. */
    for (unsigned m = 0; m < 40; m++) {
        delay_us(MIN_US);
    }
    (void)cc110l_take_tx_state_flag();
    chip.st = M_TX;
    CHECK(cc110l_read_status(CC_RXBYTES, &v));
    CHECK(cc110l_take_tx_state_flag());
    CHECK(!cc110l_tx_expected());
    chip.st = M_RX;

    /* While an ACK is prepared the task leaves tx_active alone: the
     * interrupt may start that ACK at any moment. The interrupt itself
     * clears it. */
    bring_up(TXGATE_TEST_CHANNEL);
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_SENT);
    model_air(300);
    /* (A PSA build lets Toff pass first; its ACK preparation itself retires
     * the frame that is over, with no ACK prepared yet.) */
    delay_us(RADIO_PSA ? PSA_TOFF_US + 20000u : 20000u);
    CHECK((cc110l_tx_verify_channel)());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    CHECK(!cc110l_tx_expected());
    CHECK(tx_active || RADIO_PSA);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_SENT);
    CHECK(cc110l_tx_expected());
    model_air(300);
    delay_us(20000);
    CHECK(!cc110l_tx_expected());
    CHECK(!tx_active);
    check_clean();
}

/* --- A frame longer than the FIFO, underflow, abort --------------------------------- */
static void test_long_and_abort(void) {
    uint8_t f[MAC_FRAME_MAX];
    size_t  n = data_frame(f, device, own, MAC_DATA_MAX_DGRAM);
    CHECK_EQ(n, MAC_FRAME_MAX);

    model_init();
    bring_up(TXGATE_TEST_CHANNEL);
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
    CHECK_EQ(chip.txn, 64);
    size_t left = 0;
    CHECK(cc110l_tx_feed(&left)); /* FIFO full: nothing written, not an error */
    CHECK_EQ(left, n + 1u - 64u);
    for (unsigned guard = 0; left > 0 && guard < 100; guard++) {
        model_air(7);
        CHECK(cc110l_tx_feed(&left));
    }
    CHECK_EQ(left, 0);
    finish_frame();
    sent_is(0, f, n);

    /* The task comes too late: underflow. Only SFTX leaves that state, and
     * an SIDLE before it would have it dropped. */
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
    model_air(65);
    CHECK_EQ(chip.st, M_UNDERFLOW);
    CHECK(!cc110l_tx_feed(&left));
    cc110l_tx_abort();
    CHECK_EQ(chip.st, M_IDLE);
    CHECK_EQ(chip.txn, 0);
    CHECK(!cc110l_tx_expected());
    CHECK_EQ(chip.dropped, 0);
    CHECK(cc110l_strobe(CC_SRX, NULL));

    /* Abort in the middle of a frame: SIDLE, and SFTX only once the chip
     * is IDLE, a quarter bit later. */
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
    model_air(10);
    cc110l_tx_abort();
    CHECK_EQ(chip.st, M_IDLE);
    CHECK_EQ(chip.txn, 0);
    CHECK_EQ(chip.dropped, 0);
    CHECK_EQ(chip.frames_cut, 1);
    CHECK(cc110l_strobe(CC_SRX, NULL));

    /* The next frame is whole: nothing of the aborted one leads it. */
    uint8_t w[MAC_WAKE_LEN];
    wake_frame(w);
    CHECK_EQ(cc110l_tx_start(w, sizeof w, 0), CC_TX_OK);
    finish_frame();
    CHECK_EQ(chip.stx_count, 4);
    CHECK_EQ(chip.stx[3].air_n, sizeof w + 1u);
    CHECK_MEM(chip.stx[3].air + 1, w, sizeof w);

    /* An underflow nobody dealt with, found by the next frame long after
     * the margin of the first: that frame is not loaded on top of the
     * rest (its SFTX would be dropped). After the abort the chip is clean. */
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
    model_air(65);
    CHECK_EQ(chip.st, M_UNDERFLOW);
    delay_us(100000);
    CHECK(!cc110l_tx_expected());
    unsigned writes = chip.tx_fifo_writes;
    CHECK_EQ(cc110l_tx_start(w, sizeof w, 0), CC_TX_STATE);
    CHECK_EQ(chip.tx_fifo_writes, writes);
    CHECK_EQ(chip.stx_count, 5);
    size_t none = 99;
    CHECK(cc110l_tx_feed(&none)); /* and nothing is left to feed */
    CHECK_EQ(none, 0);
    cc110l_tx_abort();
    CHECK_EQ(chip.st, M_IDLE);
    CHECK_EQ(chip.txn, 0);
    CHECK(cc110l_strobe(CC_SRX, NULL));
    (void)cc110l_take_tx_state_flag();
    CHECK_EQ(cc110l_tx_start(w, sizeof w, 0), CC_TX_OK);
    finish_frame();
    CHECK_EQ(chip.stx[5].air_n, sizeof w + 1u);
    CHECK_MEM(chip.stx[5].air + 1, w, sizeof w);
    check_clean();
}

/* --- The guard below the transmit functions ----------------------------------------- */
static void test_guard(void) {
    volatile bool p = false;
    uint8_t       v;

    model_init();
    bring_up(TXGATE_TEST_CHANNEL);
    /* No transmit strobe from outside the transmit functions, switch on or
     * off: the permit is closed between them. */
    PANICS(cc110l_strobe(CC_STX, NULL), p);
    CHECK(p);
    PANICS(cc110l_strobe(CC_SFTX, NULL), p);
    CHECK(p);
    PANICS(cc110l_strobe(CC_SFSTXON, NULL), p);
    CHECK(p);
    PANICS(cc110l_strobe(CC_SXOFF, NULL), p);
    CHECK(p);
    PANICS(cc110l_strobe(CC_SPWD, NULL), p);
    CHECK(p);
    /* STX as a status read is not a strobe: MARCSTATE has the same address. */
    PANICS(cc110l_read_status(CC_MARCSTATE, &v), p);
    CHECK(!p);
    /* MCSM1 values that enter TX or FSTXON by themselves. */
    PANICS(cc110l_write_reg(CC_MCSM1, 0x3B), p); /* RXOFF_MODE = TX */
    CHECK(p);
    PANICS(cc110l_write_reg(CC_MCSM1, 0x37), p); /* RXOFF_MODE = FSTXON */
    CHECK(p);
    PANICS(cc110l_write_reg(CC_MCSM1, 0x3E), p); /* TXOFF_MODE = stay in TX */
    CHECK(p);
    PANICS(cc110l_write_reg(CC_MCSM1, 0x3D), p); /* TXOFF_MODE = FSTXON */
    CHECK(p);
    PANICS(cc110l_write_reg(CC_PKTCTRL0, 0x35), p); /* random TX mode */
    CHECK(p);
    PANICS(cc110l_write_reg(CC_PKTCTRL0, 0x06), p); /* infinite length */
    CHECK(p);
    PANICS(cc110l_write_reg(CC_PKTCTRL0, 0x04), p); /* fixed length */
    CHECK(p);
    PANICS(cc110l_write_reg(CC_PKTCTRL0, 0x07), p); /* reserved length mode */
    CHECK(p);
    PANICS(cc110l_write_reg(CC_PKTCTRL0, 0x45), p); /* reset value: variable length */
    CHECK(!p);
    PANICS(cc110l_write_reg(CC_PKTCTRL0, 0x05), p); /* the table's value */
    CHECK(!p);
    bring_up(TXGATE_TEST_CHANNEL); /* those writes cleared the PLL lock */
    PANICS(cc110l_write_reg(0x3E, 0xC0), p); /* PATABLE */
    CHECK(p);
    PANICS(cc110l_write_burst(0x2E, table, 2), p); /* runs past 0x2E */
    CHECK(p);
    CHECK_EQ(chip.stx_count, 0);
    CHECK_EQ(chip.tx_fifo_writes, 0);

    /* A TX state the chip reports is flagged unless a frame of ours is on
     * the air. */
    (void)cc110l_take_tx_state_flag();
    chip.st = M_TX;
    CHECK(cc110l_read_status(CC_RXBYTES, &v));
    CHECK(cc110l_take_tx_state_flag());
    CHECK(!cc110l_take_tx_state_flag());
    chip.st = M_RX;
    uint8_t w[MAC_WAKE_LEN];
    wake_frame(w);
    CHECK_EQ(cc110l_tx_start(w, sizeof w, 0), CC_TX_OK);
    CHECK(cc110l_read_status(CC_RXBYTES, &v));
    CHECK(!cc110l_take_tx_state_flag());
    finish_frame();
    check_clean();
}

/* --- Calibration and PLL lock (#11) ---------------------------------------------- */
static void table_rx_uncalibrated(void) {
    CHECK(cc110l_reset());
    CHECK(cc110l_write_burst(0x00, table, sizeof table));
    CHECK(cc110l_set_pa(RADIO_PA_LEVEL));
    CHECK(cc110l_strobe(CC_SRX, NULL));
}

/* Nothing goes out, by either path, and the chip is not touched. */
static void refused_no_lock(const uint8_t *f, size_t n, const uint8_t *ackf, const uint8_t *up) {
    unsigned stx = chip.stx_count, writes = chip.tx_fifo_writes;
    CHECK(!cc110l_cal_ok());
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_NO_LOCK);
    (void)cc110l_tx_verify_channel(); /* the ACK's read-back, where the chip allows it */
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_NO_LOCK);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
    CHECK_EQ(chip.stx_count, stx);
    CHECK_EQ(chip.tx_fifo_writes, writes);
}

static void test_calibration(void) {
    uint8_t  f[MAC_FRAME_MAX], ackf[MAC_ACK_LEN], up[MAC_FRAME_MAX], fs[3];
    unsigned tries = 0;
    size_t   n     = wake_frame(f);
    CHECK(data_frame(up, own, device, 10) > 0);
    CHECK(mac_ack_for_data(ackf, up, own, 0));

    /* Table and RX without a calibration: nothing goes out. */
    model_init();
    make_table(TXGATE_TEST_CHANNEL);
    table_rx_uncalibrated();
    refused_no_lock(f, n, ackf, up);

    /* SCAL needs IDLE: from RX the driver does not strobe it at all. */
    CHECK_EQ(cc110l_calibrate(fs, &tries), CC_CAL_ERROR);
    CHECK_EQ(chip.scal_count, 0);
    refused_no_lock(f, n, ackf, up);

    /* Two calibrations without lock, the third locks. */
    CHECK(cc110l_strobe(CC_SIDLE, NULL));
    chip.cal_fail_left = 2;
    CHECK_EQ(cc110l_calibrate(fs, &tries), CC_CAL_LOCKED);
    CHECK_EQ(tries, 3);
    CHECK_EQ(chip.scal_count, 3);
    CHECK(fs[2] != 0x3F);
    CHECK(cc110l_cal_ok());
    CHECK(cc110l_strobe(CC_SRX, NULL));
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
    finish_frame();
    CHECK_EQ(chip.stx_count, 1);

    /* Three without lock: refused, and latched for this bring-up. */
    table_rx_uncalibrated();
    CHECK(cc110l_strobe(CC_SIDLE, NULL));
    chip.cal_fail_left = 3;
    chip.scal_count    = 0;
    CHECK_EQ(cc110l_calibrate(fs, &tries), CC_CAL_NO_LOCK);
    CHECK_EQ(tries, 3);
    CHECK_EQ(chip.scal_count, 3);
    CHECK_EQ(fs[2], 0x3F);
    CHECK(cc110l_strobe(CC_SRX, NULL));
    refused_no_lock(f, n, ackf, up);
    /* A later calibration that locks does not lift the latch... */
    CHECK(cc110l_strobe(CC_SIDLE, NULL));
    CHECK_EQ(cc110l_calibrate(fs, &tries), CC_CAL_LOCKED);
    CHECK(cc110l_strobe(CC_SRX, NULL));
    refused_no_lock(f, n, ackf, up);
    /* ...the next bring-up does. */
    bring_up(TXGATE_TEST_CHANNEL);
    CHECK(cc110l_cal_ok());
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
    finish_frame();
    CHECK_EQ(chip.stx_count, 2);

    /* Any SCAL strobe outside cc110l_calibrate() clears the lock. */
    CHECK(cc110l_strobe(CC_SIDLE, NULL));
    CHECK(cc110l_strobe(CC_SCAL, NULL));
    CHECK(cc110l_strobe(CC_SRX, NULL));
    refused_no_lock(f, n, ackf, up);

    /* So does any configuration write: a new frequency needs a new
     * calibration (cc110l.txt:2741-2742). */
    bring_up(TXGATE_TEST_CHANNEL);
    CHECK(cc110l_write_reg(CC_FSCTRL0, 0));
    refused_no_lock(f, n, ackf, up);

    /* A lock that goes away between prepare and interrupt: no ACK. */
    bring_up(TXGATE_TEST_CHANNEL);
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    cc110l_cal_expire();
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
    CHECK_EQ(chip.stx_count, 2);

    /* Too old: refused once CC_CAL_MAX_AGE_US has passed. */
    bring_up(TXGATE_TEST_CHANNEL);
    delay_us(CC_CAL_MAX_AGE_US - 1000u);
    CHECK(cc110l_cal_ok());
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
    finish_frame();
    delay_us(2000u);
    refused_no_lock(f, n, ackf, up);
    CHECK_EQ(chip.stx_count, 3);

    /* The carrier registers changed behind the driver: the calibration
     * fails, and nothing goes out. */
    bring_up(TXGATE_TEST_CHANNEL);
    CHECK(cc110l_strobe(CC_SIDLE, NULL));
    chip.reg[CC_CHANNR] = OTHER_CH;
    CHECK_EQ(cc110l_calibrate(fs, &tries), CC_CAL_ERROR);
    CHECK(cc110l_strobe(CC_SRX, NULL));
    refused_no_lock(f, n, ackf, up);
    CHECK_EQ(chip.stx_count, 3);
    check_clean();
}

/* --- Output power ---------------------------------------------------------------------- */
/* The settings the datasheet documents at or below the reset level 0xC6
 * (cc110l.txt Tables 5-14 to 5-17), at 0 dBm and less, and 0xC6 itself. */
static bool documented_low(unsigned v) {
    static const uint8_t ok[] = {0xC6, 0x50, 0x37, 0x26, 0x27, 0x1D, 0x1E, 0x17, 0x0F, 0x03};
    for (unsigned i = 0; i < sizeof ok; i++) {
        if (ok[i] == v) {
            return true;
        }
    }
    return false;
}

static void test_power(void) {
    uint8_t       f[MAC_FRAME_MAX], ackf[MAC_ACK_LEN], up[MAC_FRAME_MAX];
    size_t        n = wake_frame(f);
    volatile bool p = false;
    CHECK(data_frame(up, own, device, 10) > 0);
    CHECK(mac_ack_for_data(ackf, up, own, 0));

    model_init();
    bring_up(TXGATE_TEST_CHANNEL);
    CHECK_EQ(chip.patable, RADIO_PA_LEVEL);
    CHECK(documented_low(RADIO_PA_LEVEL));

    /* Every byte value: only the documented low settings reach the chip.
     * Above all the ones numerically below 0xC6 but louder (0xC0 +12 dBm,
     * 0xC2/0xC3/0xC5 +10 dBm), everything above 0xC6, and 0x61-0x6F,
     * which the datasheet does not allow. */
    unsigned accepted = 0;
    for (unsigned v = 0; v < 256; v++) {
        unsigned writes = chip.pa_writes, bytes = chip.spi_bytes;
        bool     ok     = cc110l_set_pa((uint8_t)v);
        CHECK_EQ(ok, documented_low(v));
        if (ok) {
            accepted++;
            CHECK_EQ(chip.patable, v);
            CHECK_EQ(chip.pa_writes, writes + 1u);
        } else {
            CHECK_EQ(chip.pa_writes, writes);
            CHECK_EQ(chip.spi_bytes, bytes);
            /* A refused value also withdraws the old one: nothing is sent
             * until a good value has been written. */
            CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_NO_PA);
            CHECK(!cc110l_tx_verify_channel());
            CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_NO_PA);
        }
    }
    CHECK_EQ(accepted, 10);
    static const uint8_t louder[] = {0xC0, 0xC2, 0xC3, 0xC5, 0xC7, 0xCB, 0xCD, 0xFF, 0x61, 0x6F};
    for (unsigned i = 0; i < sizeof louder; i++) {
        CHECK(!cc110l_set_pa(louder[i]));
    }
    CHECK(chip.patable != 0xC0);
    CHECK_EQ(chip.stx_count, 0);

    /* No PATABLE write outside cc110l_set_pa(), and never PATABLE[1]
     * (burst), whatever the switch; PA_POWER must select PATABLE[0]. */
    PANICS((void)begin(PATABLE, NULL), p);
    CHECK(p);
    PANICS((void)begin(PATABLE | HDR_BURST, NULL), p);
    CHECK(p);
    PANICS((void)begin(PATABLE | HDR_BURST | HDR_READ, NULL), p);
    CHECK(p);
    PANICS(cc110l_write_reg(CC_FREND0, 0x11), p);
    CHECK(p);
    PANICS(cc110l_write_reg(CC_FREND0, 0x10), p);
    CHECK(!p);

    /* After a reset of the chip by the driver PATABLE is 0xC6 again, and
     * nothing is sent until the bring-up has set it. */
    bring_up(TXGATE_TEST_CHANNEL);
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
    finish_frame();
    CHECK(cc110l_reset());
    CHECK_EQ(chip.patable, 0xC6);
    CHECK(cc110l_write_burst(0x00, table, sizeof table));
    uint8_t  fs[3];
    unsigned tries;
    CHECK_EQ(cc110l_calibrate(fs, &tries), CC_CAL_LOCKED);
    CHECK(cc110l_strobe(CC_SRX, NULL));
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_NO_PA);

    /* PATABLE changed behind the driver: the next frame and the next ACK
     * are refused, and stay refused until it is set again. */
    bring_up(TXGATE_TEST_CHANNEL);
    chip.patable = 0xC0;
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_REFUSED);
    CHECK(!cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_NO_PA);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
    chip.patable = RADIO_PA_LEVEL;
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_NO_PA);
    CHECK(cc110l_set_pa(RADIO_PA_LEVEL));
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_OK);
    finish_frame();
    CHECK_EQ(chip.stx_count, 2);
    check_clean();
}

/* --- Airtime budget (duty cycle) ----------------------------------------------------- */

/* Re-calibrate as the radio task does every 5 minutes, and let time pass. */
static void wait_minutes(unsigned minutes) {
    for (unsigned m = 0; m < minutes; m++) {
        delay_us(MIN_US);
        if (m % 5u == 4u) {
            bring_up(TXGATE_TEST_CHANNEL);
        }
    }
    bring_up(TXGATE_TEST_CHANNEL);
}

static void test_duty(void) {
    uint8_t f[MAC_FRAME_MAX], ackf[MAC_ACK_LEN], up[MAC_FRAME_MAX];
    size_t  n = wake_frame(f);
    CHECK(data_frame(up, own, device, 10) > 0);
    CHECK(mac_ack_for_data(ackf, up, own, 0));

    /* The airtime of earlier tests leaves the window first. */
    model_init();
    wait_minutes(62);
    CHECK_EQ(cc110l_airtime_used_us(), 0);

    /* Wake-up frames back to back, as a train sends them, until the budget
     * is spent: exactly as many as fit in 30 s. */
    unsigned frames = 0;
    bool     fresh  = true; /* PSA: the next frame starts a transmission */
    for (;;) {
        if (chip.stx_count >= MODEL_MAX_STX) {
            check_chip();
            chip.stx_count = 0; /* the model logs 64 at a time */
        }
        enum cc110l_tx_result r = (cc110l_tx_start)(f, n, 0);
        if (RADIO_PSA && (r == CC_TX_TON || (r == CC_TX_DUTY && !fresh))) {
            /* 1 s of train (#82), or a continued frame's gap and setup do
             * not fit: the next frame after Toff, at a frame's charge. */
            delay_us(PSA_TOFF_US + 1000u);
            fresh = true;
            continue;
        }
        if (r != CC_TX_OK) {
            CHECK_EQ(r, CC_TX_DUTY);
            break;
        }
        fresh = false;
        finish_frame();
        frames++;
        CHECK(frames < 100000u);
        if (RADIO_PSA) {
            delay_us(3700u); /* a train's pace: the next frame continues it */
        }
    }
#if RADIO_PSA
    /* Charged by span (#80): each frame of a train after its first also
     * pays its gap and PSA_SETUP_US, so fewer fit than at a frame's
     * charge. */
    printf("test_cc110l duty (PSA): %u wake-up frames in %lu us\n",
           frames,
           (unsigned long)cc110l_airtime_used_us());
    CHECK(frames < AIRTIME_BUDGET_US / AIRTIME_FRAME_US(MAC_WAKE_LEN));
    CHECK(frames > AIRTIME_BUDGET_US / (AIRTIME_FRAME_US(MAC_WAKE_LEN) + PSA_SETUP_US + 400u));
    CHECK(cc110l_airtime_used_us() <= AIRTIME_BUDGET_US);
    CHECK(cc110l_airtime_used_us() + AIRTIME_FRAME_US(MAC_WAKE_LEN) > AIRTIME_BUDGET_US);
    delay_us(PSA_TOFF_US);
#else
    CHECK_EQ(frames, AIRTIME_BUDGET_US / AIRTIME_FRAME_US(MAC_WAKE_LEN));
    CHECK(cc110l_airtime_used_us() <= AIRTIME_BUDGET_US);
    CHECK(cc110l_airtime_used_us() + AIRTIME_FRAME_US(MAC_WAKE_LEN) > AIRTIME_BUDGET_US);
#endif

    /* Refused without touching the chip, by both paths. */
    unsigned stx = chip.stx_count, writes = chip.tx_fifo_writes, bytes = chip.spi_bytes;
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_DUTY);
    CHECK(cc110l_tx_verify_channel());
    bytes = chip.spi_bytes;
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_DUTY);
    CHECK_EQ(chip.spi_bytes, bytes);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
    CHECK_EQ(chip.stx_count, stx);
    CHECK_EQ(chip.tx_fifo_writes, writes);
    CHECK_EQ(chip.st, M_RX);

    /* A reset and new bring-up of the chip do not give the budget back. */
    bring_up(TXGATE_TEST_CHANNEL);
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_DUTY);

    /* Still refused 59 minutes later; after 61, the hour's frames have left
     * the window. */
    wait_minutes(59);
    CHECK_EQ(cc110l_tx_start(f, n, 0), CC_TX_DUTY);
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_DUTY);
    wait_minutes(2);
    CHECK_EQ(cc110l_airtime_used_us(), 0);
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_SENT);
    model_air(300);
    CHECK_EQ(cc110l_airtime_used_us(), AIRTIME_FRAME_US(MAC_ACK_LEN));
    delay_us(10000);

    /* A prepared ACK that is never sent stays charged (conservative). */
    CHECK(cc110l_tx_verify_channel());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    cc110l_ack_cancel();
    CHECK_EQ(cc110l_airtime_used_us(), 2u * AIRTIME_FRAME_US(MAC_ACK_LEN));

    /* A frame refused by the gate costs nothing. */
    uint8_t bad[MAC_FRAME_MAX];
    size_t  bn = data_frame(bad, device, another, 20);
    CHECK_EQ(cc110l_tx_start(bad, bn, 0), CC_TX_REFUSED);
    CHECK_EQ(cc110l_airtime_used_us(), 2u * AIRTIME_FRAME_US(MAC_ACK_LEN));
    check_clean();
}

/* --- Random use: whatever the caller does, the chip only sends on channel 16 -------- */
static uint32_t rnd_state = 0x1234567u;

static uint32_t rnd(void) {
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 17;
    rnd_state ^= rnd_state << 5;
    return rnd_state;
}

/* Time passes, and a frame on the air leaves the chip at 160 us per byte. */
static void pass_time(uint32_t us) {
    delay_us(us);
    model_air(us / 160u);
}

/* The chip holds the plan's carrier registers on the test channel, with an
 * offset trim the gate allows. */
static bool chip_on_test_channel(void) {
    int trim = (int8_t)chip.reg[CC_FSCTRL0];
    return chip.reg[CC_FREQ2] == 0x21 && chip.reg[CC_FREQ1] == 0x32 && chip.reg[CC_FREQ0] == 0x76
           && chip.reg[CC_CHANNR] == TXGATE_TEST_CHANNEL && chip.reg[CC_MDMCFG1] == 0x22
           && chip.reg[CC_MDMCFG0] == 0xF8 && trim <= TXGATE_MAX_TRIM && trim >= -TXGATE_MAX_TRIM;
}

/* Every STX of the random test with its time and airtime, for the duty
 * cycle check: the airtime keyed in any hour, by the chip's own STX log. */
#define EMIT_MAX 32768u
static struct {
    uint64_t t;
    uint32_t cost;
} emit[EMIT_MAX];
static unsigned emit_head, emit_n;
static uint64_t emit_sum, emit_max;

/* PSA builds (src/psa.h): every STX keeps the polite access rules, by the
 * driver's own stamp (tx_start_us, just before the STX) and the airtime
 * charge as each frame's end. A frame of the task less than
 * PSA_TDISREGARD_US after a frame of the task continues its transmission,
 * which stays within PSA_TON_US. An Enhanced ACK less than PSA_TOFF_US
 * after our last end must continue a dialogue (owner decision 2026-12-16):
 * our last transmission was to the device it answers, and from the
 * dialogue's start to the ACK's end at most PSA_TON_DLG_US. Anything else
 * starts PSA_TOFF_US or more after the last end. This model keeps its own
 * dialogue: a unicast Data frame of ours opens one with its destination
 * from its transmission's start; an ACK outside a dialogue opens one with
 * its destination from the start of the frame it answers (the test's
 * frame: at most its airtime before the prepare, while the driver takes a
 * 255-byte frame's, so this model's dialogue is the shorter one); anything
 * else belongs to none. */
static bool     psa_any, psa_prev_ack;
static uint32_t psa_prev_end, psa_trans_start;
static unsigned psa_cont, psa_new, psa_dlg;
static bool     psa_peer_ok;
static uint8_t  psa_peer[MAC_EUI_LEN];
static uint32_t psa_dlg_start;

/* f: the frame sent; for an ACK, prep_us: when it was prepared, and
 * answered_len: the length of the frame it answers. */
static void psa_rules(const uint8_t *f, size_t len, bool is_ack, uint32_t prep_us, size_t answered_len) {
    uint32_t start = tx_start_us, end = start + AIRTIME_FRAME_US(len);
    bool     in_dlg = false;
    if (psa_any) {
        /* Negative in this model, where a frame leaves the chip with no
         * time passing (model_air()): then a continuation as well. */
        int32_t gap = (int32_t)(start - psa_prev_end);
        if (!is_ack && gap < (int32_t)PSA_TDISREGARD_US) {
            CHECK(!psa_prev_ack);
            CHECK(end - psa_trans_start <= PSA_TON_US);
            psa_cont++;
        } else if (gap >= (int32_t)PSA_TOFF_US) {
            psa_trans_start = start;
            psa_new++;
        } else {
            /* Within Toff: only an ACK that continues a dialogue. */
            CHECK(is_ack);
            CHECK(psa_peer_ok && memcmp(psa_peer, f + 3, MAC_EUI_LEN) == 0);
            CHECK(end - psa_dlg_start <= PSA_TON_DLG_US);
            psa_trans_start = start;
            in_dlg          = true;
            psa_dlg++;
        }
    } else {
        psa_trans_start = start;
    }
    if (is_ack) {
        if (!in_dlg) {
            psa_dlg_start = prep_us - AIRTIME_FRAME_US(answered_len);
        }
        psa_peer_ok = true;
        memcpy(psa_peer, f + 3, MAC_EUI_LEN);
    } else {
        enum mac_class k = mac_classify(f, len);
        psa_peer_ok      = k == MAC_DATA || k == MAC_DATA_PENDING;
        if (psa_peer_ok) {
            memcpy(psa_peer, f + 3, MAC_EUI_LEN);
            psa_dlg_start = psa_trans_start;
        }
    }
    psa_any      = true;
    psa_prev_ack = is_ack;
    psa_prev_end = end;
}

static void emitted(const uint8_t *f, size_t len, bool is_ack, uint32_t prep_us, size_t answered_len) {
    if (RADIO_PSA) {
        psa_rules(f, len, is_ack, prep_us, answered_len);
    }
    while (emit_n && model_now_us - emit[emit_head].t >= 3600000000ull) {
        emit_sum -= emit[emit_head].cost;
        emit_head = (emit_head + 1u) % EMIT_MAX;
        emit_n--;
    }
    CHECK(emit_n < EMIT_MAX);
    unsigned i  = (emit_head + emit_n++) % EMIT_MAX;
    emit[i].t    = model_now_us;
    emit[i].cost = AIRTIME_FRAME_US(len);
    emit_sum += emit[i].cost;
    emit_max = emit_sum > emit_max ? emit_sum : emit_max;
    /* The budget, plus what an ACK charged at most 50 ms before its STX
     * can add at the edge of the hour; far below 1 % (36 s). */
    CHECK(emit_sum <= AIRTIME_BUDGET_US + 2u * AIRTIME_FRAME_US(MAC_FRAME_MAX));
    /* The regulatory cap: 1 % of the hour, 36 s; with polite spectrum
     * access 100 s (src/airtime.h). */
    CHECK(emit_sum <= (RADIO_PSA ? 100000000u : 36000000u));
}

/* A whole wake-up train, up to 250 frames back to back (about 1 s on the
 * air), until the driver refuses one. Returns 1 if that was for airtime. */
static unsigned train_burst(void) {
    uint8_t w[MAC_WAKE_LEN];
    wake_frame(w);
    for (unsigned i = 0; i < 250; i++) {
        if (chip.stx_count >= MODEL_MAX_STX) {
            check_chip();
            chip.stx_count = 0;
        }
        bool                  on_plan = chip_on_test_channel();
        bool                  busy    = cc110l_tx_expected();
        enum cc110l_tx_result r       = (cc110l_tx_start)(w, sizeof w, 0);
        if (r != CC_TX_OK) {
            return r == CC_TX_DUTY;
        }
        CHECK(on_plan && !busy);
        emitted(w, sizeof w, false, 0, 0);
        model_air(300);
        if (chip.st != M_RX) {
            return 0;
        }
        cc110l_tx_done();
    }
    return 0;
}

static void test_random(void) {
    uint8_t f[MAC_FRAME_MAX], ackf[MAC_ACK_LEN], up[MAC_FRAME_MAX];
    model_init();
    bring_up(TXGATE_TEST_CHANNEL);
    unsigned sent = 0, refused = 0, duty = 0;
    for (unsigned step = 0; step < 200000; step++) {
        if (rnd() % 64u == 0) {
            duty += train_burst();
        }
        if (chip.stx_count >= MODEL_MAX_STX) {
            check_chip();
            chip.stx_count = 0;
        }
        unsigned before  = chip.stx_count;
        bool     started = false, legit = false;
        switch (rnd() % 12u) {
            case 0: /* a new table: mostly on the plan, any channel */
                make_table(rnd() % 4u ? TXGATE_TEST_CHANNEL : rnd() % 64u);
                if (rnd() % 8u == 0) {
                    table[CC_FREQ2 + rnd() % 3u] = (uint8_t)rnd();
                }
                if (rnd() % 8u == 0) {
                    table[CC_FSCTRL0] = (uint8_t)rnd();
                }
                bring_up_table();
                break;
            case 1: /* the chip changes behind the driver */
                if (rnd() % 2u) {
                    model_chip_reset();
                } else {
                    chip.reg[CC_CHANNR + rnd() % 6u] ^= (uint8_t)(1u << rnd() % 8u);
                }
                break;
            case 2:
            case 3:
            case 4: { /* a frame from the task */
                size_t   n;
                unsigned kind = rnd() % 4u;
                if (kind == 0) {
                    n     = wake_frame(f);
                    legit = true;
                } else if (kind == 1) {
                    n     = data_frame(f, device, own, 1u + rnd() % MAC_DATA_MAX_DGRAM);
                    legit = true;
                } else if (kind == 2) {
                    n = data_frame(f, device, another, 1u + rnd() % MAC_DATA_MAX_DGRAM);
                } else {
                    n = 2u + rnd() % (MAC_FRAME_MAX - 1u);
                    for (size_t i = 0; i < n; i++) {
                        f[i] = (uint8_t)rnd();
                    }
                    /* Random bytes that happen to be a frame the gate lets
                     * through are not this test's subject. */
                    struct txgate_radio r = shadow_radio();
                    legit = txgate_check_frame(&r, own, MAC_PAN_TADO, f, n, NULL, 0) == TXGATE_OK;
                }
                bool                  on_plan = chip_on_test_channel();
                bool                  busy    = cc110l_tx_expected();
                enum cc110l_tx_result r       = (cc110l_tx_start)(f, n, 0);
                started                       = r == CC_TX_OK;
                CHECK(!started || (legit && on_plan && !busy));
                duty += r == CC_TX_DUTY;
                if (started) {
                    emitted(f, n, false, 0, 0);
                }
                break;
            }
            case 5:
            case 6: { /* an Enhanced ACK: verify, prepare, and the interrupt */
                /* From the device, or (PSA dialogues) from another device. */
                bool           to_us = rnd() % 2u;
                const uint8_t *from  = rnd() % 4u ? device : another;
                size_t         un    = data_frame(up, to_us ? own : another, from, 5);
                CHECK(un > 0);
                mac_build_enh_ack(ackf, up[2], from, to_us || rnd() % 2u ? own : another, 0);
                bool     verify   = rnd() % 4u != 0 && (cc110l_tx_verify_channel)();
                bool     on_plan  = chip_on_test_channel();
                uint32_t prep_us  = timebase_us();
                bool     prepared = cc110l_ack_prepare(ackf, up) == CC_TX_OK;
                CHECK(!prepared || (to_us && verify && on_plan));
                if (rnd() % 4u == 0) {
                    pass_time(rnd() % 100000u);
                }
                started = cc110l_ack_fire_from_isr() == CC_ACK_SENT;
                CHECK(!started || prepared);
                if (started) {
                    emitted(ackf, MAC_ACK_LEN, true, prep_us, un);
                }
                break;
            }
            case 7: /* the interrupt with nothing new prepared */
                CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE);
                break;
            case 8:
                model_air(rnd() % 200u);
                break;
            case 9:
                if (chip.st != M_TX) {
                    cc110l_tx_done();
                }
                break;
            case 10:
                pass_time(rnd() % 30000u);
                if (rnd() % 1024u == 0) {
                    pass_time(20u * MIN_US); /* a quiet spell: the window rolls on */
                }
                break;
            default: {
                size_t left;
                if (!cc110l_tx_feed(&left) || rnd() % 16u == 0) {
                    cc110l_tx_abort();
                    (void)cc110l_strobe(CC_SRX, NULL);
                }
                break;
            }
        }
        CHECK_EQ(chip.stx_count, before + (started ? 1u : 0u));
        if (started) {
            /* The STX of this step, by the chip's registers at that moment. */
            const struct model_stx *x = &chip.stx[chip.stx_count - 1u];
            CHECK(dist(x->carrier_hz, TEST_HZ) <= 51000);
            CHECK(dist(x->carrier_hz, CH26_HZ) >= PROT_DIST);
            sent++;
        } else {
            refused++;
        }
        CHECK_EQ(chip.forbidden, 0);
        CHECK_EQ(chip.misuse, 0);
    }
    check_chip();
    CHECK(sent > 1000);
    CHECK(refused > 1000);
#if RADIO_PSA
    /* Toff keeps most frames out; the rules held for every one that went,
     * within trains and between transmissions. */
    CHECK(psa_cont > 1000 && psa_new > 100 && psa_dlg > 100);
    printf("test_cc110l random (PSA): %u frames continued a transmission, %u started one, %u "
           "ACKs continued a dialogue\n",
           psa_cont,
           psa_new,
           psa_dlg);
#else
    CHECK(duty > 1000);                       /* the budget ran out, more than once */
    CHECK(emit_max > AIRTIME_BUDGET_US - 1000000u); /* and was used up to its end */
#endif
    printf("test_cc110l random: %u sent, %u refused (%u for airtime), max %llu us keyed in an "
           "hour\n",
           sent,
           refused,
           duty,
           (unsigned long long)emit_max);
}


/* --- Polite access (stage S4, #78-#83; src/psa.h) -------------------------------- */
#define RSSI_RAW(dbm) ((uint8_t)(int8_t)(((dbm) + 74) * 2))

/* Until Toff has passed since our last transmission's charged end. */
static void toff_pass(void) {
    delay_us(cc110l_toff_left_us() + 1u);
}

/* The channel for the ACK's listen: quiet, except busy_from..busy_to
 * (model time); slow: the first read at or after slow_at takes 400 us. */
static uint64_t ch_busy_from, ch_busy_to, ch_slow_at;
static uint8_t  channel_at(uint64_t t) {
    if (ch_slow_at && t >= ch_slow_at) {
        ch_slow_at = 0;
        model_now_us += 400u;
    }
    return t >= ch_busy_from && t < ch_busy_to ? RSSI_RAW(-60) : RSSI_RAW(-100);
}

/* The first frame after a listen (cc110l_tx_start_cca(), #78, G9): its
 * RSSI sample comes after the gate and before the charge, the last one
 * shortly before the STX; a busy channel refuses it with nothing touched
 * or charged. Both modes. */
static void test_final_cca(void) {
    uint8_t w[MAC_WAKE_LEN], bad[MAC_FRAME_MAX];
    wake_frame(w);
    size_t bn = data_frame(bad, device, another, 20);
    model_init();
    wait_minutes(62);
    CHECK_EQ(cc110l_airtime_used_us(), 0);

    unsigned r0 = chip.rssi_reads;
    CHECK_EQ((cc110l_tx_start_cca)(w, sizeof w, 0), CC_TX_OK);
    CHECK_EQ(chip.rssi_reads, r0 + 2u); /* one stable read: two equal */
    CHECK_EQ(chip.stx_count, 1);
    CHECK(chip.stx[0].at_us - chip.rssi_last_us <= 100u);
    finish_frame();
    CHECK_EQ(cc110l_airtime_used_us(), AIRTIME_FRAME_US(MAC_WAKE_LEN));
    toff_pass();

    /* At the threshold: busy, nothing touched, nothing charged. */
    chip.rssi           = RSSI_RAW(PSA_CCA_BUSY_DBM);
    unsigned writes     = chip.tx_fifo_writes;
    uint32_t used       = cc110l_airtime_used_us();
    CHECK_EQ((cc110l_tx_start_cca)(w, sizeof w, 0), CC_TX_CCA);
    CHECK_EQ(chip.stx_count, 1);
    CHECK_EQ(chip.tx_fifo_writes, writes);
    CHECK_EQ(chip.st, M_RX);
    CHECK_EQ(cc110l_airtime_used_us(), used);
    /* Half a dB below: clear. */
    chip.rssi = RSSI_RAW(PSA_CCA_BUSY_DBM) - 1u;
    CHECK_EQ((cc110l_tx_start_cca)(w, sizeof w, 0), CC_TX_OK);
    finish_frame();
    toff_pass();
    /* A frame the gate refuses reads no RSSI; plain frames read none. */
    r0 = chip.rssi_reads;
    CHECK_EQ((cc110l_tx_start_cca)(bad, bn, 0), CC_TX_REFUSED);
    CHECK_EQ((cc110l_tx_start)(w, sizeof w, 0), CC_TX_OK);
    CHECK_EQ(chip.rssi_reads, r0);
    finish_frame();
    check_clean();
}

/* Transmissions and gaps (#80-#82): frames of the task less than
 * PSA_TDISREGARD_US apart are one transmission, charged by span in PSA
 * mode and kept within PSA_TON_US; a new one, an Enhanced ACK included,
 * waits PSA_TOFF_US in PSA mode and is only counted in 1 % mode. */
static void test_psa_rules(void) {
    uint8_t w[MAC_WAKE_LEN], ackf[MAC_ACK_LEN], up[MAC_FRAME_MAX];
    wake_frame(w);
    CHECK(data_frame(up, own, device, 10) > 0);
    CHECK(mac_ack_for_data(ackf, up, own, 0));
    model_init();
    wait_minutes(62);
    (void)cc110l_toff_left_us();
    CHECK_EQ(cc110l_toff_left_us(), 0);

    /* A train: a frame every 4.05 ms (bench-radio.md:193). */
    uint32_t c0 = cc110l_close_starts();
    uint32_t u0 = cc110l_airtime_used_us();
    CHECK_EQ((cc110l_tx_start)(w, sizeof w, 0), CC_TX_OK);
    uint32_t first = tx_start_us;
    finish_frame();
    CHECK_EQ(cc110l_airtime_used_us() - u0, AIRTIME_FRAME_US(MAC_WAKE_LEN));
    unsigned train = 1;
    enum cc110l_tx_result r;
    for (;;) {
        if (chip.stx_count >= MODEL_MAX_STX) {
            check_chip();
            chip.stx_count = 0; /* the model logs 64 at a time */
        }
        delay_us((uint32_t)(first + 4050u * train - timebase_us()));
        uint32_t u = cc110l_airtime_used_us();
        r          = (cc110l_tx_start)(w, sizeof w, 0);
        if (r != CC_TX_OK) {
            break;
        }
        uint32_t charge = cc110l_airtime_used_us() - u;
        if (RADIO_PSA) {
            /* Its airtime, the gap since the last one's charged end (about
             * 4.05 - 3.80 ms) and PSA_SETUP_US. */
            CHECK(charge >= AIRTIME_FRAME_US(MAC_WAKE_LEN) + PSA_SETUP_US + 150u);
            CHECK(charge <= AIRTIME_FRAME_US(MAC_WAKE_LEN) + PSA_SETUP_US + 300u);
        } else {
            CHECK_EQ(charge, AIRTIME_FRAME_US(MAC_WAKE_LEN));
        }
        finish_frame();
        train++;
        CHECK(train < 400u);
        if (train >= 300u) {
            break;
        }
    }
    CHECK_EQ(cc110l_close_starts(), c0);
    if (RADIO_PSA) {
        /* Ton: the frame that would end past 1 s from the train's start. */
        CHECK_EQ(r, CC_TX_TON);
        CHECK((uint32_t)(timebase_us() - first) + AIRTIME_FRAME_US(MAC_WAKE_LEN) > PSA_TON_US);
        CHECK((uint32_t)(timebase_us() - first) < PSA_TON_US);
        CHECK_EQ(chip.st, M_RX);
        /* The train charged its span: from its first STX to its last end,
         * plus PSA_SETUP_US per frame after the first. */
        uint32_t span = (uint32_t)(tx_start_us - first) + AIRTIME_FRAME_US(MAC_WAKE_LEN);
        CHECK(cc110l_airtime_used_us() - u0 >= span);
        CHECK(cc110l_airtime_used_us() - u0 <= span + train * (PSA_SETUP_US + 10u));
    } else {
        CHECK_EQ(r, CC_TX_OK); /* 300 frames, about 1.2 s: no limit in 1 % mode */
    }

    /* 50 ms later: a new transmission within Toff. */
    delay_us(50000u);
    CHECK(cc110l_toff_left_us() > 40000u && cc110l_toff_left_us() <= PSA_TOFF_US);
    unsigned stx = chip.stx_count;
    r            = (cc110l_tx_start)(w, sizeof w, 0);
    if (RADIO_PSA) {
        CHECK_EQ(r, CC_TX_TOFF);
        CHECK_EQ(chip.stx_count, stx);
        CHECK_EQ(cc110l_close_starts(), c0);
    } else {
        CHECK_EQ(r, CC_TX_OK);
        CHECK_EQ(cc110l_close_starts(), c0 + 1u);
        finish_frame();
    }
    /* An ACK within Toff. */
    CHECK((cc110l_tx_verify_channel)());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), RADIO_PSA ? CC_TX_TOFF : CC_TX_OK);
    cc110l_ack_cancel();
    /* Once Toff has passed: both. */
    delay_us(cc110l_toff_left_us() + 1u);
    CHECK_EQ(cc110l_toff_left_us(), 0);
    CHECK((cc110l_tx_verify_channel)());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_SENT);
    model_air(300);
    /* A frame of the task right after our ACK, once the ACK is off the air
     * (its nominal time and 2 ms, 8.5 ms) but less than Tdisregard after
     * its charged end (6.5 ms): no continuation of it. */
    delay_us(9000u);
    r = (cc110l_tx_start)(w, sizeof w, 0);
    CHECK_EQ(r, RADIO_PSA ? CC_TX_TOFF : CC_TX_OK);
    if (r == CC_TX_OK) {
        finish_frame();
    }
    toff_pass();
    CHECK_EQ((cc110l_tx_start)(w, sizeof w, 0), CC_TX_OK);
    finish_frame();
    /* Retired once Toff has passed, and it stays so across the 32-bit
     * clock's wrap. */
    toff_pass();
    CHECK_EQ(cc110l_toff_left_us(), 0);
    CHECK(!sent_recent);
    for (unsigned m = 0; m < 36; m++) {
        delay_us(2u * MIN_US);
    }
    CHECK_EQ(cc110l_toff_left_us(), 0);
    check_clean();
}

/* Dialogues (src/psa.h PSA_TON_DLG_US, owner decision 2026-12-16): within
 * Toff a PSA build sends an Enhanced ACK only if it continues a dialogue
 * with the device it answers, up to 4 s from the dialogue's start; Toff
 * after the dialogue still holds back every other transmission. A 1 %
 * build sends every one of these ACKs (Toff is only counted there). */
#if RADIO_PSA
#define DLG_EXPECT(r_psa, why_psa)                                     \
    do {                                                               \
        CHECK((cc110l_tx_verify_channel)());                           \
        CHECK_EQ(cc110l_ack_prepare(ackf, up), (r_psa));               \
        CHECK_EQ(cc110l_ack_toff(), (why_psa));                        \
    } while (0)
#else
#define DLG_EXPECT(r_psa, why_psa)                                     \
    do {                                                               \
        CHECK((cc110l_tx_verify_channel)());                           \
        CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);              \
    } while (0)
#endif
/* The prepared ACK goes out (the interrupt, its listen in a PSA build). */
static void dlg_fire(void) {
    if (chip.stx_count >= MODEL_MAX_STX) {
        check_chip();
        chip.stx_count = 0; /* the model logs 64 at a time */
    }
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_SENT);
    model_air(300);
}

/* ACKs to the device every step_us from now until one is refused (PSA) or
 * 400 have gone (1 %); returns the time of the refused prepare, the end of
 * the last ACK sent in *last_end, and how many went in *sent. */
static uint32_t dlg_chain(const uint8_t *ackf,
                          const uint8_t *up,
                          uint32_t       step_us,
                          uint32_t      *last_end,
                          unsigned      *sent) {
    for (unsigned i = 0; i < 400u; i++) {
        *sent = i;
        delay_us(step_us);
        uint32_t              t = timebase_us();
        CHECK((cc110l_tx_verify_channel)());
        enum cc110l_tx_result r = cc110l_ack_prepare(ackf, up);
        if (r != CC_TX_OK) {
            CHECK(RADIO_PSA);
            CHECK_EQ(r, CC_TX_TOFF);
#if RADIO_PSA
            CHECK_EQ(cc110l_ack_toff(), CC_ACK_TOFF_LONG);
#endif
            return t;
        }
#if RADIO_PSA
        CHECK_EQ(cc110l_ack_toff(), CC_ACK_TOFF_DIALOGUE);
#endif
        dlg_fire();
        *last_end = tx_start_us + AIRTIME_FRAME_US(MAC_ACK_LEN);
    }
    CHECK(!RADIO_PSA);
    *sent = 400u;
    return timebase_us();
}

/* The same chain, n ACKs, then one more whose interrupt comes late_us after
 * its prepare; returns that ACK's end. */
static uint32_t dlg_chain_late(
    const uint8_t *ackf, const uint8_t *up, uint32_t step_us, unsigned n, uint32_t late_us) {
    for (unsigned i = 0; i <= n; i++) {
        delay_us(step_us);
        CHECK((cc110l_tx_verify_channel)());
        CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
        if (i == n) {
            delay_us(late_us);
        }
        dlg_fire();
    }
    return tx_start_us + AIRTIME_FRAME_US(MAC_ACK_LEN);
}

static void test_dialogue(void) {
    uint8_t w[MAC_WAKE_LEN], dn[MAC_FRAME_MAX], ra[MAC_FRAME_MAX];
    uint8_t ackf[MAC_ACK_LEN], up[MAC_FRAME_MAX], ack2[MAC_ACK_LEN], up2[MAC_FRAME_MAX];
    wake_frame(w);
    size_t dnn = data_frame(dn, device, own, 20); /* ours to the device */
    CHECK(dnn > 0);
    size_t ran = mac_build_broadcast(&key, ra, sizeof ra, false, 3, own, 1, w, sizeof w);
    CHECK(ran > 0);
    CHECK(data_frame(up, own, device, 10) > 0);   /* the device to us */
    CHECK(data_frame(up2, own, another, 10) > 0); /* another device to us */
    CHECK(mac_ack_for_data(ackf, up, own, 0));
    CHECK(mac_ack_for_data(ack2, up2, own, 0));
    model_init();
    wait_minutes(62);
    uint32_t last_end = 0;

    /* Our Data frame opens a dialogue; the device answers 30 ms after it:
     * its ACK goes within Toff. */
    CHECK_EQ((cc110l_tx_start)(dn, dnn, 0), CC_TX_OK);
    finish_frame();
    delay_us(30000u);
    DLG_EXPECT(CC_TX_OK, CC_ACK_TOFF_DIALOGUE);
    dlg_fire();
    /* Another device 30 ms later: not its dialogue, refused within Toff. */
    delay_us(30000u);
    CHECK((cc110l_tx_verify_channel)());
    CHECK_EQ(cc110l_ack_prepare(ack2, up2), RADIO_PSA ? CC_TX_TOFF : CC_TX_OK);
#if RADIO_PSA
    CHECK_EQ(cc110l_ack_toff(), CC_ACK_TOFF_OTHER);
#else
    dlg_fire();
#endif
    if (!RADIO_PSA) {
        toff_pass(); /* the 1 % build sent it: back to the device's dialogue */
        CHECK_EQ((cc110l_tx_start)(dn, dnn, 0), CC_TX_OK);
        finish_frame();
    }
    /* The device again 30 ms later: still its dialogue (our last
     * transmission is the ACK to it). */
    delay_us(30000u);
    DLG_EXPECT(CC_TX_OK, CC_ACK_TOFF_DIALOGUE);
    dlg_fire();
    uint32_t dlg_end = tx_start_us + AIRTIME_FRAME_US(MAC_ACK_LEN);
    /* Toff after the dialogue: no new frame of the task (a train's first
     * wake-up, an advertisement) until PSA_TOFF_US after its last end. */
    delay_us(30000u);
    CHECK_EQ((cc110l_tx_start)(w, sizeof w, 0), RADIO_PSA ? CC_TX_TOFF : CC_TX_OK);
    if (RADIO_PSA) {
        CHECK(cc110l_toff_left_us() > 60000u);
        CHECK_EQ((cc110l_tx_start)(ra, ran, 0), CC_TX_TOFF);
        toff_pass();
        CHECK((uint32_t)(timebase_us() - dlg_end) >= PSA_TOFF_US);
        CHECK_EQ((cc110l_tx_start)(w, sizeof w, 0), CC_TX_OK);
    }
    finish_frame();

    /* A wake-up frame alone (a train cut before its Data frame) and a
     * broadcast belong to no dialogue: the device's ACK within Toff is
     * refused. */
    delay_us(30000u);
    DLG_EXPECT(CC_TX_TOFF, CC_ACK_TOFF_OTHER);
    if (!RADIO_PSA) {
        dlg_fire();
    }
    toff_pass();
    CHECK_EQ((cc110l_tx_start)(ra, ran, 0), CC_TX_OK);
    finish_frame();
    delay_us(30000u);
    DLG_EXPECT(CC_TX_TOFF, CC_ACK_TOFF_OTHER);
    if (!RADIO_PSA) {
        dlg_fire();
    }

    /* A dialogue the device opens (our ACK after Toff), then its frames 20
     * ms apart: ACKed until the dialogue would pass 4 s from the start of
     * the device's first frame, taken as a 255-byte frame's airtime before
     * the prepare, with the ACK's end up to ACK_DLG_TAIL_US after its
     * prepare. So the refusal comes within one step after
     * PSA_TON_DLG_US - ACK_DLG_TAIL_US - AIRTIME_FRAME_US(255), give or
     * take the read-back's SPI time before each prepare. */
    toff_pass();
    uint32_t t_open = timebase_us();
    DLG_EXPECT(CC_TX_OK, CC_ACK_TOFF_NONE);
    dlg_fire();
    unsigned n_sent = 0;
    uint32_t t_ref  = dlg_chain(ackf, up, 20000u, &last_end, &n_sent);
    if (RADIO_PSA) {
#if RADIO_PSA
        uint32_t x = PSA_TON_DLG_US - ACK_DLG_TAIL_US - AIRTIME_FRAME_US(255u);
        CHECK(t_ref - t_open > x - 200u);
        CHECK(t_ref - t_open <= x + 20000u + 200u);
#endif
        CHECK(last_end - t_open <= PSA_TON_DLG_US);
        /* Its repeat 10 ms later: still within Toff of our last ACK (about
         * 83 ms), still over 4 s. Once Toff has passed, a new dialogue. */
        delay_us(10000u);
        DLG_EXPECT(CC_TX_TOFF, CC_ACK_TOFF_LONG);
        toff_pass();
        DLG_EXPECT(CC_TX_OK, CC_ACK_TOFF_NONE);
        dlg_fire();
        delay_us(50000u);
        DLG_EXPECT(CC_TX_OK, CC_ACK_TOFF_DIALOGUE);
        dlg_fire();

        /* The interrupt sends a prepared ACK up to ACK_VERIFY_MAX_US after
         * the read-back before its prepare: the last ACK the dialogue
         * takes, sent 49 ms after its prepare, still ends within 4 s of
         * the start of the device's first frame (fw-reviewer of 5032188,
         * #90: the check above sends each ACK at once, so a tail without
         * ACK_VERIFY_MAX_US passed it). The same dialogue again, whose
         * length is known now: its ACKs at once up to the last one. */
        toff_pass();
        t_open = timebase_us();
        DLG_EXPECT(CC_TX_OK, CC_ACK_TOFF_NONE);
        dlg_fire();
        CHECK(n_sent > 1u);
        uint32_t late_end = dlg_chain_late(ackf, up, 20000u, n_sent - 1u, ACK_VERIFY_MAX_US - 1000u);
        CHECK(late_end - (t_open - AIRTIME_FRAME_US(255u)) <= PSA_TON_DLG_US);
        delay_us(20000u);
        DLG_EXPECT(CC_TX_TOFF, CC_ACK_TOFF_LONG);
    }

    /* A dialogue our train opens: counted from the train's first wake-up
     * (0.5 s of train before the Data frame), so the ACKs stop 0.5 s
     * sooner after the Data frame: within one step after
     * PSA_TON_DLG_US - ACK_DLG_TAIL_US from the first wake-up. */
    toff_pass();
    CHECK_EQ((cc110l_tx_start)(w, sizeof w, 0), CC_TX_OK);
    uint32_t train0 = tx_start_us;
    finish_frame();
    for (unsigned i = 1; i < 124u; i++) {
        delay_us((uint32_t)(train0 + 4050u * i - timebase_us()));
        if (chip.stx_count >= MODEL_MAX_STX) {
            check_chip();
            chip.stx_count = 0;
        }
        CHECK_EQ((cc110l_tx_start)(w, sizeof w, 0), CC_TX_OK);
        finish_frame();
    }
    delay_us(1000u);
    CHECK_EQ((cc110l_tx_start)(dn, dnn, 0), CC_TX_OK); /* continues the train */
    finish_frame();
    t_ref = dlg_chain(ackf, up, 20000u, &last_end, &n_sent);
    if (RADIO_PSA) {
#if RADIO_PSA
        uint32_t x = PSA_TON_DLG_US - ACK_DLG_TAIL_US;
        CHECK(t_ref - train0 > x - 200u);
        CHECK(t_ref - train0 <= x + 20000u + 200u);
#endif
        CHECK(last_end - train0 <= PSA_TON_DLG_US);
    }
    (void)t_ref; /* a 1 % build looks at none of it */

    /* An Enhanced Beacon belongs to no dialogue either: its joiner's frame
     * 30 ms after it gets no ACK within Toff (fw-reviewer of 5032188,
     * #90). */
    {
        uint8_t upj[MAC_FRAME_MAX], ackj[MAC_ACK_LEN];
        CHECK(data_frame(upj, bridge, joiner, 10) > 0); /* the joiner to the bridge */
        CHECK(mac_ack_for_data(ackj, upj, bridge, 0));
        toff_pass();
        cc110l_set_identity(bridge);
        CHECK_EQ(cc110l_tx_answer(eb, sizeof eb, ebr, TXGATE_PAIRING), CC_TX_OK);
        finish_frame();
        delay_us(30000u);
        CHECK((cc110l_tx_verify_channel)());
        CHECK_EQ(cc110l_ack_prepare(ackj, upj), RADIO_PSA ? CC_TX_TOFF : CC_TX_OK);
#if RADIO_PSA
        CHECK_EQ(cc110l_ack_toff(), CC_ACK_TOFF_OTHER);
#else
        dlg_fire();
#endif
        cc110l_set_identity(own);
    }

    /* An ACK prepared outside a dialogue and never sent changes nothing:
     * our last transmission is still the one before. */
    toff_pass();
    CHECK((cc110l_tx_verify_channel)());
    CHECK_EQ(cc110l_ack_prepare(ack2, up2), CC_TX_OK);
    cc110l_ack_cancel();
    CHECK_EQ(cc110l_toff_left_us(), 0);
    DLG_EXPECT(CC_TX_OK, CC_ACK_TOFF_NONE);
    dlg_fire();
    check_clean();
}

#if RADIO_PSA && RADIO_FP_COALESCE
/* The Frame Pending follow-up in a dialogue (src/cc110l.h
 * cc110l_tx_followup(); owner decision 2026-12-17, #76): within Toff only
 * the marked frame, a unicast Data frame not for pairing, to the device
 * of the dialogue, after a Data frame of ours to it with Frame Pending,
 * and within PSA_TON_DLG_US of the dialogue's start; it continues the
 * dialogue, so that the device's next frame still gets our ACK in it, and
 * Toff after the dialogue holds back everything else. */
static size_t data_frame_fp(uint8_t *out, const uint8_t *dst, size_t body_len) {
    uint8_t body[MAC_DATA_MAX_DGRAM];
    for (size_t i = 0; i < sizeof body; i++) {
        body[i] = (uint8_t)(i * 5u + 3u);
    }
    return mac_build_data(&key, out, MAC_FRAME_MAX, true, 10, dst, own, 2, body, body_len);
}

/* Our Data frame with Frame Pending opens a dialogue, the device's frames
 * every 20 ms get our ACKs in it, until the time is 60-80 ms before
 * t0 + lim; returns t0, the dialogue's start (the Data frame's stamp). */
static uint32_t followup_dialogue_until(const uint8_t *dfp,
                                        size_t         nfp,
                                        const uint8_t *ackf,
                                        const uint8_t *up,
                                        uint32_t       lim) {
    toff_pass();
    CHECK_EQ((cc110l_tx_start)(dfp, nfp, 0), CC_TX_OK);
    uint32_t t0 = tx_start_us;
    finish_frame();
    while ((uint32_t)(timebase_us() - t0) + 20000u < lim - 60000u) {
        delay_us(20000u);
        DLG_EXPECT(CC_TX_OK, CC_ACK_TOFF_DIALOGUE);
        dlg_fire();
    }
    return t0;
}

/* Until 7 ms after the charged end of our last frame, of n bytes: the
 * device's Enhanced ACK to it (about 6.3 ms after its end) is over. */
static void past_ack(size_t n) {
    uint32_t at = tx_start_us + AIRTIME_FRAME_US(n) + 7000u;
    delay_us((uint32_t)(at - timebase_us()));
}

static void test_followup(void) {
    uint8_t w[MAC_WAKE_LEN], dfp[MAC_FRAME_MAX], dn[MAC_FRAME_MAX], dx[MAC_FRAME_MAX];
    uint8_t ackf[MAC_ACK_LEN], up[MAC_FRAME_MAX];
    wake_frame(w);
    size_t nfp = data_frame_fp(dfp, device, 20);
    size_t nn  = data_frame(dn, device, own, 20);
    size_t nx  = data_frame(dx, another, own, 20);
    CHECK(nfp > 0 && nn > 0 && nx > 0);
    CHECK(data_frame(up, own, device, 10) > 0); /* the device to us */
    CHECK(mac_ack_for_data(ackf, up, own, 0));
    model_init();
    wait_minutes(62);
    uint32_t n0 = cc110l_followups_in_dialogue();

    /* Our Data frame with Frame Pending; 7 ms later (the device's ACK has
     * ended) every other frame of the task is refused for Toff: unmarked,
     * to another device, a wake-up frame, a pairing frame. */
    toff_pass();
    CHECK_EQ((cc110l_tx_start)(dfp, nfp, 0), CC_TX_OK);
    uint32_t data_end = tx_start_us + AIRTIME_FRAME_US(nfp);
    finish_frame();
    past_ack(nfp);
    CHECK_EQ((cc110l_tx_start)(dn, nn, 0), CC_TX_TOFF);
    CHECK_EQ(cc110l_tx_start_cca(dn, nn, 0), CC_TX_TOFF);
    CHECK_EQ(cc110l_tx_followup(dx, nx, 0), CC_TX_TOFF);
    CHECK_EQ(cc110l_tx_followup(w, sizeof w, 0), CC_TX_TOFF);
    CHECK(cc110l_tx_followup(dn, nn, TXGATE_PAIRING) != CC_TX_OK);
    CHECK(cc110l_toff_left_us() > 80000u);
    CHECK(cc110l_followup_toff_left_us(another, nx, 0u) > 80000u);
    CHECK_EQ(cc110l_followup_toff_left_us(device, nn, 1500u), 0u);
    CHECK_EQ(cc110l_followups_in_dialogue(), n0);
    /* The follow-up goes, within Toff of our Data frame. */
    CHECK_EQ(cc110l_tx_followup(dn, nn, 0), CC_TX_OK);
    CHECK((uint32_t)(tx_start_us - data_end) < 10000u);
    finish_frame();
    CHECK_EQ(cc110l_followups_in_dialogue(), n0 + 1u);
    /* It had no Frame Pending: no second one. */
    past_ack(nn);
    CHECK_EQ(cc110l_tx_followup(dn, nn, 0), CC_TX_TOFF);
    CHECK(cc110l_followup_toff_left_us(device, nn, 0u) > 0u);
    /* The device's own frame 20 ms after its ACK: our ACK continues the
     * dialogue. */
    delay_us(13000u);
    DLG_EXPECT(CC_TX_OK, CC_ACK_TOFF_DIALOGUE);
    dlg_fire();
    uint32_t dlg_end = tx_start_us + AIRTIME_FRAME_US(MAC_ACK_LEN);
    /* Toff after the dialogue for every new transmission. */
    delay_us(30000u);
    CHECK_EQ((cc110l_tx_start)(w, sizeof w, 0), CC_TX_TOFF);
    CHECK_EQ(cc110l_tx_followup(dn, nn, 0), CC_TX_TOFF);
    toff_pass();
    CHECK((uint32_t)(timebase_us() - dlg_end) >= PSA_TOFF_US);
    CHECK_EQ((cc110l_tx_start)(w, sizeof w, 0), CC_TX_OK);
    finish_frame();
    CHECK_EQ(cc110l_followups_in_dialogue(), n0 + 1u);

    /* A chain: a follow-up with Frame Pending lets the next one go, also
     * with an ACK of ours to the device between them. */
    toff_pass();
    CHECK_EQ((cc110l_tx_start)(dfp, nfp, 0), CC_TX_OK);
    finish_frame();
    past_ack(nfp);
    CHECK_EQ(cc110l_tx_followup(dfp, nfp, 0), CC_TX_OK);
    finish_frame();
    past_ack(nfp);
    delay_us(13000u);
    DLG_EXPECT(CC_TX_OK, CC_ACK_TOFF_DIALOGUE);
    dlg_fire();
    delay_us(10000u);
    CHECK_EQ(cc110l_tx_followup(dn, nn, 0), CC_TX_OK);
    finish_frame();
    CHECK_EQ(cc110l_followups_in_dialogue(), n0 + 3u);

    /* A dialogue the device's frame opens (our ACK after Toff) holds no
     * Data frame of ours with Frame Pending: no follow-up in it. */
    toff_pass();
    DLG_EXPECT(CC_TX_OK, CC_ACK_TOFF_NONE);
    dlg_fire();
    delay_us(10000u);
    CHECK_EQ(cc110l_tx_followup(dn, nn, 0), CC_TX_TOFF);
    CHECK(cc110l_followup_toff_left_us(device, nn, 0u) > 0u);

    /* The 4 s bound: the follow-up's check up to lim after the dialogue's
     * start, so that its end stays within PSA_TON_DLG_US (the query with
     * CC110L_FOLLOWUP_SLACK_US more); past it, refused although Toff is
     * the only rule in the way. */
    uint32_t lim = PSA_TON_DLG_US - PSA_SETUP_US - AIRTIME_FRAME_US(nn);
    uint32_t t0  = followup_dialogue_until(dfp, nfp, ackf, up, lim);
    delay_us((uint32_t)(t0 + lim - CC110L_FOLLOWUP_SLACK_US - 2000u - timebase_us()));
    CHECK_EQ(cc110l_followup_toff_left_us(device, nn, 0u), 0u);
    delay_us(4000u);
    CHECK(cc110l_followup_toff_left_us(device, nn, 0u) > 0u); /* within the slack */
    delay_us((uint32_t)(t0 + lim - 1000u - timebase_us()));
    CHECK(cc110l_toff_left_us() > 0u);
    CHECK_EQ(cc110l_tx_followup(dn, nn, 0), CC_TX_OK);
    CHECK((uint32_t)(tx_start_us + AIRTIME_FRAME_US(nn) - t0) <= PSA_TON_DLG_US);
    finish_frame();
    t0 = followup_dialogue_until(dfp, nfp, ackf, up, lim);
    delay_us((uint32_t)(t0 + lim + 500u - timebase_us()));
    CHECK(cc110l_toff_left_us() > 0u);
    CHECK_EQ(cc110l_tx_followup(dn, nn, 0), CC_TX_TOFF);
    CHECK_EQ(cc110l_followups_in_dialogue(), n0 + 4u);
    check_clean();
}
#endif

/* The listen before the Enhanced ACK (#83, G6): PSA builds wait
 * ACK_CCA_SETTLE_US for a valid RSSI, then read it for ACK_CCA_LISTEN_US;
 * busy or past the deadline, nothing is sent and the chip keeps receiving.
 * A 1 % build reads no RSSI here, and its ACK takes the same accesses as
 * before (34 SPI bytes: SIDLE, SFTX, the FIFO header and 30 bytes, STX). */
static void test_ack_listen(void) {
    uint8_t ackf[MAC_ACK_LEN], up[MAC_FRAME_MAX];
    CHECK(data_frame(up, own, device, 10) > 0);
    CHECK(mac_ack_for_data(ackf, up, own, 0));
    model_init();
    wait_minutes(62);
    chip.rssi_at = channel_at;

    /* Quiet: sent, after the listen. */
    ch_busy_from = ch_busy_to = 0;
    CHECK((cc110l_tx_verify_channel)());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    unsigned reads = chip.rssi_reads, bytes = chip.spi_bytes;
    uint64_t t0    = model_now_us;
    (void)bytes;
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_SENT);
    CHECK_EQ(chip.stx_count, 1);
#if RADIO_PSA
    CHECK(chip.stx[0].at_us - t0 >= ACK_CCA_SETTLE_US + ACK_CCA_LISTEN_US);
    CHECK(chip.stx[0].at_us - t0 <= ACK_CCA_DEADLINE_US + 100u);
    CHECK(chip.rssi_reads - reads >= 2u * (ACK_CCA_LISTEN_US / 20u));
    CHECK(chip.stx[0].at_us - chip.rssi_last_us <= 100u);
#else
    CHECK_EQ(chip.rssi_reads, reads);
    CHECK_EQ(chip.spi_bytes - bytes, 34u);
    CHECK(chip.stx[0].at_us - t0 < 100u);
#endif
    model_air(300);
    sent_is(0, ackf, sizeof ackf);
#if RADIO_PSA
    /* Busy inside the listen: no ACK, the chip still receiving with the
     * frame in its RX FIFO, nothing written. */
    toff_pass();
    CHECK((cc110l_tx_verify_channel)());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    chip.rxn         = 5;
    unsigned writes  = chip.tx_fifo_writes;
    ch_busy_from     = model_now_us + ACK_CCA_SETTLE_US + 100u;
    ch_busy_to       = ch_busy_from + 60u;
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_BUSY);
    CHECK_EQ(chip.st, M_RX);
    CHECK_EQ(chip.rxn, 5);
    CHECK_EQ(chip.tx_fifo_writes, writes);
    CHECK_EQ(chip.stx_count, 1);
    CHECK(!cc110l_tx_expected());
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_NONE); /* at most once */
    /* The device's own frame before RSSI#1 (its frozen value) is not
     * looked at. */
    toff_pass();
    CHECK((cc110l_tx_verify_channel)());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    ch_busy_from = 0;
    ch_busy_to   = model_now_us + ACK_CCA_SETTLE_US - 10u;
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_SENT);
    model_air(300);
    CHECK_EQ(chip.stx_count, 2);
    /* A read that takes too long leaves a gap in the listen (src/cca.h):
     * busy. (The deadline, CC_ACK_LATE, is a second line behind it: with
     * every sample at most CCA_GAP_MAX_US apart up to the verdict, the STX
     * cannot come later than it.) */
    toff_pass();
    CHECK((cc110l_tx_verify_channel)());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    ch_busy_from = ch_busy_to = 0;
    ch_slow_at   = model_now_us + ACK_CCA_SETTLE_US + ACK_CCA_LISTEN_US - 30u;
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_BUSY);
    CHECK(ACK_CCA_SETTLE_US + ACK_CCA_LISTEN_US + CCA_GAP_MAX_US <= ACK_CCA_DEADLINE_US);
    CHECK_EQ(chip.st, M_RX);
    CHECK_EQ(chip.stx_count, 2);
    /* A failed read in the listen: busy. */
    toff_pass();
    CHECK((cc110l_tx_verify_channel)());
    CHECK_EQ(cc110l_ack_prepare(ackf, up), CC_TX_OK);
    chip.so_skip = 3;
    chip.so_high = 1;
    CHECK_EQ(cc110l_ack_fire_from_isr(), CC_ACK_BUSY);
    CHECK_EQ(chip.st, M_RX);
    CHECK_EQ(chip.stx_count, 2);
    chip.rxn = 0;
#endif
    chip.rssi_at = NULL;
    check_clean();
}

int main(void) {
    ccm_set_key(&key, key_bytes);
    test_preconditions();
    test_send();
    test_busy();
    test_channels();
    test_chip_changed();
    test_frames();
    test_beacon();
    test_ack();
    test_ack_failures();
    test_tx_expected_wrap();
    test_long_and_abort();
    test_guard();
    test_calibration();
    test_power();
    test_duty();
    test_final_cca();
    test_psa_rules();
    test_dialogue();
#if RADIO_PSA && RADIO_FP_COALESCE
    test_followup();
#endif
    test_ack_listen();
    test_random();
    return TEST_REPORT(TEST_NAME);
}
