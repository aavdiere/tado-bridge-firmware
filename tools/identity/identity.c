/* Identity record provisioning tool (#21), host side. Builds the identity
 * record (src/store.h) with the firmware's own src/store.c, against an
 * image of the two identity sectors read from the bridge, so the record is
 * written by the same code and rules as the network record: CRC-32, seq,
 * A/B slots, the older or invalid slot erased and written, magic last.
 *
 *   identity from-backup <internal.bin>
 *       Prints the serial and EUI-64 of the stock configuration in a backup
 *       of the internal flash (tanoclo/patch_ib_firmware/extract_rf_key.js),
 *       and whether it holds the Ethernet MAC (#39) and the auth/token
 *       credential (#59).
 *   identity serial <internal.bin>
 *       Prints only the bridge's serial ("IB" and 10 digits) from a backup
 *       of the internal flash, for registering the bridge in tanoclo; the
 *       serial is on the bridge's label too and is no secret.
 *   identity make <id> <slot_a.bin> <slot_b.bin> <out.bin>
 *       <slot_a.bin>, <slot_b.bin>: the sectors at 0x100000 and 0x101000 as
 *       read from the bridge (4096 bytes each). Prints "sector 0x100000" or
 *       "sector 0x101000" and writes that sector's new contents (4096 bytes)
 *       to <out.bin>; prints "sector none" if the newest record already
 *       holds this identity. Refuses to replace a different valid identity
 *       unless --replace comes first. Adding a MAC or a credential to a
 *       record of the same serial and EUI-64 is no replacement; changing or
 *       removing either is.
 *   identity check <id> <slot_a.bin> <slot_b.bin>
 *       Loads the record as the firmware does (store_id_load()) and exits 0
 *       only if it is valid and holds <id> (MAC and credential included).
 *
 *   <id> is either --backup <internal.bin> (serial, EUI-64 and, if the
 *   backup holds them, the Ethernet MAC and the credential) or --serial <S>
 *   --eui64 <hex> (8 bytes, stored order, 00 1b c5 first; separators ' ',
 *   ':' or '-'), optionally followed by --cred-file <file> (one line, the
 *   credential as 16 bytes in hex; there is no option for it on the command
 *   line); then optionally the Ethernet MAC (#39) as --mac-file <file> (one
 *   line, 6 bytes in hex, so the MAC stays off the command line) or --mac
 *   <hex>. With a credential the record is version 3 (with or without a
 *   MAC), else with a MAC version 2, else version 1 (the firmware then uses
 *   its placeholder MAC and, without a credential, the auth/key login,
 *   src/session.c).
 *
 *   The MAC from the backup: 6 bytes at the configuration page + 0x3a,
 *   taken only if not all 0x00 or 0xFF and unicast and globally
 *   administered (first byte bits 0 and 1 clear); otherwise the record has
 *   no MAC and a "note:" line says so. With --backup, --mac-file or --mac
 *   only fills in a MAC the backup does not have: if the backup has one, a
 *   different MAC given is refused (an equal one is accepted), and no
 *   option overrides that; to store another MAC, name the identity with
 *   --serial and --eui64 instead.
 *
 * Device values (serial, EUI-64, MAC, credential) only pass through files
 * and the terminal: keep every file outside git (CLAUDE.md). The MAC and
 * the credential are printed only with --show. The network key next to
 * them in the backup is never read. */
#include "store.h"

#include "flash_layout.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- The two identity sectors as a NOR flash: programs only clear bits ------- */
#define WIN_BASE FLASH_ID_A
#define WIN_SIZE (2u * FLASH_SECTOR)

static uint8_t  win[WIN_SIZE];
static int      erased = -1; /* sector index erased by the write, -1 none */
static unsigned erases;

static bool in_win(uint32_t addr, size_t n) {
    return addr >= WIN_BASE && n <= WIN_SIZE && addr - WIN_BASE <= WIN_SIZE - n;
}

bool store_port_read(uint32_t addr, uint8_t *dst, size_t n) {
    if (!in_win(addr, n)) {
        return false; /* this tool knows the identity sectors only */
    }
    memcpy(dst, win + (addr - WIN_BASE), n);
    return true;
}

