/* SRAM stub for the IB01's external MX25R1635F, in three builds from this
 * one file:
 *
 * - Read-only (tools/backup.sh; neither STUB_SECTOR_WRITE nor
 *   STUB_FULL_WRITE defined): reads the flash into an SRAM buffer, from
 *   where backup.tcl pulls it over SWD. The only flash commands this build
 *   can send are RDID 0x9F, RDSR 0x05 and READ 0x03 (op_allowed() refuses
 *   any other opcode), plus a bare CS# pulse that releases deep power-down.
 *   It never sends WREN 0x06, which every program, erase and status write
 *   needs first (mx25r1635f.txt:1352-1357, 1471-1473): the opcode is not
 *   even defined in this build, and backup.sh refuses an ELF holding
 *   sector_write, sector_put or flash_crc.
 *
 * - Record sector writer (tools/swd-read/record.sh, built with
 *   -DSTUB_SECTOR_WRITE): adds CMD_WRITE, which erases, programs and
 *   verifies one whole 4 KB sector, only 0x100000 or 0x101000 (identity
 *   record) or 0x10C000 or 0x10D000 (server record), at most one per load
 *   of the stub. It adds WREN 0x06, WRDI 0x04, SE 0x20, PP 0x02 and RDSCUR
 *   0x2B, and nothing else: no WRSR (status and block protection), no
 *   block or chip erase, no WRSCUR. Every SE and PP is checked against the
 *   four sectors in flash_cmd(), the lowest level, as well as in
 *   sector_write(). See "Sector writer" below.
 *
 * - Full-chip sector writer (tools/restore.sh with tools/swd-read/
 *   restore.tcl, built with -DSTUB_FULL_WRITE): adds CMD_SECTOR, which
 *   writes one whole 4 KB sector anywhere in the chip (0x000000-0x1FF000)
 *   from the buffer, skipping it if the flash already holds the buffer and
 *   otherwise always erasing it first, and CMD_CRC, the CRC of a flash
 *   range. Same opcodes as the record writer and nothing else; every SE
 *   and PP is checked in flash_cmd() to lie inside the chip (no address at
 *   or above 0x200000, which would alias a lower sector). Any number of
 *   sectors per load. See "Full-chip sector writer" below.
 *
 * The opcode and address rules of all three builds, and the CRC, are in
 * stub_policy.h (host-tested by tests/host/test_swd_policy.c).
 *
 * Pins (docs/hardware.md "Pin map so far", src/board.h): SPI1 SCK/MISO/MOSI on
 * PA5/PA6/PA7, AF5 (stm32f411ce.txt:2786-2799); radio CSn PA4, kept high
 * the whole time; flash CS# PB9. Only those GPIO fields are written, by
 * read-modify-write; PA13/PA14 (SWD) and PB6/PB7 (HomeKit I2C) are never
 * touched (asserted below). The radio is never selected.
 *
 * Interface: backup.tcl (record.tcl, restore.tcl) writes mbox.cmd/addr/
 * len, resumes at stub_entry and waits for the halt at the bkpt. mbox.done
 * = DONE_MAGIC and mbox.status say how it went. Faults halt at a bkpt
 * too (own vector table), so the firmware's handlers in flash never run.
 *
 * Clock: backup.tcl, record.tcl and restore.tcl start the stub after
 * `reset init`, whose target/stm32f4x.cfg event (restore.tcl: the same
 * register writes) runs the core at 64 MHz from the HSI through the PLL,
 * APB2 undivided: PCLK2 = 64 MHz. SPI1 at fPCLK/16 = 4 MHz, below the
 * 6 MHz the firmware runs this bus at (src/spi1.c). Any other clock
 * stays safe: 1 MHz on the bare 16 MHz HSI, 6.25 MHz at the 100 MHz
 * maximum, all under the flash's 33 MHz for every command used here
 * (READ, and RDID, RDSR, WREN, WRDI, SE, PP: mx25r1635f.txt:3268-3271). */
#include <stdint.h>

#include "stub_policy.h"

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

/* Opcodes, FLASH_BYTES, SECTOR, PAGE: stub_policy.h. */

#define CMD_INIT   1u
#define CMD_READ   2u
#define CMD_WRITE  3u /* record writer only: ST_BAD_CMD in the other builds */
#define CMD_SECTOR 4u /* full-chip writer only: ST_BAD_CMD in the other builds */
#define CMD_CRC    5u /* full-chip writer only: ST_BAD_CMD in the other builds */

#ifdef STUB_WRITES
/* Sector writers (both): opcodes in stub_policy.h. Status register
 * (mx25r1635f.txt:1380-1394): WIP bit 0, WEL bit 1, BP3-BP0 bits 5:2.
 * Security register (Table 8, :2530-2545): P_FAIL bit 5, E_FAIL bit 6. */
