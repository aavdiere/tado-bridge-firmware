/* SRAM stub for tools/backup.sh: reads the IB01's external MX25R1635F
 * into an SRAM buffer, from where backup.tcl pulls it over SWD.
 *
 * Read-only by construction. The only flash commands this file can send
 * are RDID 0x9F, RDSR 0x05 and READ 0x03 (flash_cmd() refuses any other
 * opcode), plus a bare CS# pulse that releases deep power-down. It never
 * sends WREN 0x06, which every program, erase and status write needs first
 * (mx25r1635f.txt:1352-1357, 1471-1473).
 *
 * Pins (docs/hardware.md "Pin map so far", src/board.h): SPI1 SCK/MISO/MOSI on
 * PA5/PA6/PA7, AF5 (stm32f411ce.txt:2786-2799); radio CSn PA4, kept high
 * the whole time; flash CS# PB9. Only those GPIO fields are written, by
 * read-modify-write; PA13/PA14 (SWD) and PB6/PB7 (HomeKit I2C) are never
 * touched (asserted below). The radio is never selected.
 *
 * Interface: backup.tcl writes mbox.cmd/addr/len, resumes at stub_entry
 * and waits for the halt at the bkpt. mbox.done = DONE_MAGIC and
 * mbox.status say how it went. Faults halt at a bkpt too (own vector
 * table), so the stock firmware's handlers in flash never run.
 *
 * Clock: backup.tcl starts the stub after `reset init`, whose
 * target/stm32f4x.cfg event runs the core at 64 MHz from the HSI through
 * the PLL, APB2 undivided: PCLK2 = 64 MHz. SPI1 at fPCLK/16 = 4 MHz, below
 * the 6 MHz the firmware runs this bus at (src/spi1.c). Any other clock
 * stays safe: 1 MHz on the bare 16 MHz HSI, 6.25 MHz at the 100 MHz
 * maximum, all under the flash's 33 MHz for READ/RDID/RDSR
 * (mx25r1635f.txt:3268-3271). */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))

/* RCC (rm0383.txt:1723): AHB1ENR +0x30 GPIOAEN bit 0, GPIOBEN bit 1
 * (:5895-5960); APB2ENR +0x44 SPI1EN bit 12 (:6082-6130). */
#define RCC_AHB1ENR REG(0x40023830u)
#define RCC_APB2ENR REG(0x40023844u)

/* GPIOA 0x40020000, GPIOB 0x40020400 (rm0383.txt:1732-1733). MODER +0x00
 * (:8064), OTYPER +0x04 (:8092), PUPDR +0x0C (:8148), IDR +0x10, BSRR +0x18
 * (:8222), AFRL +0x20 (:8302). */
#define GPIOA       0x40020000u
#define GPIOB       0x40020400u
#define MODER(p)    REG((p) + 0x00u)
#define OTYPER(p)   REG((p) + 0x04u)
#define PUPDR(p)    REG((p) + 0x0Cu)
#define IDR(p)      REG((p) + 0x10u)
#define BSRR(p)     REG((p) + 0x18u)
#define AFRL(p)     REG((p) + 0x20u)

#define PA_RADIO_CS 4u /* CC110L CSn */
#define PA_SCK      5u
#define PA_MISO     6u
#define PA_MOSI     7u
#define PB_FLASH_CS 9u /* MX25R1635F CS# */

#define PA_TOUCHED ((1u << PA_RADIO_CS) | (1u << PA_SCK) | (1u << PA_MISO) | (1u << PA_MOSI))
#define PB_TOUCHED (1u << PB_FLASH_CS)
_Static_assert((PA_TOUCHED & ((1u << 13) | (1u << 14))) == 0, "never PA13/PA14 (SWD)");
_Static_assert((PB_TOUCHED & ((1u << 6) | (1u << 7))) == 0, "never PB6/PB7 (HomeKit I2C)");