bool store_port_program(uint32_t addr, const uint8_t *src, size_t n) {
    /* The same rules as the chip and src/mx25r.c: within one page, at most
     * STORE_XFER_MAX bytes; and only inside the identity sectors. */
    if (!in_win(addr, n) || n == 0 || n > STORE_XFER_MAX || addr % FLASH_PAGE + n > FLASH_PAGE) {
        fprintf(stderr, "identity: program outside the identity sectors refused\n");
        exit(3);
    }
    for (size_t i = 0; i < n; i++) {
        win[addr - WIN_BASE + i] &= src[i];
    }
    return true;
}

bool store_port_erase(uint32_t addr) {
    if (!in_win(addr, FLASH_SECTOR) || addr % FLASH_SECTOR) {
        fprintf(stderr, "identity: erase outside the identity sectors refused\n");
        exit(3);
    }
    memset(win + (addr - WIN_BASE), 0xFF, FLASH_SECTOR);
    erased = (int)((addr - WIN_BASE) / FLASH_SECTOR);
    erases++;
    return true;
}

/* --- Files --------------------------------------------------------------------- */
static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "identity: %s: %s\n", path, strerror(errno));
        return NULL;
    }
    size_t   cap = 1u << 20, n = 0;
    uint8_t *buf = malloc(cap);
    while (buf) {
        size_t k = fread(buf + n, 1, cap - n, f);
        n += k;
        if (n < cap) {
            break;
        }
        uint8_t *nb = cap <= (64u << 20) ? realloc(buf, cap * 2u) : NULL;
        if (!nb) {
            free(buf);
            buf = NULL;
            break;
        }
        buf = nb;
        cap *= 2u;
    }
    bool err = ferror(f) != 0;
    fclose(f);
    if (!buf || err) {
        fprintf(stderr, "identity: %s: read failed\n", path);
        free(buf);
        return NULL;
    }
    *len = n;
    return buf;
}

static bool load_sector(const char *path, unsigned index) {
    size_t   n;
    uint8_t *b = read_file(path, &n);
    if (!b) {
        return false;
    }
    bool ok = n == FLASH_SECTOR;
    if (ok) {
        memcpy(win + index * FLASH_SECTOR, b, FLASH_SECTOR);
    } else {
        fprintf(stderr, "identity: %s is %zu bytes, want %u (one sector)\n", path, n, FLASH_SECTOR);
    }
    free(b);
    return ok;
}

static bool write_file(const char *path, const uint8_t *p, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "identity: %s: %s\n", path, strerror(errno));
        return false;
    }
    bool ok = fwrite(p, 1, n, f) == n;
    ok      = fclose(f) == 0 && ok;
    if (!ok) {
        fprintf(stderr, "identity: %s: write failed\n", path);
    }
    return ok;
}

/* --- Identity from the backup ---------------------------------------------------- */
/* The stock configuration page in internal flash: marker 42 49 00 00 54 46
 * ("BI..TF") at page start + 6 (0x4006 in the bench unit's dump,
 * docs/hardware.md "Identity"); serial u32 little endian at marker + 8,
 * EUI-64 at page start + 50, 8 bytes in stored order
 * (tanoclo/patch_ib_firmware/extract_rf_key.js:51-71). The serial string is
 * "IB" and the u32 in decimal, zero padded to 10 digits (docs/build.md P4,
 * [I]; tanoclo accepted it on the bench [V]). The key at marker + 12 is
 * skipped. The auth/token credential (TLV 0x0007's value, #59): 16 raw
 * bytes at page start + 0x5a (= EUI_OFF + 0x28, marker + 0x54), no TLV
 * framing; found there verbatim in both of the bench unit's backups, the
 * value the stock bridge sent (docs/design.md "Identity record v3 (#59)"
 * [V]). All 0x00 or all 0xFF there is no credential. */
static const uint8_t marker[6] = {0x42, 0x49, 0x00, 0x00, 0x54, 0x46};
#define MARK_OFF   6u
#define SERIAL_OFF (MARK_OFF + 8u)
#define EUI_OFF    50u
#define MAC_OFF    0x3au
#define CRED_OFF   0x5au
#define PAGE_NEED  (CRED_OFF + STORE_ID_CRED_LEN)
_Static_assert(CRED_OFF == EUI_OFF + 0x28u && CRED_OFF == MARK_OFF + 0x54u,
               "the credential's offset as found (docs/design.md #59)");
