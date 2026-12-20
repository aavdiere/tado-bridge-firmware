/* What the SRAM stub tools/swd-read/stub.c may send to the external
 * MX25R1635F, per build: the opcodes, the address of every erase and
 * program, and the CRC it reports. Pure functions, no hardware access, so
 * tests/host/test_swd_policy.c checks the same code on the host that the
 * stub runs on the bridge.
 *
 * One build per stub image (at most one of the two macros):
 *   neither            read-only (tools/backup.sh): RDID, RDSR, READ.
 *   STUB_SECTOR_WRITE  record sector writer (tools/swd-read/record.sh):
 *                      adds WREN, WRDI, SE, PP, RDSCUR, and every SE and
 *                      PP lies in one of the four record sectors.
 *   STUB_FULL_WRITE    full-chip sector writer (tools/restore.sh): the same
 *                      opcodes, any 4 KB sector of the chip, plus the CRC.
 * No build has WRSR 0x01 (status and block protection), BE32K 0x52, BE
 * 0xD8, CE 0x60/0xC7, WRSCUR 0x2F, ENSO 0xB1 or any other command
 * (mx25r1635f.txt Table 5, :749-757, 775-787, 823-826). */
#ifndef STUB_POLICY_H
#define STUB_POLICY_H

#include <stdint.h>

#if defined(STUB_SECTOR_WRITE) && defined(STUB_FULL_WRITE)
#error "STUB_SECTOR_WRITE and STUB_FULL_WRITE are two different stub builds"
#endif
#if defined(STUB_SECTOR_WRITE) || defined(STUB_FULL_WRITE)
#define STUB_WRITES 1
#endif

/* MX25R1635F (mx25r1635f.txt): RDID 0x9F, answer C2 28 15 (:1120-1125);
 * RDSR 0x05, WIP bit 0 (:1380-1394, 2647); READ 0x03 + 24-bit address
 * (:1656-1685); 2 MiB array, 512 sectors of 4 KB at 0x000000-0x1FFFFF
 * (:485). */
#define OP_RDID     0x9Fu
#define OP_RDSR     0x05u
#define OP_READ     0x03u
#define FLASH_BYTES 0x200000u

#ifdef STUB_WRITES
/* Sector writers. Command codes (mx25r1635f.txt Table 5, :749-757,
 * 775-787, 823-826): WREN 0x06 sets WEL (:875-897), WRDI 0x04 clears it
 * (:910-925), SE 0x20 + 24-bit address erases the 4 KB sector holding it
 * (:2134-2152), PP 0x02 + 24-bit address + 1..256 bytes programs within
 * one page (:2306-2326), RDSCUR 0x2B reads the security register
 * (:2488-2497). */
#define OP_WREN   0x06u
#define OP_WRDI   0x04u
#define OP_SE     0x20u
#define OP_PP     0x02u
#define OP_RDSCUR 0x2Bu

#define SECTOR 0x1000u /* erase unit (:219, 2136-2139) */
#define PAGE   0x100u  /* program unit (:2308-2316) */
#endif

#ifdef STUB_SECTOR_WRITE
#include "flash_layout.h"

/* The only sectors this build ever erases or programs: identity record
 * slots A, B and server record slots A, B (docs/design.md "Layout
 * (external flash)"). The firmware never writes them (src/flash_layout.h:
 * they lie in none of its writable areas). Literal here, so a reviewer
 * sees them, and held to the firmware's layout by the asserts. */
static const uint32_t write_sectors[4] = {0x100000u, 0x101000u, 0x10C000u, 0x10D000u};
_Static_assert(FLASH_ID_A == 0x100000u && FLASH_ID_B == 0x101000u, "identity slots");
_Static_assert(FLASH_SRV_A == 0x10C000u && FLASH_SRV_B == 0x10D000u, "server record slots");
_Static_assert(FLASH_SECTOR == SECTOR && FLASH_PAGE == PAGE, "sector and page size");

