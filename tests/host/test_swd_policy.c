/* Host test of tools/swd-read/stub_policy.h, the opcode and address rules
 * of the SRAM stub tools/swd-read/stub.c, and its CRC. Built and run by
 * test_swd_stub.sh three times, as the stub is built: with no define (the
 * read-only build of tools/backup.sh), with -DSTUB_SECTOR_WRITE (the record
 * writer of tools/swd-read/record.sh) and with -DSTUB_FULL_WRITE (the
 * full-chip writer of tools/restore.sh).
 *
 * Usage: test_swd_policy              the checks
 *        test_swd_policy crc FILE     full-chip build only: the CRC of
 *                                     each 4 KB block of FILE, one per
 *                                     line, then "all <crc>" (compared
 *                                     with tools/swd-read/crc32.py) */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "stub_policy.h"
#include "test.h"

#if defined(STUB_SECTOR_WRITE)
#define BUILD "record"
#elif defined(STUB_FULL_WRITE)
#define BUILD "full"
#else
#define BUILD "read-only"
#endif

/* The opcodes each build may send (stub_policy.h); every other one of the
 * 256 is refused. */
static int want_op(unsigned op) {
    if (op == 0x9Fu || op == 0x05u || op == 0x03u) {
        return 1; /* RDID, RDSR, READ */
    }
#ifdef STUB_WRITES
    if (op == 0x06u || op == 0x04u || op == 0x20u || op == 0x02u || op == 0x2Bu) {
        return 1; /* WREN, WRDI, SE, PP, RDSCUR */
    }
#endif
    return 0;
}

static void check_opcodes(void) {
    for (unsigned op = 0; op < 256u; op++) {
        if (op_allowed((uint8_t)op) != want_op(op)) {
            printf("FAIL opcode 0x%02x: op_allowed %d\n", op, op_allowed((uint8_t)op));
            t_failed++;
        }
        t_checks++;
    }
    /* Never, in any build: WRSR, BE32K, BE, CE (both), WRSCUR, ENSO, EXSO,
     * DP, RSTEN, RST, suspend, resume (mx25r1635f.txt Table 5). */
    static const uint8_t never[] = {0x01, 0x52, 0xD8, 0x60, 0xC7, 0x2F, 0xB1,
                                    0xC1, 0xB9, 0x66, 0x99, 0x75, 0xB0, 0x7A, 0x30};
    for (size_t i = 0; i < sizeof never; i++) {
        CHECK(!op_allowed(never[i]));
    }
}

#ifdef STUB_WRITES
static int se_ok(uint32_t a) {
    uint8_t tx[3] = {(uint8_t)(a >> 16), (uint8_t)(a >> 8), (uint8_t)a};
    return write_op_allowed(OP_SE, tx, 3u);
}

static int pp_ok(uint32_t a, uint32_t n) {
    static uint8_t tx[3 + 300];
    tx[0] = (uint8_t)(a >> 16);
    tx[1] = (uint8_t)(a >> 8);
    tx[2] = (uint8_t)a;
    return write_op_allowed(OP_PP, tx, 3u + n);
}

/* The sectors a build may erase, over the whole 24-bit address space the
 * SE command can carry (4096 sector addresses, 2048 of them past the
 * chip's end, where the address would alias a lower sector). */
static int want_sector(uint32_t a) {
#ifdef STUB_SECTOR_WRITE
    return a == 0x100000u || a == 0x101000u || a == 0x10C000u || a == 0x10D000u;
#else
    return a < 0x200000u;
#endif
}