_Static_assert(CRED_OFF >= EUI_OFF + 8u, "after the EUI-64");
/* The Ethernet MAC (#39): 6 bytes in wire order (MAADR1 first) directly
 * after the EUI-64, found 2026-12-19 at 0x403a in every stock internal dump
 * of the bench unit, equal to the stock firmware's ENC28J60 MAADR and the
 * address seen in ARP (docs/design.md "Where the MAC comes from" [V]). */
_Static_assert(MAC_OFF == EUI_OFF + 8u, "the MAC's offset as found (docs/design.md #39)");
_Static_assert(MAC_OFF + 6u <= CRED_OFF && MAC_OFF + 6u <= PAGE_NEED, "before the credential");

static bool blank_cred(const uint8_t c[STORE_ID_CRED_LEN]) {
    uint8_t or_all = 0, and_all = 0xFF;
    for (unsigned i = 0; i < STORE_ID_CRED_LEN; i++) {
        or_all |= c[i];
        and_all &= c[i];
    }
    return or_all == 0x00 || and_all == 0xFF;
}

/* What the backup holds at page start + MAC_OFF. */
enum bmac { BMAC_OK, BMAC_BLANK, BMAC_REFUSED };

/* Taken only if it is a unicast, globally administered address (the I/G
 * and U/L bits, bits 0 and 1 of the first octet, clear): a stock bridge's
 * MAC is in tado's OUI. All 0x00 or all 0xFF is an empty or erased field. */
static enum bmac backup_mac(const uint8_t m[6]) {
    uint8_t or_all = 0, and_all = 0xFF;
    for (unsigned i = 0; i < 6u; i++) {
        or_all |= m[i];
        and_all &= m[i];
    }
    if (or_all == 0x00 || and_all == 0xFF) {
        return BMAC_BLANK;
    }
    return (m[0] & 0x03u) == 0 ? BMAC_OK : BMAC_REFUSED;
}

static enum bmac backup_mac_state; /* of the last from_backup() */

static void note_backup_mac(void) {
    if (backup_mac_state == BMAC_BLANK) {
        printf("note: no MAC at the configuration page + 0x3a (blank): a record without one, "
               "the firmware's placeholder MAC\n");
    } else if (backup_mac_state == BMAC_REFUSED) {
        printf("note: the value at the configuration page + 0x3a is no unicast, globally "
               "administered MAC: not used; a record without one, the firmware's placeholder "
               "MAC\n");
    }
}

static bool from_backup(const char *path, struct store_id *out) {
    size_t   n;
    uint8_t *b = read_file(path, &n);
    if (!b) {
        return false;
    }
    unsigned  found = 0;
    bool      agree = true;
    enum bmac state = BMAC_BLANK;
    for (size_t off = MARK_OFF; off + sizeof marker <= n; off++) {
        if (memcmp(b + off, marker, sizeof marker) != 0) {
            continue;
        }
        size_t page = off - MARK_OFF;
        if (page + PAGE_NEED > n) {
            continue;
        }
        const uint8_t *s = b + page + SERIAL_OFF;
        unsigned long v = (unsigned long)s[0] | (unsigned long)s[1] << 8 | (unsigned long)s[2] << 16
                          | (unsigned long)s[3] << 24;
        struct store_id id = {0};
        snprintf(id.serial, sizeof id.serial, "IB%010lu", v);
        memcpy(id.eui64, b + page + EUI_OFF, 8);
        if (!blank_cred(b + page + CRED_OFF)) {
            memcpy(id.cred, b + page + CRED_OFF, STORE_ID_CRED_LEN);
            id.has_cred = true;
        }
        enum bmac st = backup_mac(b + page + MAC_OFF);
        if (st == BMAC_OK) {
            memcpy(id.mac, b + page + MAC_OFF, 6);
            id.has_mac = true;
        }
        if (found == 0) {
            *out  = id;
            state = st;
        } else if (strcmp(out->serial, id.serial) != 0 || memcmp(out->eui64, id.eui64, 8) != 0
                   || out->has_cred != id.has_cred
                   || memcmp(out->cred, id.cred, STORE_ID_CRED_LEN) != 0 || state != st
                   || out->has_mac != id.has_mac || memcmp(out->mac, id.mac, 6) != 0) {
            agree = false;
        }
        memset(&id, 0, sizeof id);
        found++;
    }
    memset(b, 0, n); /* the network key and the credential */
    free(b);
    if (found == 0) {
        fprintf(stderr, "identity: %s: no stock configuration marker (42 49 00 00 54 46)\n", path);
        return false;
    }
    if (!agree) {
        fprintf(stderr, "identity: %s: %u configuration markers that disagree\n", path, found);
        return false;
    }
    if (!store_id_valid(out)) {
        fprintf(stderr,
                "identity: %s: configuration found, but the EUI-64 does not start 00 1b c5\n",
                path);
        memset(out, 0, sizeof *out);
        return false;
    }
    backup_mac_state = state;
    return true;
}

