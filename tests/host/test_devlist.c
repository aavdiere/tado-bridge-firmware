/* Host tests for the device list record (#61): src/store.c
 * store_devlist_*() against a NOR flash model with power cuts, failing
 * programs and erases, and bit flips, and src/devlist.c, the list in RAM,
 * its binding to the network, its write policy and the hand-over to the
 * net task. Checked: the record's bytes; nothing is written when a boot
 * would already load the list; after a cut at any step a boot loads the
 * old list or the new one, never anything else; a list for another
 * network is never used; nothing outside the two device list sectors is
 * ever erased or programmed, and only while the device list area is
 * selected; no byte is programmed twice without an erase. */
#include "devlist.h"
#include "store.h"

#include "flash_layout.h"

#include "test.h"

#include <stdint.h>
#include <stdlib.h>

/* --- Flash model -------------------------------------------------------------- */
static uint8_t mem[FLASH_SIZE];

enum fail { FAIL_NONE, FAIL_NOTHING, FAIL_PARTIAL, FAIL_SILENT };

static struct {
    bool     area;       /* the device list area in force */
    long     cut_in;     /* program/erase steps until the cut; 0: none */
    bool     dead;       /* power gone: everything fails until reboot() */
    unsigned prog_fail;  /* enum fail, every program */
    unsigned erase_fail; /* enum fail, every erase */
    unsigned area_calls;
    unsigned programs, erases, ops;
    uint32_t rnd;
    /* A frame handled inside flash work (src/mx25r.h: the driver serves the
     * radio between its status polls) may call devlist_heard(): the next
     * program first hears this address. */
    const uint8_t *heard_in_write;
} fm;

static uint32_t rnd(void) {
    uint32_t x = fm.rnd ? fm.rnd : 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    fm.rnd = x;
    return x;
}

void devlist_port_area(bool on) {
    CHECK(on != fm.area); /* selected for one write or erase, then the default again */
    fm.area = on;
    fm.area_calls++;
}

static bool in_devlist(uint32_t addr, size_t n) {
    return addr >= FLASH_DEVLIST_BEGIN && n <= FLASH_DEVLIST_END - addr;
}

static bool cut_now(void) {
    fm.ops++;
    if (fm.cut_in > 0 && --fm.cut_in == 0) {
        fm.dead = true;
        return true;
    }
    return false;
}

/* The reads of the slot at rd.at that go wrong: rd.fail of them after rd.from. The
 * chip gives no error: a byte is not what was written. */
static struct {
    uint32_t at;
    unsigned from, fail, n;
} rd;

bool store_port_read(uint32_t addr, uint8_t *dst, size_t n) {
    CHECK(addr < FLASH_SIZE && n <= FLASH_SIZE - addr);
    if (fm.dead) {
        return false;
    }
    memcpy(dst, mem + addr, n);
    if (addr >= rd.at && addr - rd.at < FLASH_SECTOR && n != 0u) {
        unsigned k = rd.n++;
        if (k >= rd.from && k - rd.from < rd.fail) {
            dst[n / 2u] ^= 0x10u;
        }
    }
    return true;
}

bool store_port_program(uint32_t addr, const uint8_t *src, size_t n) {
    /* The driver's guard (the device list area only while selected) and
     * its page rule. */
    CHECK(fm.area && in_devlist(addr, n));
    CHECK(n >= 1 && n <= STORE_XFER_MAX && addr % FLASH_PAGE + n <= FLASH_PAGE);
    if (fm.dead) {
        return false;
    }
    if (fm.heard_in_write) {
        const uint8_t *a  = fm.heard_in_write;
        fm.heard_in_write = NULL;
        devlist_heard(a, false);
    }
    for (size_t i = 0; i < n; i++) {
        CHECK_EQ(mem[addr + i], 0xFF); /* never programmed twice without an erase */
    }
    fm.programs++;
    if (fm.prog_fail != FAIL_NONE) {
        fm.ops++;
        for (size_t i = 0; fm.prog_fail != FAIL_NOTHING && i < n; i++) {
            mem[addr + i] &= (uint8_t)(src[i] | rnd());
        }
        if (fm.prog_fail == FAIL_SILENT) {
            for (size_t j = 0, i = rnd() % n; j < n; j++, i = (i + 1u) % n) {
                unsigned zeros = ~(unsigned)src[i] & 0xFFu;
                if (zeros) {
                    mem[addr + i] |= (uint8_t)(zeros & (0u - zeros));
                    break;
                }
            }
        }
        return fm.prog_fail == FAIL_SILENT;
    }
    if (cut_now()) {
        size_t k = rnd() % (n + 1u);
        for (size_t i = 0; i < k; i++) {
            mem[addr + i] &= src[i];
        }
        if (k < n) {
            mem[addr + k] &= (uint8_t)(src[k] | rnd());
        }
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        mem[addr + i] &= src[i];
    }
    return true;
}

bool store_port_erase(uint32_t addr) {
    CHECK(fm.area && in_devlist(addr, FLASH_SECTOR));
    CHECK_EQ(addr % FLASH_SECTOR, 0);
    if (fm.dead) {
        return false;
    }
    fm.erases++;
    if (fm.erase_fail != FAIL_NONE) {
        fm.ops++;
        for (uint32_t i = 0; fm.erase_fail != FAIL_NOTHING && i < FLASH_SECTOR; i++) {
            mem[addr + i] |= (uint8_t)rnd();
        }
        if (fm.erase_fail == FAIL_SILENT) {
            mem[addr + rnd() % FLASH_SECTOR] &= 0x7F;
        }
        return fm.erase_fail == FAIL_SILENT;
    }
    if (cut_now()) {
        for (uint32_t i = 0; i < FLASH_SECTOR; i++) {
            switch (rnd() % 4u) {
                case 0:
                    mem[addr + i] = 0xFF;
                    break;
                case 1:
                    mem[addr + i] |= (uint8_t)rnd();
                    break;
                case 2:
                    mem[addr + i] &= (uint8_t)rnd();
                    break;
                default:
                    break;
            }
        }
        return false;
    }
    memset(mem + addr, 0xFF, FLASH_SECTOR);
    return true;
}

static void reboot(void) {
    fm.dead      = false;
    fm.cut_in    = 0;
    fm.prog_fail = fm.erase_fail = FAIL_NONE;
}

/* Noise everywhere but the device list sectors, which are blank (the
 * bench unit's stock image, docs/design.md #37 notes). */
static void flash_fresh(void) {
    for (uint32_t a = 0; a < FLASH_SIZE; a++) {
        mem[a] = (uint8_t)rnd();
    }
    memset(mem + FLASH_DEVLIST_A, 0xFF, 2u * FLASH_SECTOR);
    fm.area = false;
}

static uint32_t outside_sum(void) {
    uint32_t h = 2166136261u;
    for (uint32_t a = 0; a < FLASH_SIZE; a++) {
        if (a < FLASH_DEVLIST_BEGIN || a >= FLASH_DEVLIST_END) {
            h = (h ^ mem[a]) * 16777619u;
        }
    }
    return h;
}