static void check_addresses(void) {
    uint8_t tx[4] = {0x10, 0x00, 0x00, 0x00};
    unsigned n_ok = 0;

    for (uint32_t a = 0; a < 0x1000000u; a += SECTOR) {
        int want = want_sector(a);
        n_ok += (unsigned)want;
        if (se_ok(a) != want || sector_args_ok(a, SECTOR) != want || pp_ok(a, PAGE) != want
            || pp_ok(a + SECTOR - PAGE, PAGE) != want || pp_ok(a + SECTOR - 1u, 1u) != want) {
            printf("FAIL sector 0x%06x: SE %d, args %d, PP first %d, last %d, last byte %d\n", a,
                   se_ok(a), sector_args_ok(a, SECTOR), pp_ok(a, PAGE),
                   pp_ok(a + SECTOR - PAGE, PAGE), pp_ok(a + SECTOR - 1u, 1u));
            t_failed++;
        }
        t_checks++;
        /* Never an unaligned SE or sector command, wherever it points. */
        if (se_ok(a + 1u) || se_ok(a + 0x800u) || se_ok(a + 0xFFFu) || sector_args_ok(a + 0x100u, SECTOR)) {
            printf("FAIL sector 0x%06x: an unaligned address passes\n", a);
            t_failed++;
        }
        t_checks++;
    }
#ifdef STUB_SECTOR_WRITE
    CHECK_EQ(n_ok, 4);
#else
    CHECK_EQ(n_ok, 512);
#endif

    /* A sector command is exactly one sector. */
    uint32_t base = want_sector(0x100000u) ? 0x100000u : 0;
    CHECK(sector_args_ok(base, SECTOR));
    CHECK(!sector_args_ok(base, SECTOR - 1u));
    CHECK(!sector_args_ok(base, SECTOR + 1u));
    CHECK(!sector_args_ok(base, 2u * SECTOR));
    CHECK(!sector_args_ok(base, 0));

    /* SE: exactly three address bytes. PP: 1 to 256 bytes in one page. */
    CHECK(!write_op_allowed(OP_SE, tx, 2u));
    CHECK(!write_op_allowed(OP_SE, tx, 4u));
    CHECK(!write_op_allowed(OP_PP, tx, 2u));
    CHECK(!write_op_allowed(OP_PP, tx, 3u));      /* no data byte */
    CHECK(pp_ok(base, 1u));
    CHECK(pp_ok(base + 0x80u, 0x80u));            /* to the page end */
    CHECK(!pp_ok(base + 0x80u, 0x81u));           /* one past it: would wrap */
    CHECK(!pp_ok(base + 0xFFu, 2u));
    CHECK(!pp_ok(base, PAGE + 1u));

    /* Other opcodes carry no address check here (op_allowed() decides). */
    CHECK(write_op_allowed(OP_READ, tx, 3u));
    CHECK(write_op_allowed(OP_WREN, tx, 0u));

#ifdef STUB_SECTOR_WRITE
    /* The record writer: around its four sectors. */
    CHECK(!se_ok(0x0FF000u));
    CHECK(!se_ok(0x102000u));
    CHECK(!se_ok(0x10B000u));
    CHECK(!se_ok(0x10E000u));
    CHECK(!se_ok(0x000000u));
    CHECK(!se_ok(0x1FF000u));
    CHECK(!pp_ok(0x0FFF00u, PAGE));
    CHECK(pp_ok(0x101F00u, PAGE));
    CHECK(!pp_ok(0x102000u, 1u));
    CHECK(!se_ok(0x300000u));                     /* aliases 0x100000 */
    CHECK(!se_ok(0x30C000u));                     /* aliases 0x10C000 */
#else
    /* The full-chip writer: the whole chip, nothing past it. */
    CHECK(se_ok(0x000000u));
    CHECK(se_ok(0x1FF000u));
    CHECK(!se_ok(0x200000u));                     /* would erase sector 0 */
    CHECK(!se_ok(0xFFF000u));
    CHECK(pp_ok(0x1FFF00u, PAGE));
    CHECK(pp_ok(0x1FFFFFu, 1u));
    CHECK(!pp_ok(0x200000u, 1u));
    CHECK(!pp_ok(0xFFFF00u, PAGE));
    CHECK(!sector_args_ok(0x200000u, SECTOR));
    CHECK(!sector_args_ok(0xFFFFF000u, SECTOR));  /* 32-bit argument */
#endif
}
#endif