#define SR_WIP     0x01u
#define SR_WEL     0x02u
#define SR_BP      0x3Cu
#define SCUR_PFAIL 0x20u
#define SCUR_EFAIL 0x40u

/* Bounds of the waits, counted in RDSR polls. One RDSR is 16 SCK periods
 * at least; SCK is PCLK2/16 and PCLK2 is at most 100 MHz, so SCK is at
 * most 6.25 MHz and one poll takes at least 2.56 us at any clock. Twice
 * the worst-case cycle times (as src/mx25r.c): tSE max 240 ms
 * (mx25r1635f.txt:3340-3341, 3435-3436) -> 480 ms / 2.56 us = 187500;
 * tPP max 10 ms (:3337-3338) -> 20 ms / 2.56 us = 7813. At the 4 MHz SCK
 * of a `reset init` start the bounds are >= 800 ms and >= 40 ms. */
#define SE_POLLS  200000u
#define PP_POLLS  10000u
#define WEL_TRIES 4u
#endif

enum status {
    ST_OK        = 0,
    ST_BAD_CMD   = 1, /* unknown mbox.cmd */
    ST_BAD_RANGE = 2, /* addr/len outside the chip or the buffer */
    ST_SPI_STUCK = 3, /* SPI1 TXE/RXNE/BSY never came */
    ST_WIP_STUCK = 4, /* status register WIP stayed 1 */
    ST_RADIO_CS  = 5, /* PA4 read low: refusing to select the flash */
    ST_BAD_OP    = 6, /* internal: an opcode outside the read-only set */
    ST_NOT_INIT  = 7, /* READ before INIT */
    /* Sector writers only. */
    ST_NOT_ALLOWED = 8,  /* not a whole sector of the write area (record writer:
                          * one of the four record sectors) */
    ST_ONCE        = 9,  /* record writer: a sector was written already with this load */
    ST_PROTECTED   = 10, /* BP3-BP0 not 0: block protection is on, nothing erased */
    ST_WEL         = 11, /* WREN did not set WEL */
    ST_ERASE_FAIL  = 12, /* WEL still set, E_FAIL, or not blank after the erase */
    ST_PROG_FAIL   = 13, /* WEL still set or P_FAIL after a page program */
    ST_VERIFY      = 14, /* the sector does not read back as the buffer */
};