/* --- Helpers ------------------------------------------------------------------ */
/* A list for network `net` with n devices made from `dev`. */
static struct store_devlist mk(uint8_t net, unsigned n, uint8_t dev) {
    struct store_devlist l;
    memset(&l, 0, sizeof l);
    for (unsigned i = 0; i < STORE_DEVLIST_ID; i++) {
        l.net_id[i] = (uint8_t)(net * 37u + i);
    }
    l.n = (uint8_t)n;
    for (unsigned i = 0; i < n; i++) {
        l.iid[i][0] = 0x02;
        l.iid[i][1] = 0x1B;
        l.iid[i][2] = 0xC5;
        l.iid[i][3] = dev;
        l.iid[i][4] = (uint8_t)(i * 7u);
        l.iid[i][5] = 0x00;
        l.iid[i][6] = (uint8_t)(dev ^ 0x5Au);
        l.iid[i][7] = (uint8_t)i;
    }
    return l;
}

static bool same(const struct store_devlist *a, const struct store_devlist *b) {
    return memcmp(a, b, sizeof *a) == 0;
}

static const struct store_devlist NONE = {{0}, 0, {0}, {{0}}};

/* store_devlist_save() as src/devlist.c runs it: in its area. */
static bool save(const struct store_devlist *l, bool *wrote, uint32_t *seq) {
    devlist_port_area(true);
    bool ok = store_devlist_save(l, l->n, wrote, seq);
    devlist_port_area(false);
    return ok;
}

