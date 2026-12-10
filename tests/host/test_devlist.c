/* Host tests for the device list record (#61): src/store.c
 * store_devlist_*() against a NOR flash model with power cuts, failing
 * programs and erases, and bit flips. Checked: the record's bytes; nothing
 * is written when a boot would already load the list; after a cut at any
 * step a boot loads the old list or the new one, never anything else;
 * nothing outside the two device list sectors is ever erased or
 * programmed, and only while the device list area is selected; no byte is
 * programmed twice without an erase. */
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
} fm;

static uint32_t rnd(void) {
    uint32_t x = fm.rnd ? fm.rnd : 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    fm.rnd = x;
    return x;
}

static void area(bool on) {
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

bool store_port_read(uint32_t addr, uint8_t *dst, size_t n) {
    CHECK(addr < FLASH_SIZE && n <= FLASH_SIZE - addr);
    if (fm.dead) {
        return false;
    }
    memcpy(dst, mem + addr, n);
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
    area(true);
    bool ok = store_devlist_save(l, l->n, wrote, seq);
    area(false);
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
    area(true);
    CHECK(!store_devlist_save(&l, STORE_DEVLIST_MAX + 1u, &wrote, &seq));
    area(false);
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
    area(true);
    CHECK(store_devlist_save(&src, 4, &wrote, &seq) && wrote);
    area(false);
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
    area(true);
    CHECK(store_devlist_erase());
    area(false);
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
    area(true);
    CHECK(!store_devlist_erase());
    area(false);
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
            area(true);
            CHECK(!store_devlist_erase());
            area(false);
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

int main(void) {
    test_valid();
    test_format();
    test_save_wear();
    test_load_rules();
    test_cuts();
    test_failing();
    test_erase();
    return TEST_REPORT(TEST_NAME);
}