/* Full-chip writer: what CMD_SECTOR did, in mbox.action (status ST_OK). */
enum action {
    ACT_NONE    = 0, /* nothing (yet, or the command failed) */
    ACT_SKIPPED = 1, /* the sector already held the buffer: no erase, no program */
    ACT_WRITTEN = 2, /* erased, programmed and verified */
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
    uint32_t written;  /* internal: CMD_WRITE ran (one sector per load) */
    uint32_t fail_off; /* out: offset in the sector of the first bad byte */
#ifdef STUB_FULL_WRITE
    uint32_t action; /* out: CMD_SECTOR, enum action */
    uint32_t crc;    /* out: CMD_CRC, the range's CRC (stub_policy.h) */
#endif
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

/* CS# high only once the last byte has left (TXE, then BSY clear): SE and
 * PP are rejected unless CS# rises at a byte boundary (mx25r1635f.txt:
 * 550-553, 2139-2140, 2320-2321). Then at least tSHSL = 30 ns deselected
 * before the next command (:3290-3292): the spin is >= 6 cycles, 60 ns at
 * 100 MHz. */
static int cs_high(void) {
    int r = wait_sr(SR_TXE, SR_TXE) || wait_sr(SR_BSY, 0);
    BSRR(GPIOB) = 1u << PB_FLASH_CS;
    spin(2u);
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

/* One transaction: opcode, n_tx further bytes out, then n_rx bytes in. */
static enum status flash_cmd(uint8_t op, const uint8_t *tx, uint32_t n_tx, uint8_t *rx,
                             uint32_t n_rx) {
    uint8_t dummy;
    if (!op_allowed(op)) {
        return ST_BAD_OP;
    }
#ifdef STUB_WRITES
    if (!write_op_allowed(op, tx, n_tx)) {
        return ST_NOT_ALLOWED;
    }
#endif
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

#ifdef STUB_WRITES
/* Sector writers: one whole 4 KB sector from buf[0..4095]. The
 * datasheet's program/erase flow with the fail flags (mx25r1635f.txt:
 * 1281-1330, Figure 13), as src/mx25r.c does it: WREN, RDSR until WEL = 1,
 * the command, RDSR until WIP = 0, WEL = 0, then RDSCUR fail flag = 0. A
 * program or erase on a protected area is ignored and clears WEL
 * (:1352-1357, 2151-2153, 2325-2326) and sets the fail flag (:2521-2527);
 * the flag clears itself with the next operation that succeeds
 * (:2515-2521), so it is read after each one. The erase is checked by
 * reading the sector back as all 0xFF, the programming by reading it back
 * into buf[4096..8191] and comparing. */

static enum status rdsr(uint8_t *sr) {
    enum status st = flash_cmd(OP_RDSR, 0, 0, sr, 1u);
    mbox.sr        = *sr;
    return st;
}

/* RDSR until WIP = 0, at most `polls` times; the last status in *sr. */
static enum status wait_idle(uint32_t polls, uint8_t *sr) {
    for (; polls; polls--) {
        enum status st = rdsr(sr);
        if (st != ST_OK) {
            return st;
        }
        if (!(*sr & SR_WIP)) {
            return ST_OK;
        }
    }
    return ST_WIP_STUCK;
}

/* Not busy, then WREN until WEL reads 1 (Figure 13). */
static enum status write_enable(void) {
    uint8_t     sr;
    enum status st = wait_idle(SE_POLLS, &sr);
    if (st != ST_OK) {
        return st;
    }
    for (uint32_t i = 0; i < WEL_TRIES; i++) {
        if ((st = flash_cmd(OP_WREN, 0, 0, 0, 0)) != ST_OK || (st = rdsr(&sr)) != ST_OK) {
            return st;
        }
        if (sr & SR_WEL) {
            return ST_OK;
        }
    }
    return ST_WEL;
}

/* After a cycle with WIP = 0 in sr: WEL must have cleared (:1354-1357),
 * then the fail flag must be clear. A WEL left set is cleared with WRDI. */
static enum status cycle_ok(uint8_t sr, uint8_t fail_bit, enum status fail) {
    uint8_t     scur;
    enum status st;
    if (sr & SR_WEL) {
        (void)flash_cmd(OP_WRDI, 0, 0, 0, 0);
        return fail;
    }
    if ((st = flash_cmd(OP_RDSCUR, 0, 0, &scur, 1u)) != ST_OK) {
        return st;
    }
    return (scur & fail_bit) ? fail : ST_OK;
}

static enum status read_into(uint32_t addr, uint8_t *dst, uint32_t len) {
    uint8_t a[3] = {(uint8_t)(addr >> 16), (uint8_t)(addr >> 8), (uint8_t)addr};
    return flash_cmd(OP_READ, a, 3u, dst, len);
}

static enum status erase_program_verify(uint32_t addr);

#ifdef STUB_SECTOR_WRITE
__attribute__((noinline, used)) enum status sector_write(uint32_t addr, uint32_t len) {
    if (!mbox.inited) {
        return ST_NOT_INIT;
    }
    if (mbox.written) {
        return ST_ONCE;
    }
    if (!sector_args_ok(addr, len)) {
        return ST_NOT_ALLOWED;
    }
    mbox.written   = 1u; /* counts from here, even if the write fails */
    enum status st = erase_program_verify(addr);
    if (st != ST_OK) {
        /* Leave no write enable latch set behind (:910-925); best effort. */
        (void)flash_cmd(OP_WRDI, 0, 0, 0, 0);
    }
    return st;
}
#endif

static enum status erase_program_verify(uint32_t addr) {
    uint8_t *const data = buf;          /* loaded by record.tcl or restore.tcl */
    uint8_t *const back = buf + SECTOR; /* read-back */
    uint8_t        sr;
    enum status    st;

    /* Block protection: an SE or PP on a protected area is ignored
     * (:1359-1364). This stub never writes the status register (no WRSR):
     * refuse instead. */
    if ((st = wait_idle(SE_POLLS, &sr)) != ST_OK) {
        return st;
    }
    if (sr & SR_BP) {
        return ST_PROTECTED;
    }

    /* Erase: tSE max 240 ms (:3340-3341). */
    uint8_t a[3 + PAGE];
    a[0] = (uint8_t)(addr >> 16);
    a[1] = (uint8_t)(addr >> 8);
    a[2] = (uint8_t)addr;
    if ((st = write_enable()) != ST_OK || (st = flash_cmd(OP_SE, a, 3u, 0, 0)) != ST_OK
        || (st = wait_idle(SE_POLLS, &sr)) != ST_OK
        || (st = cycle_ok(sr, SCUR_EFAIL, ST_ERASE_FAIL)) != ST_OK) {
        return st;
    }
    if ((st = read_into(addr, back, SECTOR)) != ST_OK) {
        return st;
    }
    for (uint32_t i = 0; i < SECTOR; i++) {
        if (back[i] != 0xFFu) {
            mbox.fail_off = i;
            return ST_ERASE_FAIL;
        }
    }

    /* Program the 16 pages in order; a page that is all 0xFF stays as the
     * erase left it. tPP max 10 ms (:3337-3338). */
    for (uint32_t p = 0; p < SECTOR; p += PAGE) {
        uint32_t i = 0;
        while (i < PAGE && data[p + i] == 0xFFu) {
            i++;
        }
        if (i == PAGE) {
            continue;
        }
        uint32_t pa = addr + p;
        a[0]        = (uint8_t)(pa >> 16);
        a[1]        = (uint8_t)(pa >> 8);
        a[2]        = (uint8_t)pa;
        for (i = 0; i < PAGE; i++) {
            a[3u + i] = data[p + i];
        }
        if ((st = write_enable()) != ST_OK || (st = flash_cmd(OP_PP, a, 3u + PAGE, 0, 0)) != ST_OK
            || (st = wait_idle(PP_POLLS, &sr)) != ST_OK
            || (st = cycle_ok(sr, SCUR_PFAIL, ST_PROG_FAIL)) != ST_OK) {
            mbox.fail_off = p;
            return st;
        }
    }

    /* Verify the whole sector. */
    if ((st = read_into(addr, back, SECTOR)) != ST_OK) {
        return st;
    }
    for (uint32_t i = 0; i < SECTOR; i++) {
        if (back[i] != data[i]) {
            mbox.fail_off = i;
            return ST_VERIFY;
        }
    }
    return ST_OK;
}
#endif

#ifdef STUB_FULL_WRITE
/* Full-chip sector writer (tools/swd-read/restore.tcl). CMD_SECTOR puts
 * buf[0..4095] into the sector at addr, any whole sector of the chip
 * (sector_args_ok(), and flash_cmd() checks every SE and PP again):
 * - the flash already holds the buffer: nothing sent but the READ,
 *   ACT_SKIPPED;
 * - otherwise erased, checked blank, programmed and verified,
 *   ACT_WRITTEN. Always erased first, also when it reads blank: a sector
 *   whose erase was cut short (power lost during an earlier run) can read
 *   0xFF without being fully erased.
 * Pages of the buffer that are all 0xFF are not programmed (as the record
 * writer). Each erase and program goes through the record writer's flow
 * above (block protection refused, WEL and fail flags checked). */
__attribute__((noinline, used)) enum status sector_put(uint32_t addr, uint32_t len) {
    uint8_t *const data = buf;
    uint8_t *const back = buf + SECTOR;
    enum status    st;

    mbox.action = ACT_NONE;
    if (!mbox.inited) {
        return ST_NOT_INIT;
    }
    if (!sector_args_ok(addr, len)) {
        return ST_NOT_ALLOWED;
    }
    if ((st = read_into(addr, back, SECTOR)) != ST_OK) {
        return st;
    }
    int equal = 1;
    for (uint32_t i = 0; i < SECTOR; i++) {
        equal &= back[i] == data[i];
    }
    if (equal) {
        mbox.action = ACT_SKIPPED;
        return ST_OK;
    }
    st = erase_program_verify(addr);
    if (st != ST_OK) {
        /* Leave no write enable latch set behind (:910-925); best effort. */
        (void)flash_cmd(OP_WRDI, 0, 0, 0, 0);
        return st;
    }
    mbox.action = ACT_WRITTEN;
    return ST_OK;
}

/* CMD_CRC: the CRC of [addr, addr + len) (stub_policy.h crc32_update()),
 * read 4 KB at a time into buf[8192..12287], so a CMD_SECTOR buffer and its
 * read-back stay as they are. 2 MiB at the 4 MHz SCK of a `reset init`
 * start: about 5 s of reads plus the CRC. Only the CRC leaves the stub. */
__attribute__((noinline, used)) enum status flash_crc(uint32_t addr, uint32_t len) {
    uint8_t *const part = buf + 2u * SECTOR;
    uint32_t       crc  = CRC_INIT;
    enum status    st;

    mbox.crc = 0;
    if (!mbox.inited) {
        return ST_NOT_INIT;
    }
    if (!crc_range_ok(addr, len)) {
        return ST_BAD_RANGE;
    }
    while (len) {
        uint32_t n = len < SECTOR ? len : SECTOR;
        if ((st = read_into(addr, part, n)) != ST_OK) {
            return st;
        }
        crc = crc32_update(crc, part, n);
        addr += n;
        len -= n;
    }
    mbox.crc = crc;
    return ST_OK;
}
#endif

void stub_run(void) {
    enum status st;
    switch (mbox.cmd) {
    case CMD_INIT:
        st = do_init();
        break;
    case CMD_READ:
        st = do_read(mbox.addr, mbox.len);
        break;
#ifdef STUB_SECTOR_WRITE
    case CMD_WRITE:
        st = sector_write(mbox.addr, mbox.len);
        break;
#endif
#ifdef STUB_FULL_WRITE
    case CMD_SECTOR:
        st = sector_put(mbox.addr, mbox.len);
        break;
    case CMD_CRC:
        st = flash_crc(mbox.addr, mbox.len);
        break;
#endif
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
