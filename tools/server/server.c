/* Server record provisioning tool (#93), host side. Builds the server
 * record (src/store.h store_srv_*) with the firmware's own src/store.c,
 * against an image of the two server record sectors read from the bridge,
 * so the record is written by the same code and rules as the firmware's
 * records: CRC-32, seq, A/B slots, the older or invalid slot erased and
 * written, magic last.
 *
 *   server-record make <host> <port> <ca.der> <slot_a.bin> <slot_b.bin> <out.bin>
 *       <slot_a.bin>, <slot_b.bin>: the sectors at 0x10C000 and 0x10D000 as
 *       read from the bridge (4096 bytes each). Prints "sector 0x10C000" or
 *       "sector 0x10D000" and writes that sector's new contents (4096
 *       bytes) to <out.bin>; prints "sector none" if the newest record
 *       already holds exactly this server.
 *   server-record check <host> <port> <ca.der> <slot_a.bin> <slot_b.bin>
 *       Loads the record as the firmware does (store_srv_load()) and exits
 *       0 only if it is valid and holds exactly this server.
 *   server-record show <slot_a.bin> <slot_b.bin>
 *       What the firmware would find: "record none", "record damaged" or
 *       "record seq N: host:port, CA n bytes, CRC-32 x"; then "erase" and
 *       the sectors that are not blank, the newest last (the order
 *       provision.sh --erase writes them in, so a cut erase leaves the
 *       newest record, never an older one).
 *
 *   <ca.der>: one X.509 certificate in DER (provision.sh converts and
 *   checks a PEM file with openssl first). Nothing here is secret. */
#include "store.h"

#include "flash_layout.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- The two server record sectors as a NOR flash: programs only clear bits -- */
#define WIN_BASE FLASH_SRV_A
#define WIN_SIZE (2u * FLASH_SECTOR)

static uint8_t win[WIN_SIZE];
static int     erased = -1; /* sector index erased by the write, -1 none */

static bool in_win(uint32_t addr, size_t n) {
    return addr >= WIN_BASE && n <= WIN_SIZE && addr - WIN_BASE <= WIN_SIZE - n;
}

bool store_port_read(uint32_t addr, uint8_t *dst, size_t n) {
    if (!in_win(addr, n)) {
        return false; /* this tool knows the server record sectors only */
    }
    memcpy(dst, win + (addr - WIN_BASE), n);
    return true;
}

bool store_port_program(uint32_t addr, const uint8_t *src, size_t n) {
    /* The same rules as the chip and src/mx25r.c: within one page, at most
     * STORE_XFER_MAX bytes; and only inside the server record sectors. */
    if (!in_win(addr, n) || n == 0 || n > STORE_XFER_MAX || addr % FLASH_PAGE + n > FLASH_PAGE) {
        fprintf(stderr, "server-record: program outside the server record sectors refused\n");
        exit(3);
    }
    for (size_t i = 0; i < n; i++) {
        win[addr - WIN_BASE + i] &= src[i];
    }
    return true;
}

bool store_port_erase(uint32_t addr) {
    if (!in_win(addr, FLASH_SECTOR) || addr % FLASH_SECTOR) {
        fprintf(stderr, "server-record: erase outside the server record sectors refused\n");
        exit(3);
    }
    memset(win + (addr - WIN_BASE), 0xFF, FLASH_SECTOR);
    erased = (int)((addr - WIN_BASE) / FLASH_SECTOR);
    return true;
}

/* --- Files ------------------------------------------------------------------- */
/* At most max bytes; *len what was read. False if the file is larger. */
static bool read_file(const char *path, uint8_t *buf, size_t max, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "server-record: %s: %s\n", path, strerror(errno));
        return false;
    }
    size_t n    = fread(buf, 1, max, f);
    int    more = fgetc(f);
    bool   err  = ferror(f) != 0;
    fclose(f);
    if (err) {
        fprintf(stderr, "server-record: %s: read failed\n", path);
        return false;
    }
    if (more != EOF) {
        fprintf(stderr, "server-record: %s: larger than %zu bytes\n", path, max);
        return false;
    }
    *len = n;
    return true;
}

static bool load_sector(const char *path, unsigned index) {
    size_t n = 0;
    if (!read_file(path, win + index * FLASH_SECTOR, FLASH_SECTOR, &n)) {
        return false;
    }
    if (n != FLASH_SECTOR) {
        fprintf(stderr,
                "server-record: %s is %zu bytes, want %u (one sector)\n",
                path,
                n,
                FLASH_SECTOR);
        return false;
    }
    return true;
}

static bool write_file(const char *path, const uint8_t *p, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "server-record: %s: %s\n", path, strerror(errno));
        return false;
    }
    bool ok = fwrite(p, 1, n, f) == n;
    ok      = fclose(f) == 0 && ok;
    if (!ok) {
        fprintf(stderr, "server-record: %s: write failed\n", path);
    }
    return ok;
}