static int hexval(char c) {
    return c >= '0' && c <= '9'   ? c - '0'
           : c >= 'a' && c <= 'f' ? c - 'a' + 10
           : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                  : -1;
}

/* n bytes in hex, separators ' ', ':' or '-' between them. */
static bool parse_hex(const char *s, uint8_t *out, unsigned n) {
    unsigned k = 0;
    while (*s) {
        if (*s == ' ' || *s == ':' || *s == '-') {
            s++;
            continue;
        }
        int hi = hexval(s[0]), lo = s[1] ? hexval(s[1]) : -1;
        if (hi < 0 || lo < 0 || k == n) {
            return false;
        }
        out[k++] = (uint8_t)(hi << 4 | lo);
        s += 2;
    }
    return k == n;
}

/* The MAC file: one line, 6 bytes in hex; white space around it is
 * ignored, anything else is refused. The contents are never echoed. */
static bool mac_from_file(const char *path, uint8_t mac[6]) {
    size_t   n;
    uint8_t *b = read_file(path, &n);
    if (!b) {
        return false;
    }
    char   line[64];
    size_t s = 0, e = n;
    while (s < e && (b[s] == ' ' || b[s] == '\t' || b[s] == '\n' || b[s] == '\r')) {
        s++;
    }
    while (e > s && (b[e - 1] == ' ' || b[e - 1] == '\t' || b[e - 1] == '\n' || b[e - 1] == '\r')) {
        e--;
    }
    bool ok = e - s < sizeof line;
    if (ok) {
        memcpy(line, b + s, e - s);
        line[e - s] = '\0';
        ok          = parse_hex(line, mac, 6);
    }
    memset(line, 0, sizeof line);
    memset(b, 0, n);
    free(b);
    if (!ok) {
        fprintf(stderr, "identity: %s: want one line with the MAC, 6 bytes in hex\n", path);
    }
    return ok;
}

/* The credential file: one line, 16 bytes in hex, as mac_from_file(); a
 * blank value (all 0x00 or all 0xFF) is refused. The contents are never
 * echoed. */
static bool cred_from_file(const char *path, uint8_t cred[STORE_ID_CRED_LEN]) {
    size_t   n;
    uint8_t *b = read_file(path, &n);
    if (!b) {
        return false;
    }
    char   line[128];
    size_t s = 0, e = n;
    while (s < e && (b[s] == ' ' || b[s] == '\t' || b[s] == '\n' || b[s] == '\r')) {
        s++;
    }
    while (e > s && (b[e - 1] == ' ' || b[e - 1] == '\t' || b[e - 1] == '\n' || b[e - 1] == '\r')) {
        e--;
    }
    bool ok = e - s < sizeof line;
    if (ok) {
        memcpy(line, b + s, e - s);
        line[e - s] = '\0';
        ok          = parse_hex(line, cred, STORE_ID_CRED_LEN);
    }
    memset(line, 0, sizeof line);
    memset(b, 0, n);
    free(b);
    if (!ok) {
        fprintf(stderr, "identity: %s: want one line with the credential, 16 bytes in hex\n", path);
    } else if (blank_cred(cred)) {
        fprintf(stderr, "identity: %s: the credential is blank (all 00 or all ff)\n", path);
        ok = false;
    }
    if (!ok) {
        memset(cred, 0, STORE_ID_CRED_LEN);
    }
    return ok;
}