/* What a boot loads: the list, none (all zero) if there is no valid record. */
static struct store_devlist boot_load(bool *found, uint32_t *seq) {
    struct store_devlist l;
    memset(&l, 0xAA, sizeof l);
    *found = store_devlist_load(&l, seq);
    if (!*found) {
        CHECK(same(&l, &NONE));
    }
    return l;
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

#define TOTAL (STORE_REC_HDR + STORE_DEVLIST_LEN + 4u) /* 540 */

/* --- store.c ------------------------------------------------------------------ */
/* The bytes of a record, as docs/design.md describes them. */
static void test_format(void) {
    fm.rnd = 1;
    flash_fresh();
    reboot();
    uint32_t             sum = outside_sum(), seq = 0;
    bool                 wrote;
    struct store_devlist l = mk(1, 3, 9);
    CHECK(save(&l, &wrote, &seq));
    CHECK(wrote);
    CHECK_EQ(seq, 1);
    const uint8_t *r = mem + FLASH_DEVLIST_A;
    CHECK_EQ(le32(r), 0x314C5644u);
    CHECK_MEM(r, "DVL1", 4);
    CHECK_EQ(r[4] | r[5] << 8, 1);   /* version */
    CHECK_EQ(r[6] | r[7] << 8, 524); /* payload length */
    CHECK_EQ(le32(r + 8), 1);        /* seq */
    CHECK_MEM(r + 12, l.net_id, 8);
    CHECK_EQ(r[20], 3); /* devices */
    CHECK(r[21] == 0 && r[22] == 0 && r[23] == 0);
    CHECK_MEM(r + 24, l.iid, 3u * 8u);
    for (unsigned i = 24u + 3u * 8u; i < 12u + 524u; i++) {
        CHECK_EQ(r[i], 0); /* zero after the devices */
    }
    CHECK_EQ(le32(r + 536), store_crc32(r, 536));
    for (unsigned i = TOTAL; i < FLASH_SECTOR; i++) {
        CHECK_EQ(r[i], 0xFF);
    }
    for (unsigned i = 0; i < FLASH_SECTOR; i++) {
        CHECK_EQ(mem[FLASH_DEVLIST_B + i], 0xFF); /* slot B untouched */
    }
    CHECK_EQ(outside_sum(), sum);
    /* The payload is the struct, byte for byte. */
    CHECK_MEM(r + 12, &l, sizeof l);
    /* A full list, next in slot B; the older one stays. */
    struct store_devlist f = mk(1, STORE_DEVLIST_MAX, 10);
    CHECK(save(&f, &wrote, &seq) && wrote && seq == 2);
    CHECK_MEM(mem + FLASH_DEVLIST_B + 12, &f, sizeof f);
    CHECK_EQ(mem[FLASH_DEVLIST_B + 20], 64);
    CHECK_EQ(le32(mem + FLASH_DEVLIST_A + 8), 1);
    bool                 found;
    struct store_devlist got = boot_load(&found, &seq);
    CHECK(found && seq == 2 && same(&got, &f));
    CHECK_EQ(outside_sum(), sum);
}

static void test_valid(void) {
    struct store_devlist l = mk(2, STORE_DEVLIST_MAX, 1);
    CHECK(store_devlist_valid(&l));
    CHECK(store_devlist_valid(&NONE));
    l.n = STORE_DEVLIST_MAX + 1u;
    CHECK(!store_devlist_valid(&l));
    l   = mk(2, 5, 1);
    l.n = 4; /* the fifth device after the count */
    CHECK(!store_devlist_valid(&l));
    l        = mk(2, 5, 1);
    l.rsv[1] = 1;
    CHECK(!store_devlist_valid(&l));
    l = mk(2, 5, 1);
    memcpy(l.iid[3], l.iid[1], 8); /* twice */
    CHECK(!store_devlist_valid(&l));
    l           = mk(2, 5, 1);
    l.iid[2][2] = 0xC4; /* not a tado device's */
    CHECK(!store_devlist_valid(&l));
    static const uint8_t tado[8] = {0x02, 0x1B, 0xC5, 0, 0, 0, 0, 0};
    static const uint8_t ul[8]   = {0x00, 0x1B, 0xC5, 0, 1, 2, 3, 4}; /* U/L bit not flipped */
    CHECK(store_devlist_entry_ok(tado));
    CHECK(!store_devlist_entry_ok(ul));

    /* Refused before any flash access: too many, a repeat, a stranger. */
    flash_fresh();
    reboot();
    unsigned ops   = fm.programs + fm.erases;
    bool     wrote = true;
    uint32_t seq   = 0;
    l              = mk(2, STORE_DEVLIST_MAX, 1);
    devlist_port_area(true);
    CHECK(!store_devlist_save(&l, STORE_DEVLIST_MAX + 1u, &wrote, &seq));
    devlist_port_area(false);
    CHECK(!wrote);
    l = mk(2, 5, 1);
    memcpy(l.iid[4], l.iid[0], 8);
    CHECK(!save(&l, &wrote, &seq) && !wrote);
    l           = mk(2, 5, 1);
    l.iid[0][0] = 0;
    CHECK(!save(&l, &wrote, &seq) && !wrote);
    CHECK_EQ(fm.programs + fm.erases, ops);

    /* Only the first n entries and net_id are read: what follows, the
     * count field and the reserved bytes of the source do not matter. */
    flash_fresh();
    reboot();
    struct store_devlist src = mk(3, 6, 2), want = mk(3, 4, 2), got;
    src.n      = 99;
    src.rsv[0] = 7;
    devlist_port_area(true);
    CHECK(store_devlist_save(&src, 4, &wrote, &seq) && wrote);
    devlist_port_area(false);
    bool found;
    got = boot_load(&found, &seq);
    CHECK(found && same(&got, &want));
}

/* Wear: a write only when what a boot would load changes. */
static void test_save_wear(void) {
    fm.rnd = 2;
    flash_fresh();
    reboot();
    uint32_t             seq = 0, sum = outside_sum();
    bool                 wrote = true, found;
    unsigned             ops = fm.programs + fm.erases, e0 = fm.erases;
    struct store_devlist e1 = mk(1, 0, 0), a = mk(1, 2, 3), b = mk(1, 3, 3), got;
    CHECK(save(&e1, &wrote, &seq) && !wrote); /* empty on a blank flash */
    CHECK_EQ(fm.programs + fm.erases, ops);
    CHECK(save(&a, &wrote, &seq) && wrote && seq == 1);
    ops = fm.programs + fm.erases;
    CHECK(save(&a, &wrote, &seq) && !wrote); /* the same again */
    CHECK_EQ(fm.programs + fm.erases, ops);
    CHECK(save(&b, &wrote, &seq) && wrote && seq == 2); /* one device more */
    got = boot_load(&found, &seq);
    CHECK(found && seq == 2 && same(&got, &b));
    /* The same devices for another network: a new record. */
    struct store_devlist c = mk(2, 3, 3);
    CHECK(save(&c, &wrote, &seq) && wrote && seq == 3);
    /* Empty for a network the newest record is not for: nothing. */
    ops = fm.programs + fm.erases;
    CHECK(save(&e1, &wrote, &seq) && !wrote);
    CHECK_EQ(fm.programs + fm.erases, ops);
    /* Empty for the network the newest record lists devices of: written
     * (src/devlist.c never asks for it, but a boot must load what was
     * asked). */
    struct store_devlist e2 = mk(2, 0, 0);
    CHECK(save(&e2, &wrote, &seq) && wrote && seq == 4);
    got = boot_load(&found, &seq);
    CHECK(found && seq == 4 && same(&got, &e2));
    ops = fm.programs + fm.erases;
    CHECK(save(&e2, &wrote, &seq) && !wrote); /* and then nothing again */
    CHECK_EQ(fm.programs + fm.erases, ops);
    /* The order matters: the record holds the devices as listed. */
    struct store_devlist d = mk(2, 2, 4), d2 = d;
    memcpy(d2.iid[0], d.iid[1], 8);
    memcpy(d2.iid[1], d.iid[0], 8);
    CHECK(save(&d, &wrote, &seq) && wrote);
    CHECK(save(&d2, &wrote, &seq) && wrote);
    got = boot_load(&found, &seq);
    CHECK(found && same(&got, &d2));
    CHECK_EQ(outside_sum(), sum);
    /* Wear bound: one erase per write that changes something. */
    CHECK_EQ(fm.erases, e0 + 6u);
}

/* A record written straight into the model. */
static void plant(uint32_t addr, uint16_t version, const uint8_t *p, uint16_t len, uint32_t seq) {
    static uint8_t r[FLASH_SECTOR];
    memset(mem + addr, 0xFF, FLASH_SECTOR);
    static const uint8_t magic[4] = {'D', 'V', 'L', '1'};
    memcpy(r, magic, 4);
    r[4] = (uint8_t)version;
    r[5] = (uint8_t)(version >> 8);
    r[6] = (uint8_t)len;
    r[7] = (uint8_t)(len >> 8);
    for (unsigned i = 0; i < 4; i++) {
        r[8 + i] = (uint8_t)(seq >> (8u * i));
    }
    memcpy(r + STORE_REC_HDR, p, len);
    uint32_t crc = store_crc32(r, STORE_REC_HDR + len);
    for (unsigned i = 0; i < 4; i++) {
        r[STORE_REC_HDR + len + i] = (uint8_t)(crc >> (8u * i));
    }
    memcpy(mem + addr, r, STORE_REC_HDR + len + 4u);
}

/* What loads and what does not. */
static void test_load_rules(void) {
    fm.rnd = 3;
    flash_fresh();
    reboot();
    uint32_t             seq = 0;
    bool                 found, wrote;
    struct store_devlist a = mk(1, 5, 7), b = mk(1, 6, 7), got, p;

    /* Noise in both slots (another firmware's data): no list ... */
    for (uint32_t i = 0; i < 2u * FLASH_SECTOR; i++) {
        mem[FLASH_DEVLIST_A + i] = (uint8_t)rnd();
    }
    got = boot_load(&found, &seq);
    CHECK(!found);
    /* ... and a save goes in over it. */
    CHECK(save(&a, &wrote, &seq) && wrote);
    got = boot_load(&found, &seq);
    CHECK(found && same(&got, &a));

    /* Highest seq wins, slot A on equal seq. */
    plant(FLASH_DEVLIST_A, 1, (const uint8_t *)&a, STORE_DEVLIST_LEN, 9);
    plant(FLASH_DEVLIST_B, 1, (const uint8_t *)&b, STORE_DEVLIST_LEN, 10);
    got = boot_load(&found, &seq);
    CHECK(found && seq == 10 && same(&got, &b));
    plant(FLASH_DEVLIST_B, 1, (const uint8_t *)&b, STORE_DEVLIST_LEN, 9);
    got = boot_load(&found, &seq);
    CHECK(found && seq == 9 && same(&got, &a));
    /* A save next to two equal seqs goes to slot B, above both. */
    struct store_devlist c = mk(1, 7, 7);
    CHECK(save(&c, &wrote, &seq) && wrote && seq == 10);
    CHECK_EQ(le32(mem + FLASH_DEVLIST_A + 8), 9);
    got = boot_load(&found, &seq);
    CHECK(found && seq == 10 && same(&got, &c));

    /* Another version or length under the same magic is not this record:
     * the other slot's is used. */
    plant(FLASH_DEVLIST_A, 1, (const uint8_t *)&a, STORE_DEVLIST_LEN, 9);
    plant(FLASH_DEVLIST_B, 2, (const uint8_t *)&b, STORE_DEVLIST_LEN, 20);
    got = boot_load(&found, &seq);
    CHECK(found && seq == 9 && same(&got, &a));
    plant(FLASH_DEVLIST_B, 1, (const uint8_t *)&b, STORE_DEVLIST_LEN - 8u, 20);
    got = boot_load(&found, &seq);
    CHECK(found && seq == 9 && same(&got, &a));

    /* A newest record with a good CRC but a payload refused: no list; the
     * older is not used in its place. */
    for (unsigned k = 0; k < 6; k++) {
        p = b;
        if (k == 0) {
            p.n = STORE_DEVLIST_MAX + 1u;
        } else if (k == 1) {
            p.rsv[2] = 0x80;
        } else if (k == 2) {
            p.iid[p.n][7] = 1; /* a byte after the devices */
        } else if (k == 3) {
            memcpy(p.iid[5], p.iid[0], 8); /* twice */
        } else if (k == 4) {
            p.iid[1][1] = 0x1A; /* not tado's */
        } else {
            p.n--; /* the last device after the count */
        }
        plant(FLASH_DEVLIST_B, 1, (const uint8_t *)&p, STORE_DEVLIST_LEN, 20);
        got = boot_load(&found, &seq);
        CHECK(!found);
    }

    /* One flipped bit anywhere in the newest record: the older one. */
    plant(FLASH_DEVLIST_A, 1, (const uint8_t *)&a, STORE_DEVLIST_LEN, 9);
    for (unsigned bit = 0; bit < TOTAL * 8u; bit++) {
        plant(FLASH_DEVLIST_B, 1, (const uint8_t *)&b, STORE_DEVLIST_LEN, 10);
        mem[FLASH_DEVLIST_B + bit / 8u] ^= (uint8_t)(1u << (bit % 8u));
        got = boot_load(&found, &seq);
        CHECK(found && seq == 9 && same(&got, &a));
    }
    /* ... and in a single record: none. */
    memset(mem + FLASH_DEVLIST_A, 0xFF, FLASH_SECTOR);
    for (unsigned byte = 0; byte < TOTAL; byte++) {
        plant(FLASH_DEVLIST_B, 1, (const uint8_t *)&b, STORE_DEVLIST_LEN, 10);
        mem[FLASH_DEVLIST_B + byte] ^= 0x10u;
        got = boot_load(&found, &seq);
        CHECK(!found);
    }
    /* A flipped bit in the newest makes a save of the same list write it
     * again (a boot would not load it). */
    plant(FLASH_DEVLIST_B, 1, (const uint8_t *)&b, STORE_DEVLIST_LEN, 10);
    mem[FLASH_DEVLIST_B + 100] ^= 0x01u;
    CHECK(save(&b, &wrote, &seq) && wrote);
    got = boot_load(&found, &seq);
    CHECK(found && same(&got, &b));
}

/* Reads that fail at a boot. */
static void test_reads_fail(void) {
    fm.rnd = 4;
    flash_fresh();
    reboot();
    struct store_devlist a = mk(1, 5, 7), b = mk(1, 6, 7), got;
    uint32_t             seq;
    bool                 found, wrote;
    plant(FLASH_DEVLIST_A, STORE_DEVLIST_VERSION, (const uint8_t *)&a, STORE_DEVLIST_LEN, 9);
    plant(FLASH_DEVLIST_B, STORE_DEVLIST_VERSION, (const uint8_t *)&b, STORE_DEVLIST_LEN, 10);
    memset(&rd, 0, sizeof rd);
    rd.at = FLASH_DEVLIST_B;
    got   = boot_load(&found, &seq);
    CHECK(found && seq == 10 && rd.n > 4u && rd.n % 2u == 0);
    const unsigned reads = rd.n; /* the newest is read twice */

    /* Any one of them: the newest all the same, and also when it is alone. */
    for (unsigned alone = 0; alone < 2u; alone++) {
        for (unsigned k = 0; k < reads; k++) {
            rd.from = k;
            rd.fail = 1;
            rd.n    = 0;
            got     = boot_load(&found, &seq);
            CHECK(found && seq == 10 && same(&got, &b));
        }
        memset(mem + FLASH_DEVLIST_A, 0xFF, FLASH_SECTOR);
    }
    /* All from any one on: the older one, or none if there is no other. The
     * next save goes above the newest once that can be read again. */
    plant(FLASH_DEVLIST_A, STORE_DEVLIST_VERSION, (const uint8_t *)&a, STORE_DEVLIST_LEN, 9);
    rd.fail = 1000000u;
    for (unsigned k = 0; k < reads; k++) {
        rd.from = k;
        rd.n    = 0;
        got     = boot_load(&found, &seq);
        CHECK(found && seq == 9 && same(&got, &a));
    }
    memset(mem + FLASH_DEVLIST_A, 0xFF, FLASH_SECTOR);
    rd.from = rd.n = 0;
    got            = boot_load(&found, &seq);
    CHECK(!found);
    memset(&rd, 0, sizeof rd);
    plant(FLASH_DEVLIST_A, STORE_DEVLIST_VERSION, (const uint8_t *)&a, STORE_DEVLIST_LEN, 9);
    CHECK(save(&a, &wrote, &seq) && wrote && seq == 11);
}

/* Steps (programs + erases) of one uncut save. */
static unsigned steps_of_save(const struct store_devlist *l) {
    unsigned before = fm.ops;
    bool     wrote;
    uint32_t seq;
    CHECK(save(l, &wrote, &seq) && wrote);
    return fm.ops - before;
}

/* A cut at every step of a save, from no, one and two records, 8 tears
 * each. */
static void test_cuts(void) {
    unsigned cases = 0;
    for (unsigned history = 0; history < 3; history++) {
        for (unsigned k = 1;; k++) {
            bool past_end = false;
            for (unsigned seed = 0; seed < 8 && !past_end; seed++) {
                fm.rnd = seed * 7919u + k * 31u + history + 1u;
                flash_fresh();
                reboot();
                uint32_t             sum = outside_sum(), seq = 0, old_seq = 0;
                struct store_devlist old = NONE;
                struct store_devlist neu = mk(1, (seed & 1u) ? STORE_DEVLIST_MAX : 1u, 40);
                bool                 wrote;
                for (unsigned h = 0; h < history; h++) {
                    old = mk(1, h + 1u, (uint8_t)(50u + h));
                    CHECK(save(&old, &wrote, &seq) && wrote);
                    old_seq = seq;
                }
                fm.cut_in = k;
                bool ok   = save(&neu, &wrote, &seq);
                if (fm.cut_in != 0) {
                    CHECK(ok); /* fewer than k steps: uncut */
                    past_end  = true;
                    fm.cut_in = 0;
                    continue;
                }
                CHECK(!ok && wrote);
                cases++;
                reboot();
                bool                 found;
                struct store_devlist got = boot_load(&found, &seq);
                bool is_old = history == 0 ? !found : found && seq == old_seq && same(&got, &old);
                bool is_new = found && seq == old_seq + 1u && same(&got, &neu);
                CHECK(is_old || is_new);
                /* And it works on after the cut. */
                struct store_devlist next = mk(1, 9, 60);
                CHECK(save(&next, &wrote, &seq) && wrote);
                got = boot_load(&found, &seq);
                CHECK(found && same(&got, &next));
                CHECK_EQ(outside_sum(), sum);
            }
            if (past_end) {
                break;
            }
        }
    }
    printf("test_devlist: save cut at every step: %u cases\n", cases);
    flash_fresh();
    reboot();
    struct store_devlist l = mk(1, STORE_DEVLIST_MAX, 1);
    unsigned             n = steps_of_save(&l);
    /* One erase and ten programs: the 536 bytes after the magic in chunks
     * of at most 64 that never cross a page (four in the first page, four
     * in the second, one in the third), then the magic. */
    CHECK_EQ(n, 11);
    CHECK_EQ(cases, 3u * 8u * n);
}

/* Programs and erases that fail with the power on. */
static void test_failing(void) {
    for (unsigned what = 0; what < 2; what++) {
        for (unsigned f = FAIL_NOTHING; f <= FAIL_SILENT; f++) {
            fm.rnd = 100u + f + what * 7u;
            flash_fresh();
            reboot();
            struct store_devlist a = mk(1, 4, 70), b = mk(1, 5, 70), got;
            bool                 wrote, found;
            uint32_t             seq = 0;
            CHECK(save(&a, &wrote, &seq) && wrote);
            if (what == 0) {
                fm.prog_fail = f;
            } else {
                fm.erase_fail = f;
            }
            CHECK(!save(&b, &wrote, &seq));
            CHECK(wrote);
            reboot();
            got = boot_load(&found, &seq);
            CHECK(found && seq == 1 && same(&got, &a));
            CHECK(save(&b, &wrote, &seq) && wrote);
            got = boot_load(&found, &seq);
            CHECK(found && same(&got, &b));
        }
    }
}

/* The erase (factory reset): both slots blank, nothing else touched; a
 * cut or a failure leaves at most one record, which a list for a new
 * network replaces. */
static void test_erase(void) {
    fm.rnd = 9;
    flash_fresh();
    reboot();
    uint32_t             sum = outside_sum(), seq = 0;
    bool                 wrote, found;
    struct store_devlist a = mk(1, 3, 1), b = mk(1, 4, 1), got;
    CHECK(save(&a, &wrote, &seq) && save(&b, &wrote, &seq));
    devlist_port_area(true);
    CHECK(store_devlist_erase());
    devlist_port_area(false);
    for (unsigned i = 0; i < 2u * FLASH_SECTOR; i++) {
        CHECK_EQ(mem[FLASH_DEVLIST_A + i], 0xFF);
    }
    got = boot_load(&found, &seq);
    CHECK(!found);
    CHECK_EQ(outside_sum(), sum);
    /* A failing first erase: the second still runs. */
    CHECK(save(&a, &wrote, &seq) && save(&b, &wrote, &seq));
    fm.erase_fail = FAIL_NOTHING;
    unsigned e0   = fm.erases;
    devlist_port_area(true);
    CHECK(!store_devlist_erase());
    devlist_port_area(false);
    CHECK_EQ(fm.erases, e0 + 2u);
    reboot();
    /* A cut in either erase: whatever is left is the old network's, and a
     * new network's list goes in over it. */
    for (unsigned k = 1; k <= 2; k++) {
        for (unsigned seed = 0; seed < 8; seed++) {
            fm.rnd = 300u + seed + k;
            flash_fresh();
            reboot();
            CHECK(save(&a, &wrote, &seq) && save(&b, &wrote, &seq));
            fm.cut_in = k;
            devlist_port_area(true);
            CHECK(!store_devlist_erase());
            devlist_port_area(false);
            reboot();
            got = boot_load(&found, &seq);
            CHECK(!found || same(&got, &a) || same(&got, &b));
            struct store_devlist c = mk(2, 1, 2);
            CHECK(save(&c, &wrote, &seq) && wrote);
            got = boot_load(&found, &seq);
            CHECK(found && same(&got, &c));
        }
    }
}

/* --- devlist.c ---------------------------------------------------------------- */
#include "mbedtls/sha256.h"

/* fe80:: plus a tado device's interface identifier. */
static void ip(uint8_t a[16], uint8_t seed, unsigned i) {
    memset(a, 0, 16);
    a[0]  = 0xFE;
    a[1]  = 0x80;
    a[8]  = 0x02;
    a[9]  = 0x1B;
    a[10] = 0xC5;
    a[11] = seed;
    a[12] = (uint8_t)(i >> 8);
    a[13] = (uint8_t)i;
    a[14] = 0x77;
    a[15] = (uint8_t)(i * 3u);
}

static const uint8_t KEY_A[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
static const uint8_t KEY_B[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 17};

static void test_net_id(void) {
    uint8_t a[8], a2[8], b[8], p[8], c[8];
    devlist_net_id(0xABCD, 16, KEY_A, a);
    devlist_net_id(0xABCD, 16, KEY_A, a2);
    devlist_net_id(0xABCD, 16, KEY_B, b);
    devlist_net_id(0xABCE, 16, KEY_A, p);
    devlist_net_id(0xABCD, 10, KEY_A, c);
    CHECK_MEM(a, a2, 8);
    CHECK(memcmp(a, b, 8) != 0 && memcmp(a, p, 8) != 0 && memcmp(a, c, 8) != 0);
    /* SHA-256 of the tag, PAN (LE), channel and key, cut to 8 bytes. */
    static const char tag[] = "tado-bridge device list v1";
    uint8_t           in[sizeof tag - 1u + 19u], h[32];
    memcpy(in, tag, sizeof tag - 1u);
    in[sizeof tag - 1u]      = 0xCD;
    in[sizeof tag - 1u + 1u] = 0xAB;
    in[sizeof tag - 1u + 2u] = 16;
    memcpy(in + sizeof tag + 2u, KEY_A, 16);
    CHECK_EQ(mbedtls_sha256(in, sizeof in, h, 0), 0);
    CHECK_MEM(a, h, 8);
}

/* Before devlist_boot(): nothing works and nothing is due. Must run first. */
static void test_module_before_boot(void) {
    uint8_t  iid[8], a[16];
    unsigned n;
    uint32_t seq;
    CHECK(!devlist_ready());
    CHECK_EQ(devlist_count(), 0);
    CHECK(!devlist_entry(0, iid));
    ip(a, 1, 1);
    devlist_heard(a, true); /* not bound: ignored */
    CHECK(!devlist_due(0, false) && !devlist_due(DEVLIST_GAP_MS, false));
    CHECK_EQ(devlist_run(DEVLIST_GAP_MS, false, &n, &seq), DEVLIST_RUN_IDLE);
}

/* The list the net task sees equals want (count, entries in order). */
static void check_net_view(const struct store_devlist *want) {
    CHECK(devlist_ready());
    CHECK_EQ(devlist_count(), want->n);
    for (unsigned i = 0; i < want->n; i++) {
        uint8_t iid[8];
        CHECK(devlist_entry(i, iid));
        CHECK_MEM(iid, want->iid[i], 8);
    }
    uint8_t iid[8];
    CHECK(!devlist_entry(want->n, iid));
}

static void boot(bool flash_ok, uint32_t t, struct devlist_boot_info *info) {
    reboot();
    devlist_boot(flash_ok, t, info);
}

static void test_module(void) {
    fm.rnd = 11;
    flash_fresh();
    reboot();
    uint32_t                 sum = outside_sum(), seq = 0, t = 5000u;
    unsigned                 n = 0;
    bool                     found;
    struct devlist_boot_info info;
    struct devlist_state     st;
    uint8_t                  ida[8], idb[8], idc[8], a[16];
    struct store_devlist     got, want;
    devlist_net_id(0xABCD, 16, KEY_A, ida);
    devlist_net_id(0xABCD, 16, KEY_B, idb);
    devlist_net_id(0xABCD, 16, KEY_A, idc);
    idc[0] ^= 0x80u;

    /* No record: an empty list for the network; nothing due. */
    boot(true, t, &info);
    CHECK(info.flash && !info.found && info.n == 0);
    CHECK_EQ(devlist_bind(ida), DEVLIST_BIND_NONE);
    CHECK_EQ(devlist_bind(ida), DEVLIST_BIND_SAME);
    devlist_publish();
    memset(&want, 0, sizeof want);
    check_net_view(&want);
    CHECK(!devlist_due(t + DEVLIST_GAP_MS, false));

    /* A device pairs: written at the next quiet moment. */
    ip(a, 1, 0);
    devlist_heard(a, true);
    want.n = 1;
    memcpy(want.iid[0], a + 8, 8);
    check_net_view(&want);
    CHECK(devlist_due(t, false));
    unsigned ops = fm.programs + fm.erases;
    CHECK_EQ(devlist_run(t, false, &n, &seq), DEVLIST_RUN_WRITTEN);
    CHECK(n == 1 && seq == 1);
    CHECK_EQ(fm.programs + fm.erases - ops, 11);
    CHECK(!fm.area);
    CHECK(!devlist_due(t + DEVLIST_GAP_MS, false));
    got = boot_load(&found, &seq);
    memcpy(want.net_id, ida, 8);
    CHECK(found && same(&got, &want));
    /* Heard again (paired or not): nothing new. */
    devlist_heard(a, false);
    devlist_heard(a, true);
    CHECK_EQ(devlist_count(), 1);
    CHECK(!devlist_due(t + DEVLIST_GAP_MS, false));

    /* A device first heard by an uplink waits for the gap after the last
     * write. */
    ip(a, 1, 1);
    devlist_heard(a, false);
    CHECK_EQ(devlist_count(), 2);
    CHECK(!devlist_due(t + 10u, false));
    CHECK(!devlist_due(t + DEVLIST_GAP_MS - 1u, false));
    CHECK_EQ(devlist_run(t + DEVLIST_GAP_MS - 1u, false, &n, &seq), DEVLIST_RUN_IDLE);
    /* ... and a second one in the gap goes into the same write. */
    ip(a, 1, 2);
    devlist_heard(a, false);
    CHECK(devlist_due(t + DEVLIST_GAP_MS, false));
    /* While a pairing exchange goes on, the gap's write waits until it is
     * over (fw-reviewer L1 of #61): not due, and a run writes nothing. */
    CHECK(!devlist_due(t + DEVLIST_GAP_MS, true));
    CHECK(!devlist_due(t + 3u * DEVLIST_GAP_MS, true));
    CHECK_EQ(devlist_run(t + DEVLIST_GAP_MS, true, &n, &seq), DEVLIST_RUN_IDLE);
    CHECK(n == 0 && seq == 0);
    t += DEVLIST_GAP_MS;
    CHECK_EQ(devlist_run(t, false, &n, &seq), DEVLIST_RUN_WRITTEN);
    CHECK(n == 3 && seq == 2);
    /* A pairing within the gap after that write: at once all the same,
     * also while (another) exchange goes on. */
    ip(a, 1, 3);
    devlist_heard(a, true);
    CHECK(devlist_due(t + 5u, false));
    CHECK(devlist_due(t + 5u, true));
    CHECK_EQ(devlist_run(t + 5u, true, &n, &seq), DEVLIST_RUN_WRITTEN);
    CHECK(n == 4 && seq == 3);
    got = boot_load(&found, &seq);
    CHECK(found && got.n == 4 && memcmp(got.net_id, ida, 8) == 0);

    /* Not added: another prefix, not a tado device, before a bind. */
    uint8_t g[16];
    ip(g, 1, 9);
    g[7] = 1; /* fe80:0:0:1::/64 */
    devlist_heard(g, true);
    ip(g, 1, 9);
    g[8] = 0x00; /* U/L bit not flipped: not an EUI-64-derived tado identifier */
    devlist_heard(g, true);
    CHECK_EQ(devlist_count(), 4);

    /* Reboot: the same network takes the record's devices, in order. */
    want = got;
    boot(true, t, &info);
    CHECK(info.found && info.n == 4 && info.seq == 3);
    ip(a, 1, 50);
    devlist_heard(a, true); /* before the bind: ignored */
    CHECK_EQ(devlist_bind(ida), DEVLIST_BIND_LOADED);
    check_net_view(&want);
    devlist_state(&st);
    CHECK(st.bound && st.n == 4 && st.saved == 4 && st.refused == 0);
    CHECK(!devlist_due(t + DEVLIST_GAP_MS, false)); /* the flash holds it */
    /* The first device heard after the boot waits for the gap from the
     * boot, across the clock's wrap. */
    boot(true, UINT32_MAX - 100u, &info);
    CHECK_EQ(devlist_bind(ida), DEVLIST_BIND_LOADED);
    ip(a, 1, 4);
    devlist_heard(a, false);
    CHECK(!devlist_due(DEVLIST_GAP_MS - 102u, false));
    CHECK(devlist_due(DEVLIST_GAP_MS - 101u, false));
    CHECK_EQ(devlist_run(DEVLIST_GAP_MS - 101u, false, &n, &seq), DEVLIST_RUN_WRITTEN);
    CHECK(n == 5 && seq == 4);

    /* Another network (another key): the record is not used, the list is
     * empty, and its first write replaces the record. */
    t = 1000u;
    boot(true, t, &info);
    CHECK(info.found && info.n == 5);
    CHECK_EQ(devlist_bind(idb), DEVLIST_BIND_OTHER);
    memset(&want, 0, sizeof want);
    check_net_view(&want);
    CHECK(!devlist_due(t + DEVLIST_GAP_MS, false));
    ip(a, 2, 0);
    devlist_heard(a, true);
    CHECK_EQ(devlist_run(t, false, &n, &seq), DEVLIST_RUN_WRITTEN);
    CHECK(n == 1 && seq == 5);
    got = boot_load(&found, &seq);
    CHECK(found && got.n == 1 && memcmp(got.net_id, idb, 8) == 0);
    /* ... and the first network's devices do not come back with it. */
    boot(true, t, &info);
    CHECK_EQ(devlist_bind(ida), DEVLIST_BIND_OTHER);
    CHECK_EQ(devlist_count(), 0);
    /* A value that differs in one bit is another network too. */
    boot(true, t, &info);
    CHECK_EQ(devlist_bind(idc), DEVLIST_BIND_OTHER);

    /* A new network after the boot (network_create()): the list loaded
     * for the old one is not taken, and the list empties. */
    boot(true, t, &info);
    CHECK_EQ(devlist_bind(idb), DEVLIST_BIND_LOADED);
    CHECK_EQ(devlist_count(), 1);
    CHECK_EQ(devlist_bind(ida), DEVLIST_BIND_OTHER);
    CHECK_EQ(devlist_count(), 0);
    uint8_t iid[8];
    CHECK(!devlist_entry(0, iid));
    CHECK_EQ(devlist_bind(idb), DEVLIST_BIND_OTHER); /* and never back */
    CHECK_EQ(devlist_count(), 0);

    /* No flash: a list in RAM only, never due, no flash access. */
    ops = fm.programs + fm.erases;
    boot(false, t, &info);
    CHECK(!info.flash && !info.found);
    CHECK_EQ(devlist_bind(ida), DEVLIST_BIND_NONE);
    ip(a, 3, 0);
    devlist_heard(a, true);
    CHECK_EQ(devlist_count(), 1);
    CHECK(!devlist_due(t, false) && !devlist_due(t + DEVLIST_GAP_MS, false));
    CHECK_EQ(devlist_run(t + DEVLIST_GAP_MS, false, &n, &seq), DEVLIST_RUN_IDLE);
    CHECK_EQ(fm.programs + fm.erases, ops);
    CHECK_EQ(outside_sum(), sum);
    CHECK(!fm.area);
}

/* Several devices pairing in one window (#62): each PAIRED is written at
 * the next quiet moment, one write each, also while the next device's
 * exchange goes on; a boot loads them all. */
static void test_module_several_paired(void) {
    fm.rnd = 13;
    flash_fresh();
    struct devlist_boot_info info;
    uint8_t                  id[8], a[16];
    uint32_t                 t = 100u, seq;
    unsigned                 n;
    bool                     found;
    devlist_net_id(0xABCD, 16, KEY_A, id);
    boot(true, t, &info);
    CHECK_EQ(devlist_bind(id), DEVLIST_BIND_NONE);
    devlist_publish();
    for (unsigned i = 0; i < 5u; i++) {
        ip(a, 6, i);
        CHECK(devlist_room(a));
        devlist_heard(a, true);
        CHECK(devlist_due(t + i, true));
        CHECK_EQ(devlist_run(t + i, true, &n, &seq), DEVLIST_RUN_WRITTEN);
        CHECK(n == i + 1u && seq == i + 1u);
        CHECK(!devlist_due(t + i, true));
    }
    struct store_devlist got = boot_load(&found, &seq);
    CHECK(found && got.n == 5 && seq == 5);
    ip(a, 6, 4);
    CHECK_MEM(got.iid[4], a + 8, 8);
}

/* 64 devices (owner decision 2026-12-10): the 65th is not listed and
 * counted; the full list is written and loads. */
static void test_module_full(void) {
    fm.rnd = 12;
    flash_fresh();
    struct devlist_boot_info info;
    struct devlist_state     st;
    uint8_t                  id[8], a[16];
    uint32_t                 t = 100u, seq;
    unsigned                 n;
    bool                     found;
    devlist_net_id(0xABCD, 16, KEY_A, id);
    boot(true, t, &info);
    ip(a, 4, 0);
    CHECK(devlist_room(a)); /* not bound yet: nothing to protect */
    CHECK_EQ(devlist_bind(id), DEVLIST_BIND_NONE);
    devlist_publish();
    /* Room for a joiner's beacon (#62): until the list is full. */
    for (unsigned i = 0; i < STORE_DEVLIST_MAX; i++) {
        ip(a, 4, i);
        CHECK(devlist_room(a));
        devlist_heard(a, false);
    }
    CHECK_EQ(devlist_count(), 64);
    ip(a, 4, 64);
    CHECK(!devlist_room(a)); /* a 65th device: no beacon */
    ip(a, 4, 0);
    CHECK(devlist_room(a)); /* a listed one may pair again */
    ip(a, 4, 63);
    CHECK(devlist_room(a));
    ip(a, 4, 64);
    devlist_heard(a, true);
    devlist_heard(a, false);
    ip(a, 4, 3);
    devlist_heard(a, false); /* listed: not refused */
    devlist_state(&st);
    CHECK(st.n == 64 && st.refused == 2);
    CHECK_EQ(devlist_count(), 64);
    CHECK(!devlist_due(t + 1u, false)); /* the 65th paired, but is not listed: no write at once */
    CHECK_EQ(devlist_run(t + DEVLIST_GAP_MS, false, &n, &seq), DEVLIST_RUN_WRITTEN);
    CHECK_EQ(n, 64);
    struct store_devlist got = boot_load(&found, &seq);
    CHECK(found && got.n == 64);
    ip(a, 4, 63);
    CHECK_MEM(got.iid[63], a + 8, 8);
    boot(true, t, &info);
    CHECK(info.found && info.n == 64);
    CHECK_EQ(devlist_bind(id), DEVLIST_BIND_LOADED);
    CHECK_EQ(devlist_count(), 64);
    devlist_state(&st);
    CHECK_EQ(st.refused, 0); /* counted per boot */
}

/* Failures and the flash work around a write. */
static void test_module_writes(void) {
    fm.rnd = 13;
    flash_fresh();
    reboot();
    struct devlist_boot_info info;
    uint8_t                  id[8], a[16], b[16];
    uint32_t                 t = 100u, seq;
    unsigned                 n;
    bool                     found;
    devlist_net_id(0xABCD, 16, KEY_B, id);
    boot(true, t, &info);
    CHECK_EQ(devlist_bind(id), DEVLIST_BIND_NONE);

    /* A failing write: FAILED; even a paired device waits for the gap. */
    ip(a, 5, 0);
    devlist_heard(a, true);
    fm.prog_fail = FAIL_PARTIAL;
    CHECK_EQ(devlist_run(t, false, &n, &seq), DEVLIST_RUN_FAILED);
    CHECK(!fm.area);
    fm.prog_fail = FAIL_NONE;
    ip(b, 5, 1);
    devlist_heard(b, true);
    CHECK(!devlist_due(t + 1u, false));
    CHECK(!devlist_due(t + DEVLIST_GAP_MS - 1u, false));
    CHECK(devlist_due(t + DEVLIST_GAP_MS, false));
    t += DEVLIST_GAP_MS;
    CHECK_EQ(devlist_run(t, false, &n, &seq), DEVLIST_RUN_WRITTEN);
    CHECK_EQ(n, 2);
    /* After a success, a pairing is written at once again. */
    ip(a, 5, 2);
    devlist_heard(a, true);
    CHECK(devlist_due(t + 1u, false));
    CHECK_EQ(devlist_run(t + 1u, false, &n, &seq), DEVLIST_RUN_WRITTEN);
    CHECK_EQ(n, 3);

    /* A device heard during a write (a frame handled inside flash work):
     * the write finishes with the list as it was; the new device is
     * written later, after the gap, not lost. */
    ip(a, 5, 3);
    devlist_heard(a, true);
    ip(b, 5, 4);
    fm.heard_in_write = b;
    CHECK_EQ(devlist_run(t + 2u, false, &n, &seq), DEVLIST_RUN_WRITTEN);
    CHECK(fm.heard_in_write == NULL);
    CHECK_EQ(n, 4);
    CHECK_EQ(devlist_count(), 5);
    struct store_devlist got = boot_load(&found, &seq);
    CHECK(found && got.n == 4);
    CHECK(!devlist_due(t + 3u, false));
    CHECK(devlist_due(t + 2u + DEVLIST_GAP_MS, false));
    t += 2u + DEVLIST_GAP_MS;
    CHECK_EQ(devlist_run(t, false, &n, &seq), DEVLIST_RUN_WRITTEN);
    CHECK_EQ(n, 5);
    got = boot_load(&found, &seq);
    CHECK(found && got.n == 5);
    CHECK_MEM(got.iid[4], b + 8, 8);
    /* ... and a pairing heard during a write is written at once after it. */
    ip(a, 5, 5);
    devlist_heard(a, false);
    ip(b, 5, 6);
    t += DEVLIST_GAP_MS;
    fm.heard_in_write = NULL;
    CHECK_EQ(devlist_run(t, false, &n, &seq), DEVLIST_RUN_WRITTEN);
    devlist_heard(b, true);
    CHECK(devlist_due(t + 1u, false));

    /* A device not yet written is lost by a reboot; the next boot loads
     * the record as written, and the device comes back by its uplink. */
    boot(true, t, &info);
    CHECK_EQ(info.n, 6);
    CHECK_EQ(devlist_bind(id), DEVLIST_BIND_LOADED);
    CHECK_EQ(devlist_count(), 6);

    /* The factory reset: both slots blank, nothing added or due after. */
    uint32_t sum = outside_sum();
    CHECK(devlist_erase());
    CHECK(!fm.area);
    for (unsigned i = 0; i < 2u * FLASH_SECTOR; i++) {
        CHECK_EQ(mem[FLASH_DEVLIST_A + i], 0xFF);
    }
    ip(a, 5, 7);
    devlist_heard(a, true);
    CHECK(!devlist_due(t, false) && !devlist_due(t + DEVLIST_GAP_MS, false));
    CHECK_EQ(devlist_run(t + DEVLIST_GAP_MS, false, &n, &seq), DEVLIST_RUN_IDLE);
    CHECK_EQ(devlist_bind(id), DEVLIST_BIND_OTHER); /* even a bind does not bring it back */
    devlist_heard(a, true);
    CHECK(!devlist_due(t, false));
    CHECK_EQ(outside_sum(), sum);
    /* The next boot: no record. */
    boot(true, t, &info);
    CHECK(!info.found);
    CHECK_EQ(devlist_bind(id), DEVLIST_BIND_NONE);
    /* A failing erase is reported. */
    fm.erase_fail = FAIL_NOTHING;
    CHECK(!devlist_erase());
    CHECK(!fm.area);
}

/* #62 review L3: a joiner is listed when its d/pair goes (devlist_take()),
 * so the 64-device check of the next beacon counts it even if its 2.04 is
 * lost: a device handed the key always holds an entry, and a later joiner
 * cannot take the slot of one whose 2.04 comes late. */
static void test_module_take(void) {
    fm.rnd = 14;
    flash_fresh();
    struct devlist_boot_info info;
    struct devlist_state     st;
    uint8_t                  id[8], a[16], b[16];
    uint32_t                 t = 100u, seq;
    unsigned                 n;
    devlist_net_id(0xABCD, 16, KEY_A, id);
    boot(true, t, &info);
    ip(a, 7, 0);
    CHECK(devlist_take(a)); /* not bound: nothing listed, nothing refused */
    CHECK_EQ(devlist_count(), 0);
    CHECK_EQ(devlist_bind(id), DEVLIST_BIND_NONE);
    devlist_publish();
    for (unsigned i = 0; i < STORE_DEVLIST_MAX - 1u; i++) {
        ip(a, 7, i);
        devlist_heard(a, false);
    }
    t += DEVLIST_GAP_MS;
    CHECK_EQ(devlist_run(t, false, &n, &seq), DEVLIST_RUN_WRITTEN);
    CHECK_EQ(n, 63);

    /* A: beacon (room), d/pair (listed now: 64), its 2.04 lost. */
    ip(a, 7, 100);
    ip(b, 7, 101);
    CHECK(devlist_room(a));
    CHECK(devlist_take(a));
    CHECK_EQ(devlist_count(), 64);
    CHECK(devlist_take(a)); /* its next d/pair: already listed */
    CHECK_EQ(devlist_count(), 64);
    /* Not paired yet: no write during the exchange, nor at once after it. */
    CHECK(!devlist_due(t + 1u, true) && !devlist_due(t + 1u, false));
    /* B, the next joiner: no beacon; a d/pair for it would not go. */
    CHECK(!devlist_room(b));
    CHECK(!devlist_take(b));
    devlist_state(&st);
    CHECK(st.n == 64 && st.refused == 1);
    /* A's late 2.04: no new entry, nothing refused, its write due at once
     * (also while another exchange goes on). */
    devlist_heard(a, true);
    devlist_state(&st);
    CHECK(st.n == 64 && st.refused == 1);
    CHECK(devlist_due(t + 2u, true));
    CHECK_EQ(devlist_run(t + 2u, true, &n, &seq), DEVLIST_RUN_WRITTEN);
    CHECK_EQ(n, 64);
    CHECK(!devlist_due(t + 2u, true));
    /* B's 2.04 can no longer come (it got no key); were it heard, it is
     * refused as before, and A keeps its entry. */
    devlist_heard(b, true);
    devlist_state(&st);
    CHECK(st.n == 64 && st.refused == 2);
    bool                 found;
    struct store_devlist got = boot_load(&found, &seq);
    CHECK(found && got.n == 64);
    CHECK_MEM(got.iid[63], a + 8, 8);

    /* A d/pair whose 2.04 never comes: the entry is written with the next
     * uplink-heard write, after the gap and outside an exchange. */
    flash_fresh();
    boot(true, t, &info);
    CHECK_EQ(devlist_bind(id), DEVLIST_BIND_NONE);
    devlist_publish();
    CHECK(devlist_take(a));
    CHECK(!devlist_due(t + DEVLIST_GAP_MS - 1u, false));
    CHECK(!devlist_due(t + DEVLIST_GAP_MS, true));
    CHECK(devlist_due(t + DEVLIST_GAP_MS, false));
    /* A device first heard by an uplink that then pairs: due at once. */
    ip(b, 7, 102);
    devlist_heard(b, false);
    CHECK(!devlist_due(t + 1u, true));
    devlist_heard(b, true);
    CHECK(devlist_due(t + 1u, true));
    CHECK_EQ(devlist_run(t + 1u, true, &n, &seq), DEVLIST_RUN_WRITTEN);
    CHECK_EQ(n, 2);
}

int main(void) {
    test_module_before_boot();
    test_net_id();
    test_valid();
    test_format();
    test_save_wear();
    test_load_rules();
    test_reads_fail();
    test_cuts();
    test_failing();
    test_erase();
    test_module();
    test_module_full();
    test_module_several_paired();
    test_module_take();
    test_module_writes();
    return TEST_REPORT(TEST_NAME);
}