/* SPI1 0x40013000 (rm0383.txt:1753): CR1 +0x00, CR2 +0x04, SR +0x08,
 * DR +0x0C (:33466-33520). CR1 (:33022-33130): MSTR bit 2, BR[2:0] bits 5:3
 * (011 = fPCLK/16), SPE bit 6, SSI bit 8, SSM bit 9; CPOL = CPHA = 0 is mode
 * 0, which the flash supports (mx25r1635f.txt:124). SR: RXNE bit 0, TXE
 * bit 1, BSY bit 7 (:33185-33245). */
#define SPI1_CR1    REG(0x40013000u)
#define SPI1_CR2    REG(0x40013004u)
#define SPI1_SR     REG(0x40013008u)
#define SPI1_DR     REG(0x4001300Cu)
#define CR1_MSTR    (1u << 2)
#define CR1_BR_DIV16 (3u << 3)
#define CR1_SPE     (1u << 6)
#define CR1_SSI     (1u << 8)
#define CR1_SSM     (1u << 9)
#define SR_RXNE     (1u << 0)
#define SR_TXE      (1u << 1)
#define SR_BSY      (1u << 7)

/* MX25R1635F (mx25r1635f.txt): RDID 0x9F, answer C2 28 15 (:1120-1125);
 * RDSR 0x05, WIP bit 0 (:1380-1394, 2647); READ 0x03 + 24-bit address
 * (:1656-1685); 2 MiB array. */
#define OP_RDID     0x9Fu
#define OP_RDSR     0x05u
#define OP_READ     0x03u
#define FLASH_BYTES 0x200000u

#define CMD_INIT 1u
#define CMD_READ 2u

enum status {
    ST_OK        = 0,
    ST_BAD_CMD   = 1, /* unknown mbox.cmd */
    ST_BAD_RANGE = 2, /* addr/len outside the chip or the buffer */
    ST_SPI_STUCK = 3, /* SPI1 TXE/RXNE/BSY never came */
    ST_WIP_STUCK = 4, /* status register WIP stayed 1 */
    ST_RADIO_CS  = 5, /* PA4 read low: refusing to select the flash */
    ST_BAD_OP    = 6, /* internal: an opcode outside the read-only set */
    ST_NOT_INIT  = 7, /* READ before INIT */
};

#define DONE_MAGIC 0xB4C4D09Eu
#define BUF_BYTES  0x10000u /* 64 KiB, one chunk */

struct mbox {
    uint32_t cmd;    /* in */
    uint32_t addr;   /* in */
    uint32_t len;    /* in */
    uint32_t done;   /* out: DONE_MAGIC when the command finished */
    uint32_t status; /* out: enum status */
    uint32_t jedec;  /* out: RDID bytes 0x00C22815 for C2 28 15 */
    uint32_t sr;     /* out: last status register */
    uint32_t inited; /* internal */
};

/* Loaded with the code (stub.ld .text), so load_image zeroes it. */
volatile struct mbox mbox __attribute__((section(".mbox")));
uint8_t buf[BUF_BYTES] __attribute__((aligned(4)));

/* Busy-wait. Volatile loop, at least 3 cycles per turn: n turns are at
 * least n x 30 ns at 100 MHz, so the bounds below hold at any clock. */
static void spin(uint32_t n) {
    for (volatile uint32_t i = 0; i < n; i++) {
    }
}

static int wait_sr(uint32_t mask, uint32_t want) {
    for (uint32_t n = 200000u; n; n--) {
        if ((SPI1_SR & mask) == want) {
            return 0;
        }
    }
    return -1;
}

static int xfer(uint8_t out, uint8_t *in) {
    if (wait_sr(SR_TXE, SR_TXE)) {
        return -1;
    }
    SPI1_DR = out;
    if (wait_sr(SR_RXNE, SR_RXNE)) {
        return -1;
    }
    *in = (uint8_t)SPI1_DR;
    return 0;
}

static void cs_low(void) {
    BSRR(GPIOB) = 1u << (PB_FLASH_CS + 16u);
}