static bool show_secrets; /* --show: print serial, EUI-64, MAC and credential in full */

/* By default only a masked form (serial prefix and length, last EUI-64 byte,
 * whether there is a MAC and a credential) reaches the terminal and logs;
 * the full values need --show. */
static void print_id(const char *what, const struct store_id *id) {
    if (show_secrets) {
        printf("%s serial %s, EUI-64 %02x %02x %02x %02x %02x %02x %02x %02x",
               what,
               id->serial,
               id->eui64[0],
               id->eui64[1],
               id->eui64[2],
               id->eui64[3],
               id->eui64[4],
               id->eui64[5],
               id->eui64[6],
               id->eui64[7]);
        if (id->has_mac) {
            printf(", MAC %02x:%02x:%02x:%02x:%02x:%02x",
                   id->mac[0],
                   id->mac[1],
                   id->mac[2],
                   id->mac[3],
                   id->mac[4],
                   id->mac[5]);
        } else {
            printf(", no MAC");
        }
        if (id->has_cred) {
            printf(", credential");
            for (unsigned i = 0; i < STORE_ID_CRED_LEN; i++) {
                printf(" %02x", id->cred[i]);
            }
            printf("\n");
        } else {
            printf(", no credential\n");
        }
        return;
    }
    printf("%s serial %.2s.. (%u characters), EUI-64 ..:..:..:..:..:..:..:%02x, %s, %s\n",
           what,
           id->serial,
           (unsigned)strlen(id->serial),
           id->eui64[7],
           id->has_mac ? "MAC set" : "no MAC",
           id->has_cred ? "credential set" : "no credential");
}

/* <id>: --backup FILE | --serial S --eui64 HEX [--cred-file FILE], then
 * optionally --mac-file FILE | --mac HEX. Returns the next argv index. */
static int parse_id(int argc, char **argv, int i, struct store_id *id) {
    bool    from_bak = false;
    uint8_t bak_mac[6] = {0};
    if (i + 1 < argc && strcmp(argv[i], "--backup") == 0) {
        if (!from_backup(argv[i + 1], id)) {
            return -1;
        }
        from_bak = true;
        memcpy(bak_mac, id->mac, 6);
        i += 2;
    } else if (i + 3 < argc && strcmp(argv[i], "--serial") == 0
               && strcmp(argv[i + 2], "--eui64") == 0) {
        memset(id, 0, sizeof *id);
        if (strlen(argv[i + 1]) > STORE_ID_SERIAL_MAX) {
            fprintf(stderr, "identity: serial longer than %u characters\n", STORE_ID_SERIAL_MAX);
            return -1;
        }
        strcpy(id->serial, argv[i + 1]);
        if (!parse_hex(argv[i + 3], id->eui64, 8)) {
            fprintf(stderr, "identity: EUI-64 must be 8 bytes in hex\n");
            return -1;
        }
        if (!store_id_valid(id)) {
            fprintf(stderr,
                    "identity: refused: serial must be two capital letters then capital letters "
                    "or digits (IB0123456789), EUI-64 must start 00 1b c5\n");
            return -1;
        }
        i += 4;
        if (i + 1 < argc && strcmp(argv[i], "--cred-file") == 0) {
            if (!cred_from_file(argv[i + 1], id->cred)) {
                return -1;
            }
            id->has_cred = true;
            i += 2;
        }
    } else {
        fprintf(stderr,
                "identity: want --backup FILE or --serial S --eui64 HEX [--cred-file FILE], "
                "then optionally --mac-file FILE or --mac HEX\n");
        return -1;
    }
    if (i + 1 < argc && (strcmp(argv[i], "--mac-file") == 0 || strcmp(argv[i], "--mac") == 0)) {
        bool had_mac = id->has_mac; /* from the backup */
        bool ok      = strcmp(argv[i], "--mac") == 0 ? parse_hex(argv[i + 1], id->mac, 6)
                                                     : mac_from_file(argv[i + 1], id->mac);
        if (!ok) {
            if (strcmp(argv[i], "--mac") == 0) {
                fprintf(stderr, "identity: MAC must be 6 bytes in hex\n");
            }
            return -1;
        }
        id->has_mac = true;
        if (!store_id_valid(id)) {
            fprintf(stderr,
                    "identity: refused: the MAC must be unicast (first byte even) "
                    "and not all zero\n");
            return -1;
        }
        /* The backup's own MAC wins: a different one is refused (values not
         * printed). Another MAC for this identity needs --serial/--eui64. */
        if (had_mac && memcmp(bak_mac, id->mac, 6) != 0) {
            fprintf(stderr,
                    "identity: refused: the MAC given differs from the one in the backup "
                    "(configuration page + 0x3a); drop the option to use the backup's, or "
                    "name the identity with --serial and --eui64 to use another\n");
            return -1;
        }
        i += 2;
    } else if (from_bak) {
        note_backup_mac();
    }
    memset(bak_mac, 0, sizeof bak_mac);
    return i;
}

