/* Host test of the receiver, src/radio_rx.c, compiled as the firmware builds
 * it, with the real driver (src/cc110l.c) on the simulated chip
 * (cc110l_model.h). Frames come in at the speed of the air, and the radio
 * task looks each millisecond unless it is held up.
 *   - A frame of every length is taken whole.
 *   - A task that is held up while a whole frame arrives, of any length
 *     around the size of the chip's FIFO: afterwards nothing seems to arrive
 *     (packet_arriving(), which calibration, health check, sending and flash
 *     work wait for), and the next frames are taken. With 66 or 67 bytes the
 *     chip hangs without its overflow flag (TI's errata swrz037, 4.1). */
#include "../../src/cc110l.c"

#include "cc110l_model.h"

#include "board.h"
#include "csl.h"
#include "link.h"
#include "radio_internal.h"
#include "zone.h"

#include <libopencm3/stm32/exti.h>
#include <libopencm3/stm32/gpio.h>

#include "test.h"

/* --- The rest of the radio task, as far as the receiver sees it ------------------ */
TaskHandle_t    radio_self = (TaskHandle_t)&chip;
struct counters radio_minute, radio_total;
static uint32_t bits;
static bool     pin;

BaseType_t xTaskNotifyFromISR(TaskHandle_t task, uint32_t b, int action, BaseType_t *woken) {
    bits |= b;
    return pdTRUE;
}
TickType_t xTaskGetTickCount(void) {
    return (TickType_t)(model_now_us / 1000u);
}
uint16_t gpio_get(uint32_t port, uint16_t pins) {
    return pin ? pins & BOARD_GDO0_PIN : 0;
}
uint64_t now64(void) {
    return model_now_us;
}
/* As src/radio_bringup.c, less its way out on a TX state: nothing is sent here. */
bool wait_marcstate(uint8_t want, uint32_t timeout_us) {
    uint32_t start = timebase_us();
    uint8_t  m;
    do {
        if (cc110l_read_status_stable(CC_MARCSTATE, &m) && (m & 0x1F) == want) {
            return true;
        }
    } while ((uint32_t)(timebase_us() - start) < timeout_us);
    return false;
}
void radio_reinit(void) {
    CHECK(false);
}
void beacon_answer(uint32_t fall_us, bool own_end) {
}
void radio_extui_log(void) {
}
void freqoff_add(struct freqoff *f, int units) {
}

/* No network key, so no Enhanced ACK is prepared. */
bool link_ready(void) {
    return false;
}
const uint8_t *link_own(void) {
    return NULL;
}
bool link_uplink_room(void) {
    return true;
}
bool csl_may_ack(void) {
    return true;
}
bool link_rx_from_network(enum link_rx r) {
    return false;
}
const struct zone_note *link_zone_note(void) {
    return NULL;
}
void zone_note_text(const struct zone_note *n, char *out, size_t cap) {
}

static uint8_t  got[PKTLEN_MAX];
static size_t   got_len;
static unsigned got_n;
enum link_rx    link_on_frame(const uint8_t *f, size_t len, bool crc_ok, uint64_t end_us, uint32_t ms) {
    CHECK(crc_ok);
    CHECK(len <= sizeof got);
    memcpy(got, f, len);
    got_len = len;
    got_n++;
    return LINK_RX_OTHER;
}

/* --- The air ------------------------------------------------------------------- */
#define BYTE_US 160u
static void pin_set(bool high) {
    if (pin != high) {
        pin = high;
        exti0_isr();
    }
}
static void task_looks(void) {
    uint32_t b = bits;
    bits       = 0;
    rx_service(b);
}
static uint8_t frame_byte(unsigned len, unsigned i) {
    return (uint8_t)(i * 7u + len);
}
/* A frame that puts len + 3 bytes into the FIFO; the task is held up while it arrives, or not. */
static void frame(unsigned len, bool held_up) {
    const bool heard = chip.st == M_RX && chip.rx_over == 0; /* one that hangs hears nothing */
    if (heard) {
        pin_set(true);
    }
    for (unsigned i = 0; i < len + 3u; i++) {
        model_now_us += BYTE_US;
        if (heard) {
            model_rx(i == 0          ? (uint8_t)len
                     : i <= len      ? frame_byte(len, i)
                     : i == len + 1u ? 0x20u
                                     : 0x80u);
            if (chip.st != M_RX) {
                pin_set(false); /* an overflow (cc110l.txt:2916-2918) */
            }
        }
        if (!held_up && i % 6u == 5u) {
            task_looks();
        }
    }
    if (heard && chip.rx_over == 0) {
        pin_set(false);
    }
}
static void quiet_ms(unsigned ms) {
    while (ms--) {
        model_now_us += 1000u;
        task_looks();
        if (chip.rx_over == 0) {
            pin_set(false); /* a flush ends what the pin was high for */
        }
    }
}
static bool was_taken(unsigned len) {
    bool same = got_len == len;
    for (unsigned i = 1; same && i <= len; i++) {
        same = got[i - 1u] == frame_byte(len, i);
    }
    return same;
}

static void start(void) {
    model_init();
    chip.st = M_RX;
    pin     = false;
    bits    = 0;
    memset(&radio_rx, 0, sizeof radio_rx);
    memset(&radio_total, 0, sizeof radio_total);
    got_n = 0;
}

int main(void) {
    for (unsigned len = 2; len <= PKTLEN_MAX; len++) {
        start();
        frame(len, false);
        quiet_ms(5);
        CHECK_EQ(got_n, 1);
        CHECK(was_taken(len));
        CHECK_EQ(radio_total.overflow, 0);
        CHECK(!packet_arriving());
    }
    for (unsigned len = 2; len <= PKTLEN_MAX; len++) {
        const bool fits = len + 3u <= CC_FIFO_SIZE;
        start();
        frame(len, true);
        quiet_ms(100);
        CHECK_EQ(got_n, fits);
        CHECK(!fits || was_taken(len));
        CHECK_EQ(radio_total.overflow, !fits);
        CHECK(!packet_arriving());
        CHECK_EQ(chip.st, M_RX);
        for (unsigned i = 0; i < 3u; i++) {
            frame(40, false);
            quiet_ms(5);
            CHECK_EQ(got_n, fits + i + 1u);
            CHECK(was_taken(40));
        }
        CHECK_EQ(chip.misuse + chip.forbidden + chip.stx_count, 0);
    }
    return TEST_REPORT("test_radio_rx");
}