static int cs_high(void) {
    int r = wait_sr(SR_TXE, SR_TXE) || wait_sr(SR_BSY, 0);
    BSRR(GPIOB) = 1u << PB_FLASH_CS;
    return r ? -1 : 0;
}

static void field(uint32_t port, uint32_t off, uint32_t pin, uint32_t bits, uint32_t val) {
    uint32_t sh = pin * bits, m = ((1u << bits) - 1u) << sh;
    REG(port + off) = (REG(port + off) & ~m) | ((val << sh) & m);
}

static void bus_init(void) {
    RCC_AHB1ENR |= (1u << 0) | (1u << 1);
    RCC_APB2ENR |= 1u << 12;
    (void)RCC_APB2ENR; /* read back: the enable has taken effect */

    /* Radio CSn high first, push-pull output: after reset PA4 floats and
     * the CC110L could see itself selected (docs/hardware.md, #28 note on
     * board_cs_early). Then flash CS# high. Level before mode. */
    BSRR(GPIOA) = 1u << PA_RADIO_CS;
    OTYPER(GPIOA) &= ~(1u << PA_RADIO_CS);
    field(GPIOA, 0x00u, PA_RADIO_CS, 2u, 1u);
    BSRR(GPIOB) = 1u << PB_FLASH_CS;
    OTYPER(GPIOB) &= ~(1u << PB_FLASH_CS);
    field(GPIOB, 0x00u, PB_FLASH_CS, 2u, 1u);

    /* PA5-PA7 AF5; MISO pulled up so an undriven line reads 0xFF, as in
     * src/spi1.c. */
    OTYPER(GPIOA) &= ~((1u << PA_SCK) | (1u << PA_MOSI));
    field(GPIOA, 0x0Cu, PA_MISO, 2u, 1u);
    field(GPIOA, 0x20u, PA_SCK, 4u, 5u);
    field(GPIOA, 0x20u, PA_MISO, 4u, 5u);
    field(GPIOA, 0x20u, PA_MOSI, 4u, 5u);
    field(GPIOA, 0x00u, PA_SCK, 2u, 2u);
    field(GPIOA, 0x00u, PA_MISO, 2u, 2u);
    field(GPIOA, 0x00u, PA_MOSI, 2u, 2u);

    SPI1_CR1 = 0;
    SPI1_CR2 = 0;
    SPI1_CR1 = CR1_MSTR | CR1_SSM | CR1_SSI | CR1_BR_DIV16;
    SPI1_CR1 |= CR1_SPE;
}

/* One transaction: opcode, n_tx further bytes out, then n_rx bytes in.
 * The opcode check is the read-only guarantee. */
static enum status flash_cmd(uint8_t op, const uint8_t *tx, uint32_t n_tx, uint8_t *rx,
                             uint32_t n_rx) {
    uint8_t dummy;
    if (op != OP_RDID && op != OP_RDSR && op != OP_READ) {
        return ST_BAD_OP;
    }
    if (!(IDR(GPIOA) & (1u << PA_RADIO_CS))) {
        return ST_RADIO_CS; /* MISO is shared: never two devices at once */
    }
    (void)SPI1_DR; /* drop a stale RXNE */
    cs_low();
    int err = xfer(op, &dummy);
    for (uint32_t i = 0; i < n_tx && !err; i++) {
        err = xfer(tx[i], &dummy);
    }
    /* Data phase, the hot loop of a 64 KiB read: one byte in flight, so
     * TXE is already set once RXNE is (full-duplex master). */
    for (uint32_t i = 0; i < n_rx && !err; i++) {
        SPI1_DR = 0x00u;
        uint32_t n = 100000u;
        while (!(SPI1_SR & SR_RXNE) && --n) {
        }
        if (!n) {
            err = -1;
            break;
        }
        rx[i] = (uint8_t)SPI1_DR;
    }
    if (cs_high() || err) {
        return ST_SPI_STUCK;
    }
    return ST_OK;
}

static enum status do_init(void) {
    uint8_t id[3], sr;
    enum status st;