static bool same_id(const struct store_id *a, const struct store_id *b) {
    return strcmp(a->serial, b->serial) == 0 && memcmp(a->eui64, b->eui64, 8) == 0
           && a->has_mac == b->has_mac && memcmp(a->mac, b->mac, 6) == 0
           && a->has_cred == b->has_cred && memcmp(a->cred, b->cred, STORE_ID_CRED_LEN) == 0;
}

/* Is want have plus a MAC (#39) and/or a credential (#59), with what have
 * already holds kept: version 1 to 2 or 3, version 2 to 3? That is no
 * replacement. The caller has checked !same_id(). */
static bool extends(const struct store_id *have, const struct store_id *want) {
    bool mac_kept  = !have->has_mac || (want->has_mac && memcmp(have->mac, want->mac, 6) == 0);
    bool cred_kept = !have->has_cred
                     || (want->has_cred && memcmp(have->cred, want->cred, STORE_ID_CRED_LEN) == 0);
    return strcmp(have->serial, want->serial) == 0 && memcmp(have->eui64, want->eui64, 8) == 0
           && mac_kept && cred_kept;
}

static int usage(void) {
    fprintf(stderr,
            "usage: identity [--show] from-backup <internal.bin>\n"
            "       identity serial <internal.bin>\n"
            "       identity [--show] make [--replace] <id> <slot_a.bin> <slot_b.bin> <out.bin>\n"
            "       identity [--show] check <id> <slot_a.bin> <slot_b.bin>\n"
            "  --show: print serial, EUI-64, MAC and credential in full (default: masked)\n"
            "  <id>: (--backup <internal.bin> | --serial <S> --eui64 <hex> [--cred-file <file>])\n"
            "        [--mac-file <file> | --mac <hex>]\n");
    return 2;
}