/* --- The record from the command line ------------------------------------------- */
static bool
parse_server(const char *host, const char *port, const char *ca_path, struct store_srv *s) {
    memset(s, 0, sizeof *s);
    if (strlen(host) > STORE_SRV_HOST_MAX) {
        fprintf(stderr,
                "server-record: host '%s' is %zu characters, at most %u\n",
                host,
                strlen(host),
                STORE_SRV_HOST_MAX);
        return false;
    }
    memcpy(s->host, host, strlen(host));
    if (!store_srv_host_ok(s->host)) {
        fprintf(stderr,
                "server-record: host '%s' refused: a DNS name (letters, digits, hyphens, dots; "
                "RFC 1123) or an IPv4 address, at most %u characters\n",
                host,
                STORE_SRV_HOST_MAX);
        return false;
    }
    char         *end = NULL;
    unsigned long p   = strtoul(port, &end, 10);
    if (*port == '\0' || *end != '\0' || p == 0 || p > 65535) {
        fprintf(stderr, "server-record: port '%s' refused: 1 to 65535\n", port);
        return false;
    }
    s->port  = (uint16_t)p;
    size_t n = 0;
    if (!read_file(ca_path, s->ca, STORE_SRV_CA_MAX, &n)) {
        fprintf(stderr,
                "server-record: the CA must be one DER certificate of at most %u bytes\n",
                STORE_SRV_CA_MAX);
        return false;
    }
    s->ca_len = (uint16_t)n;
    if (!store_srv_ca_shape_ok(s->ca, n)) {
        fprintf(stderr,
                "server-record: %s is not one DER certificate (%zu bytes; a SEQUENCE of %u to "
                "%u bytes)\n",
                ca_path,
                n,
                STORE_SRV_CA_MIN,
                STORE_SRV_CA_MAX);
        return false;
    }
    if (!store_srv_valid(s)) {
        fprintf(stderr, "server-record: record refused\n");
        return false;
    }
    return true;
}

static void print_record(const char *what, const struct store_srv *s, uint32_t seq) {
    printf("%s seq %lu: %s:%u, CA %u bytes, CRC-32 %08lx\n",
           what,
           (unsigned long)seq,
           s->host,
           (unsigned)s->port,
           (unsigned)s->ca_len,
           (unsigned long)store_crc32(s->ca, s->ca_len));
}

/* --- Commands ---------------------------------------------------------------------- */
static int cmd_make(char **a) {
    struct store_srv want, cur;
    uint32_t         seq = 0;
    if (!parse_server(a[0], a[1], a[2], &want) || !load_sector(a[3], 0) || !load_sector(a[4], 1)) {
        return 1;
    }
    enum store_srv_result r = store_srv_load(&cur, &seq);
    if (r == STORE_SRV_OK) {
        print_record("current record:", &cur, seq);
        if (memcmp(&cur, &want, sizeof cur) == 0) {
            printf("sector none\n");
            return 0;
        }
    } else {
        printf("current record: %s\n", r == STORE_SRV_NONE ? "none" : "damaged or not ours");
    }
    erased = -1;
    if (!store_srv_write(&want, &seq) || erased < 0) {
        fprintf(stderr, "server-record: write into the sector image failed\n");
        return 1;
    }
    unsigned idx = (unsigned)erased;
    printf("sector 0x%06lX\n", (unsigned long)(WIN_BASE + idx * FLASH_SECTOR));
    print_record("new record:", &want, seq);
    return write_file(a[5], win + idx * FLASH_SECTOR, FLASH_SECTOR) ? 0 : 1;
}

static int cmd_check(char **a) {
    struct store_srv want, got;
    uint32_t         seq = 0;
    if (!parse_server(a[0], a[1], a[2], &want) || !load_sector(a[3], 0) || !load_sector(a[4], 1)) {
        return 1;
    }
    if (store_srv_load(&got, &seq) != STORE_SRV_OK) {
        fprintf(stderr, "server-record: no valid server record\n");
        return 1;
    }
    if (memcmp(&got, &want, sizeof got) != 0) {
        print_record("server-record: the record holds another server:", &got, seq);
        return 1;
    }
    print_record("server record OK,", &got, seq);
    return 0;
}

static bool blank(unsigned idx) {
    for (uint32_t i = 0; i < FLASH_SECTOR; i++) {
        if (win[idx * FLASH_SECTOR + i] != 0xFF) {
            return false;
        }
    }
    return true;
}

static int cmd_show(char **a) {
    struct store_srv got;
    uint32_t         seq = 0;
    if (!load_sector(a[0], 0) || !load_sector(a[1], 1)) {
        return 1;
    }
    enum store_srv_result r = store_srv_load(&got, &seq);
    if (r == STORE_SRV_OK) {
        print_record("record", &got, seq);
    } else {
        printf("record %s\n", r == STORE_SRV_NONE ? "none" : "damaged");
    }
    /* The newest slot last: the one holding the record's seq (slot A on
     * equal seqs, as the load takes A then). */
    unsigned newest = 0;
    if (r == STORE_SRV_OK) {
        uint32_t sb = (uint32_t)win[FLASH_SECTOR + 8] | (uint32_t)win[FLASH_SECTOR + 9] << 8
                      | (uint32_t)win[FLASH_SECTOR + 10] << 16
                      | (uint32_t)win[FLASH_SECTOR + 11] << 24;
        uint32_t sa = (uint32_t)win[8] | (uint32_t)win[9] << 8 | (uint32_t)win[10] << 16
                      | (uint32_t)win[11] << 24;
        newest      = sb == seq && sa != seq ? 1u : 0u;
    }
    printf("erase");
    for (unsigned k = 0; k < 2; k++) {
        unsigned idx = k == 0 ? 1u - newest : newest;
        if (!blank(idx)) {
            printf(" 0x%06lX", (unsigned long)(WIN_BASE + idx * FLASH_SECTOR));
        }
    }
    printf("\n");
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 8 && strcmp(argv[1], "make") == 0) {
        return cmd_make(argv + 2);
    }
    if (argc == 7 && strcmp(argv[1], "check") == 0) {
        return cmd_check(argv + 2);
    }
    if (argc == 4 && strcmp(argv[1], "show") == 0) {
        return cmd_show(argv + 2);
    }
    fprintf(stderr,
            "usage: server-record make <host> <port> <ca.der> <slot_a.bin> <slot_b.bin> <out.bin>\n"
            "       server-record check <host> <port> <ca.der> <slot_a.bin> <slot_b.bin>\n"
            "       server-record show <slot_a.bin> <slot_b.bin>\n");
    return 2;
}