    bus_init();
    /* Release from deep power-down, if the stock firmware left the chip
     * there (the state survives an MCU reset): a CS# low pulse of at least
     * tCRDP = 20 ns, then tRDP = 35 us (ultra low power) or 45 us (high
     * performance) before the next command (mx25r1635f.txt:2426-2433,
     * 3307-3314, 3402-3409). Low for >= 3 us, then >= 300 us. */
    cs_low();
    spin(100u);
    BSRR(GPIOB) = 1u << PB_FLASH_CS;
    spin(10000u);

    st = flash_cmd(OP_RDID, 0, 0, id, 3u);
    if (st != ST_OK) {
        return st;
    }
    mbox.jedec = ((uint32_t)id[0] << 16) | ((uint32_t)id[1] << 8) | id[2];

    /* Wait out a program or erase the stock firmware may have started
     * before the reset: WIP = 0 (mx25r1635f.txt:1380-1394). The longest is
     * a chip erase; 1000000 polls of >= 16 SCK each at 4 MHz is > 4 s, and
     * backup.tcl allows 30 s. */
    for (uint32_t n = 1000000u; n; n--) {
        st = flash_cmd(OP_RDSR, 0, 0, &sr, 1u);
        if (st != ST_OK) {
            return st;
        }
        mbox.sr = sr;
        if (!(sr & 1u)) {
            mbox.inited = 1u;
            return ST_OK;
        }
    }
    return ST_WIP_STUCK;
}

static enum status do_read(uint32_t addr, uint32_t len) {
    if (!mbox.inited) {
        return ST_NOT_INIT;
    }
    if (len == 0 || len > BUF_BYTES || addr >= FLASH_BYTES || len > FLASH_BYTES - addr) {
        return ST_BAD_RANGE;
    }
    uint8_t a[3] = {(uint8_t)(addr >> 16), (uint8_t)(addr >> 8), (uint8_t)addr};
    return flash_cmd(OP_READ, a, 3u, buf, len);
}

void stub_run(void) {
    enum status st;
    switch (mbox.cmd) {
    case CMD_INIT:
        st = do_init();
        break;
    case CMD_READ:
        st = do_read(mbox.addr, mbox.len);
        break;
    default:
        st = ST_BAD_CMD;
        break;
    }
    mbox.status = st;
    mbox.done   = DONE_MAGIC;
}

/* Any fault or interrupt: stop at a bkpt with mbox.done unset, which
 * backup.tcl reports as a stub crash. */
__attribute__((naked, noreturn)) static void trap(void) {
    __asm volatile("1: bkpt #0xEE\n b 1b\n");
}

/* Own vector table so a fault never enters the stock firmware's handlers
 * in flash. VTOR (0xE000ED08, ARMv7-M architecture) needs the table
 * aligned to its size rounded up to a power of two, at least 128 bytes. */
__attribute__((aligned(128), used)) static void (*const vectors[16])(void) = {
    0, trap, trap, trap, trap, trap, trap, trap, trap, trap, trap, trap, trap, trap, trap, trap,
};

/* Entry for every command: interrupts off, own stack and vectors, run one
 * command, halt. backup.tcl resumes here for the next one. */
__attribute__((naked, noreturn, section(".text.entry"))) void stub_entry(void) {
    __asm volatile("cpsid i\n"
                   "ldr r0, =_stack_top\n"
                   "mov sp, r0\n"
                   "ldr r0, =0xE000ED08\n"
                   "ldr r1, =vectors\n"
                   "str r1, [r0]\n"
                   "dsb\n"
                   "isb\n"
                   "bl stub_run\n"
                   "1: bkpt #0x42\n"
                   "b 1b\n"
                   ".ltorg\n");
}

/* Between run 1 and run 2: park the core here, flash and radio deselected,
 * so the stock firmware cannot run (and write its flash) in between. */
__attribute__((naked, noreturn)) void stub_idle(void) {
    __asm volatile("cpsid i\n"
                   "1: wfi\n"
                   "b 1b\n");
}