int main(int argc, char **argv) {
    /* --show anywhere on the command line: full values in the output. */
    for (int k = 1; k < argc;) {
        if (strcmp(argv[k], "--show") == 0) {
            show_secrets = true;
            memmove(&argv[k], &argv[k + 1], (size_t)(argc - k) * sizeof *argv);
            argc--;
        } else {
            k++;
        }
    }
    if (argc < 2) {
        return usage();
    }
    struct store_id want, have;
    uint32_t        seq = 0;

    if (strcmp(argv[1], "serial") == 0 && argc == 3) {
        if (!from_backup(argv[2], &want)) {
            return 1;
        }
        printf("%s\n", want.serial);
        return 0;
    }
    if (strcmp(argv[1], "from-backup") == 0 && argc == 3) {
        if (!from_backup(argv[2], &want)) {
            return 1;
        }
        print_id("backup:", &want);
        note_backup_mac();
        if (!want.has_cred) {
            printf("note: no credential at the configuration page + 0x5a (blank): a record "
                   "without one, the auth/key login\n");
        }
        return 0;
    }

    if (strcmp(argv[1], "make") == 0) {
        int  i       = 2;
        bool replace = i < argc && strcmp(argv[i], "--replace") == 0;
        i += replace ? 1 : 0;
        if ((i = parse_id(argc, argv, i, &want)) < 0) {
            return 1;
        }
        if (argc != i + 3) {
            return usage();
        }
        if (!load_sector(argv[i], 0) || !load_sector(argv[i + 1], 1)) {
            return 1;
        }
        uint16_t version = 0;
        if (store_id_load(&have, &seq, &version)) {
            printf(
                "bridge now: record seq %lu, version %u:", (unsigned long)seq, (unsigned)version);
            print_id("", &have);
            if (same_id(&have, &want)) {
                printf("sector none\n");
                return 0;
            }
            if (extends(&have, &want)) {
                printf("adding %s to the same serial and EUI-64 (version %u to %u)\n",
                       want.has_cred && !have.has_cred
                           ? (want.has_mac && !have.has_mac ? "the MAC and the credential"
                                                            : "the credential")
                           : "the MAC",
                       (unsigned)version,
                       want.has_cred ? 3u : 2u);
            } else if (!replace) {
                fprintf(stderr,
                        "identity: the bridge already holds a different valid identity; "
                        "refused without --replace\n");
                return 1;
            }
        }
        if (!store_id_write(&want, &seq) || erases != 1 || erased < 0) {
            fprintf(stderr, "identity: record not built\n");
            return 1;
        }
        /* Read back as the firmware will. */
        if (!store_id_load(&have, &seq, &version) || !same_id(&have, &want)) {
            fprintf(stderr, "identity: record built but does not load back\n");
            return 1;
        }
        if (!write_file(argv[i + 2], win + (unsigned)erased * FLASH_SECTOR, FLASH_SECTOR)) {
            return 1;
        }
        print_id("new record:", &want);
        printf("record seq %lu, version %u\n", (unsigned long)seq, (unsigned)version);
        /* What a firmware that reads only version 1 records (one from
         * before #39, for example the previous image after a rollback, #24)
         * would load from these sectors. */
        uint8_t  p1[STORE_ID_LEN_V1];
        uint32_t s1 = 0;
        bool     v1 = store_slot_load(FLASH_ID_A, STORE_ID_MAGIC, STORE_ID_V1, p1, sizeof p1, &s1);
        if (!v1) {
            printf("note: no version 1 record left: a firmware that reads only version 1 "
                   "finds no identity here\n");
        } else if (s1 != seq) {
            printf("note: a firmware that reads only version 1 finds the version 1 record "
                   "seq %lu\n",
                   (unsigned long)s1);
        }
        /* And one that reads only versions 1 and 2 (from before #59, without
         * the credential's login). */
        uint8_t  p2[STORE_ID_LEN_V2];
        uint32_t s2 = 0;
        bool     v2 = store_slot_load(FLASH_ID_A, STORE_ID_MAGIC, STORE_ID_V2, p2, sizeof p2, &s2);
        if (version == STORE_ID_V3) {
            if (!v1 && !v2) {
                printf("note: no version 1 or 2 record left: a firmware that reads only "
                       "versions 1 and 2 finds no identity here\n");
            } else {
                printf("note: a firmware that reads only versions 1 and 2 finds the version %u "
                       "record seq %lu\n",
                       v2 && (!v1 || s2 > s1) ? 2u : 1u,
                       (unsigned long)(v2 && (!v1 || s2 > s1) ? s2 : s1));
            }
        }
        printf("sector 0x%06x\n", (unsigned)(WIN_BASE + (unsigned)erased * FLASH_SECTOR));
        return 0;
    }

    if (strcmp(argv[1], "check") == 0) {
        int i = parse_id(argc, argv, 2, &want);
        if (i < 0) {
            return 1;
        }
        if (argc != i + 2) {
            return usage();
        }
        if (!load_sector(argv[i], 0) || !load_sector(argv[i + 1], 1)) {
            return 1;
        }
        uint16_t version = 0;
        if (!store_id_load(&have, &seq, &version)) {
            fprintf(stderr, "identity: no valid identity record\n");
            return 1;
        }
        printf("record seq %lu, version %u\n", (unsigned long)seq, (unsigned)version);
        print_id("bridge:", &have);
        if (!same_id(&have, &want)) {
            fprintf(stderr, "identity: the record holds a different identity\n");
            return 1;
        }
        printf("identity record OK\n");
        return 0;
    }
    return usage();
}