#ifdef STUB_FULL_WRITE
/* OpenOCD's own image checksum (src/target/image.c,
 * image_calculate_checksum(): table-driven, polynomial 0x04C11DB7, MSB
 * first, start 0xFFFFFFFF, no final XOR), written out here independently
 * of crc32_update(). */
static uint32_t ref_crc(const uint8_t *p, size_t n) {
    static uint32_t tab[256];
    if (!tab[1]) {
        for (uint32_t i = 0; i < 256u; i++) {
            uint32_t c = i << 24;
            for (int j = 0; j < 8; j++) {
                c = (c & 0x80000000u) ? (c << 1) ^ 0x04C11DB7u : c << 1;
            }
            tab[i] = c;
        }
    }
    uint32_t crc = 0xFFFFFFFFu;
    while (n--) {
        crc = (crc << 8) ^ tab[((crc >> 24) ^ *p++) & 255u];
    }
    return crc;
}

static void check_crc(void) {
    static uint8_t data[3 * 4096 + 7];
    uint32_t       x = 0x12345678u;

    /* The CRC catalogue's check value of CRC-32/MPEG-2. */
    CHECK_EQ(crc32_update(CRC_INIT, (const uint8_t *)"123456789", 9u), 0x0376E6E7u);
    CHECK_EQ(crc32_update(CRC_INIT, data, 0u), 0xFFFFFFFFu);

    for (size_t i = 0; i < sizeof data; i++) {
        x    = x * 1103515245u + 12345u;
        data[i] = (uint8_t)(x >> 16);
    }
    CHECK_EQ(crc32_update(CRC_INIT, data, sizeof data), ref_crc(data, sizeof data));
    /* In 4 KB parts, as flash_crc() reads it. */
    uint32_t c = CRC_INIT;
    for (size_t off = 0; off < sizeof data; off += 4096u) {
        size_t n = sizeof data - off < 4096u ? sizeof data - off : 4096u;
        c        = crc32_update(c, data + off, (uint32_t)n);
    }
    CHECK_EQ(c, ref_crc(data, sizeof data));
    /* A blank sector. */
    memset(data, 0xFF, 4096u);
    CHECK_EQ(crc32_update(CRC_INIT, data, 4096u), ref_crc(data, 4096u));

    /* CMD_CRC's range: inside the chip, at least one byte. */
    CHECK(crc_range_ok(0, 0x200000u));
    CHECK(crc_range_ok(0x1FFFFFu, 1u));
    CHECK(!crc_range_ok(0, 0x200001u));
    CHECK(!crc_range_ok(0x200000u, 1u));
    CHECK(!crc_range_ok(0x1000u, 0));
    CHECK(!crc_range_ok(0x1FF000u, 0xFFFFF000u)); /* wraps in 32 bits */
}

static int crc_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        return 2;
    }
    static uint8_t b[4096];
    uint32_t       all = CRC_INIT;
    size_t         n;
    while ((n = fread(b, 1, sizeof b, f)) > 0) {
        printf("0x%08x\n", crc32_update(CRC_INIT, b, (uint32_t)n));
        all = crc32_update(all, b, (uint32_t)n);
    }
    fclose(f);
    printf("all 0x%08x\n", all);
    return 0;
}
#endif

int main(int argc, char **argv) {
#ifdef STUB_FULL_WRITE
    if (argc == 3 && strcmp(argv[1], "crc") == 0) {
        return crc_file(argv[2]);
    }
#endif
    if (argc != 1) {
        fprintf(stderr, "usage: %s%s\n", argv[0],
#ifdef STUB_FULL_WRITE
                " [crc FILE]"
#else
                ""
#endif
        );
        return 2;
    }
    check_opcodes();
#ifdef STUB_WRITES
    check_addresses();
#endif
#ifdef STUB_FULL_WRITE
    check_crc();
#endif
    return TEST_REPORT("test_swd_policy (" BUILD ")");
}