/* [a, a + n) inside one of the four record sectors. */
static int in_write_area(uint32_t a, uint32_t n) {
    for (uint32_t i = 0; i < sizeof write_sectors / sizeof write_sectors[0]; i++) {
        uint32_t s = write_sectors[i];
        if (a >= s && n <= SECTOR && a - s <= SECTOR - n) {
            return 1;
        }
    }
    return 0;
}
#endif

#ifdef STUB_FULL_WRITE
/* [a, a + n) inside the chip. The chip decodes only the address bits up
 * to A20 (2 MiB; a sector is selected by A20-A12, :485, 2142), so an
 * address at or above 0x200000 would erase or program the sector it
 * aliases below: refused, as is anything past the end. */
static int in_write_area(uint32_t a, uint32_t n) {
    return n <= FLASH_BYTES && a <= FLASH_BYTES - n;
}
#endif

/* The opcodes this build may send. Without STUB_WRITES this is the
 * read-only guarantee. */
static int op_allowed(uint8_t op) {
    if (op == OP_RDID || op == OP_RDSR || op == OP_READ) {
        return 1;
    }
#ifdef STUB_WRITES
    if (op == OP_WREN || op == OP_WRDI || op == OP_SE || op == OP_PP || op == OP_RDSCUR) {
        return 1;
    }
#endif
    return 0;
}

#ifdef STUB_WRITES
/* The address guard at the lowest level: every SE and PP that reaches the
 * bus. SE: a sector-aligned address in the write area (the chip erases the
 * whole sector holding the address, :2138-2141). PP: 1 to 256 bytes inside
 * one page of the write area (a PP past the page end would wrap to the
 * page start, :2310-2315). tx[0..2] is the address, MSB first. */
static int write_op_allowed(uint8_t op, const uint8_t *tx, uint32_t n_tx) {
    if (op != OP_SE && op != OP_PP) {
        return 1;
    }
    if (n_tx < 3u) {
        return 0;
    }
    uint32_t a = ((uint32_t)tx[0] << 16) | ((uint32_t)tx[1] << 8) | tx[2];
    if (op == OP_SE) {
        return n_tx == 3u && a % SECTOR == 0 && in_write_area(a, SECTOR);
    }
    uint32_t n = n_tx - 3u;
    return n >= 1u && n <= PAGE && (a % PAGE) + n <= PAGE && in_write_area(a, n);
}

/* The arguments of a sector command (CMD_WRITE, CMD_SECTOR): exactly one
 * whole, aligned sector of the write area. */
static int sector_args_ok(uint32_t addr, uint32_t len) {
    return len == SECTOR && addr % SECTOR == 0 && in_write_area(addr, SECTOR);
}
#endif

#ifdef STUB_FULL_WRITE
/* CRC of a flash range (CMD_CRC): CRC-32/MPEG-2, polynomial 0x04C11DB7,
 * MSB first, initial value 0xFFFFFFFF, no reflection, no final XOR; check
 * value 0x0376E6E7 for the ASCII bytes "123456789". It is the CRC that
 * OpenOCD's verify_image_checksum computes on both sides, and the one
 * tools/swd-read/crc32.py computes on the host from the backup; the stub
 * itself never compares it. Feed bytes in flash order, starting from
 * CRC_INIT; a range split in parts gives the same CRC. */
#define CRC_INIT 0xFFFFFFFFu
#define CRC_POLY 0x04C11DB7u

static uint32_t crc32_update(uint32_t crc, const uint8_t *p, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        crc ^= (uint32_t)p[i] << 24;
        for (uint32_t b = 0; b < 8u; b++) {
            crc = (crc & 0x80000000u) ? (crc << 1) ^ CRC_POLY : crc << 1;
        }
    }
    return crc;
}

/* A CMD_CRC range: at least one byte, inside the chip. */
static int crc_range_ok(uint32_t addr, uint32_t len) {
    return len >= 1u && addr < FLASH_BYTES && len <= FLASH_BYTES - addr;
}
#endif

#endif
