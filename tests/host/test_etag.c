/* Host tests for the config ETag record (#59): src/store.c store_etag_*()
 * against a NOR flash model with power cuts, failing programs and erases,
 * and src/etag.c, the hand-over between the net task and the radio task
 * with its write gap. Checked: the record's bytes; nothing is written when
 * the flash already holds the value; after a cut at any step a boot loads
 * the old ETag or the new one, never anything else; nothing outside the
 * two ETag sectors is ever erased or programmed, and only while the ETag
 * area is selected; no byte is programmed twice without an erase. */
#include "etag.h"
#include "store.h"

#include "flash_layout.h"

#include "test.h"

#include <stdint.h>
#include <stdlib.h>

/* --- Flash model -------------------------------------------------------------- */
static uint8_t mem[FLASH_SIZE];

enum fail { FAIL_NONE, FAIL_NOTHING, FAIL_PARTIAL, FAIL_SILENT };

static struct {
    bool     area;       /* etag_port_area(true) in force */
    long     cut_in;     /* program/erase steps until the cut; 0: none */
    bool     dead;       /* power gone: everything fails until reboot() */
    unsigned prog_fail;  /* enum fail, every program */
    unsigned erase_fail; /* enum fail, every erase */
    unsigned area_calls; /* etag_port_area() calls */
    unsigned programs, erases, ops;
    uint32_t rnd;
    /* The net task's turn while the radio task waits on a program cycle
     * (src/mx25r.h: the driver gives the CPU away between status polls):
     * the next program first sets this value with etag_set(). */
    const struct store_etag *net_sets;
} fm;

static uint32_t rnd(void) {
    uint32_t x = fm.rnd ? fm.rnd : 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    fm.rnd = x;
    return x;
}

void etag_port_area(bool etag) {
    CHECK(etag != fm.area); /* selected for one write, then the default again */
    fm.area = etag;
    fm.area_calls++;
}

static bool in_etag(uint32_t addr, size_t n) {
    return addr >= FLASH_ETAG_BEGIN && n <= FLASH_ETAG_END - addr;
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
    /* The driver's guard (the ETag area only while selected) and page rule. */
    CHECK(fm.area && in_etag(addr, n));
    CHECK(n >= 1 && n <= STORE_XFER_MAX && addr % FLASH_PAGE + n <= FLASH_PAGE);
    if (fm.dead) {
        return false;
    }
    if (fm.net_sets) {
        const struct store_etag *e = fm.net_sets;
        fm.net_sets                = NULL;
        CHECK(etag_set(e->tag, e->len));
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
    CHECK(fm.area && in_etag(addr, FLASH_SECTOR));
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

/* Noise everywhere but the ETag sectors, which are blank (the bench unit's
 * stock image, docs/design.md #37 notes; our records elsewhere). */
static void flash_fresh(void) {
    for (uint32_t a = 0; a < FLASH_SIZE; a++) {
        mem[a] = (uint8_t)rnd();
    }
    memset(mem + FLASH_ETAG_A, 0xFF, 2u * FLASH_SECTOR);
    fm.area = false;
}

static uint32_t outside_sum(void) {
    uint32_t h = 2166136261u;
    for (uint32_t a = 0; a < FLASH_SIZE; a++) {
        if (a < FLASH_ETAG_BEGIN || a >= FLASH_ETAG_END) {
            h = (h ^ mem[a]) * 16777619u;
        }
    }
    return h;
}

/* --- Helpers ------------------------------------------------------------------ */
static struct store_etag mk(uint8_t len, uint8_t tag) {
    struct store_etag e = {.len = len};
    for (unsigned i = 0; i < len; i++) {
        e.tag[i] = (uint8_t)(tag * 29u + i * 3u + 1u);
    }
    return e;
}

static const struct store_etag NONE = {0};

/* store_etag_save() as src/etag.c runs it: in the ETag area. */
static bool save(const struct store_etag *e, bool *wrote, uint32_t *seq) {
    etag_port_area(true);
    bool ok = store_etag_save(e, wrote, seq);
    etag_port_area(false);
    return ok;
}

/* What a boot loads: the ETag, none if there is no valid record. */
static struct store_etag boot_load(bool *found, uint32_t *seq) {
    struct store_etag e;
    *found = store_etag_load(&e, seq);
    if (!*found) {
        CHECK(store_etag_same(&e, &NONE));
    }
    return e;
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* --- store.c ------------------------------------------------------------------ */
/* The bytes of a record, as docs/design.md describes them. */
static void test_format(void) {
    fm.rnd = 1;
    flash_fresh();
    reboot();
    uint32_t          sum = outside_sum(), seq = 0;
    bool              wrote;
    struct store_etag e = mk(3, 1);
    CHECK(save(&e, &wrote, &seq));
    CHECK(wrote);
    CHECK_EQ(seq, 1);
    const uint8_t *r = mem + FLASH_ETAG_A;
    CHECK_EQ(le32(r), 0x31475445u);
    CHECK_MEM(r, "ETG1", 4);
    CHECK_EQ(r[4] | r[5] << 8, 1);  /* version */
    CHECK_EQ(r[6] | r[7] << 8, 12); /* payload length */
    CHECK_EQ(le32(r + 8), 1);       /* seq */
    CHECK_EQ(r[12], 3);             /* ETag length */
    CHECK(r[13] == 0 && r[14] == 0 && r[15] == 0);
    CHECK_MEM(r + 16, e.tag, 3);
    for (unsigned i = 3; i < 8; i++) {
        CHECK_EQ(r[16 + i], 0); /* zero after the ETag */
    }
    CHECK_EQ(le32(r + 24), store_crc32(r, 24));
    for (unsigned i = 28; i < FLASH_SECTOR; i++) {
        CHECK_EQ(r[i], 0xFF);
    }
    for (unsigned i = 0; i < FLASH_SECTOR; i++) {
        CHECK_EQ(mem[FLASH_ETAG_B + i], 0xFF); /* slot B untouched */
    }
    CHECK_EQ(outside_sum(), sum);
    /* The full 8 bytes, next in slot B. */
    e = mk(8, 2);
    CHECK(save(&e, &wrote, &seq));
    CHECK(wrote);
    CHECK_EQ(seq, 2);
    CHECK_EQ(mem[FLASH_ETAG_B + 12], 8);
    CHECK_MEM(mem + FLASH_ETAG_B + 16, e.tag, 8);
    CHECK_EQ(le32(mem + FLASH_ETAG_A + 8), 1); /* the older one stays */
    CHECK_EQ(outside_sum(), sum);
}

static void test_valid(void) {
    struct store_etag e = mk(8, 3);
    CHECK(store_etag_valid(&e));
    CHECK(store_etag_valid(&NONE));
    e.len = 9;
    CHECK(!store_etag_valid(&e));
    e = mk(3, 4);
    CHECK(store_etag_valid(&e));
    e.tag[3] = 1; /* a byte after the ETag */
    CHECK(!store_etag_valid(&e));
    e        = NONE;
    e.tag[7] = 0x80;
    CHECK(!store_etag_valid(&e));
    /* Refused before any flash access. */
    flash_fresh();
    reboot();
    unsigned ops   = fm.programs + fm.erases;
    bool     wrote = true;
    uint32_t seq   = 0;
    CHECK(!save(&e, &wrote, &seq));
    CHECK(!wrote);
    CHECK_EQ(fm.programs + fm.erases, ops);
}

/* Wear: a write only when the value changes; none and "no record" are the
 * same value. */
static void test_save_wear(void) {
    fm.rnd = 2;
    flash_fresh();
    reboot();
    uint32_t seq = 0, sum = outside_sum();
    bool     wrote = true, found;
    unsigned ops   = fm.programs + fm.erases;
    CHECK(save(&NONE, &wrote, &seq)); /* clear on a blank flash */
    CHECK(!wrote);
    CHECK_EQ(fm.programs + fm.erases, ops);
    struct store_etag a = mk(4, 5), b = mk(8, 6), got;
    CHECK(save(&a, &wrote, &seq) && wrote && seq == 1);
    ops = fm.programs + fm.erases;
    CHECK(save(&a, &wrote, &seq) && !wrote); /* the same again */
    CHECK_EQ(fm.programs + fm.erases, ops);
    CHECK(save(&b, &wrote, &seq) && wrote && seq == 2);
    got = boot_load(&found, &seq);
    CHECK(found && seq == 2 && store_etag_same(&got, &b));
    /* A clear is a record of its own, so the older slot's ETag never
     * comes back. */
    unsigned erases = fm.erases;
    CHECK(save(&NONE, &wrote, &seq) && wrote && seq == 3);
    CHECK_EQ(fm.erases, erases + 1u);
    got = boot_load(&found, &seq);
    CHECK(found && seq == 3 && got.len == 0);
    ops = fm.programs + fm.erases;
    CHECK(save(&NONE, &wrote, &seq) && !wrote); /* cleared already */
    CHECK_EQ(fm.programs + fm.erases, ops);
    /* The same length with other bytes is another value. */
    struct store_etag c = a;
    c.tag[0] ^= 1u;
    CHECK(save(&a, &wrote, &seq) && wrote && seq == 4);
    CHECK(save(&c, &wrote, &seq) && wrote && seq == 5);
    got = boot_load(&found, &seq);
    CHECK(found && store_etag_same(&got, &c));
    CHECK_EQ(outside_sum(), sum);
}

/* A record written straight into the model. */
static void plant(uint32_t addr, uint16_t version, const uint8_t *p, uint16_t len, uint32_t seq) {
    uint8_t r[STORE_REC_HDR + STORE_REC_PAYLOAD + 4u];
    memset(mem + addr, 0xFF, FLASH_SECTOR);
    static const uint8_t magic[4] = {'E', 'T', 'G', '1'};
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

static void payload_of(const struct store_etag *e, uint8_t p[STORE_ETAG_LEN]) {
    memset(p, 0, STORE_ETAG_LEN);
    p[0] = e->len;
    memcpy(p + 4, e->tag, STORE_ETAG_MAX);
}

/* What loads and what does not. */
static void test_load_rules(void) {
    fm.rnd = 3;
    flash_fresh();
    reboot();
    uint32_t          seq = 0;
    bool              found;
    struct store_etag a = mk(6, 7), b = mk(2, 8), got;
    uint8_t           p[STORE_ETAG_LEN];

    /* Noise in both slots (another firmware's data): no ETag. */
    for (uint32_t i = 0; i < 2u * FLASH_SECTOR; i++) {
        mem[FLASH_ETAG_A + i] = (uint8_t)rnd();
    }
    got = boot_load(&found, &seq);
    CHECK(!found);
    /* ... and a save goes in over it. */
    bool wrote;
    CHECK(save(&a, &wrote, &seq) && wrote);
    got = boot_load(&found, &seq);
    CHECK(found && store_etag_same(&got, &a));

    /* Highest seq wins, slot A on equal seq. */
    payload_of(&a, p);
    plant(FLASH_ETAG_A, 1, p, STORE_ETAG_LEN, 9);
    payload_of(&b, p);
    plant(FLASH_ETAG_B, 1, p, STORE_ETAG_LEN, 10);
    got = boot_load(&found, &seq);
    CHECK(found && seq == 10 && store_etag_same(&got, &b));
    plant(FLASH_ETAG_B, 1, p, STORE_ETAG_LEN, 9);
    got = boot_load(&found, &seq);
    CHECK(found && seq == 9 && store_etag_same(&got, &a));

    /* Another version or length under the same magic is not this record:
     * the other slot's is used. */
    payload_of(&b, p);
    plant(FLASH_ETAG_B, 2, p, STORE_ETAG_LEN, 20);
    got = boot_load(&found, &seq);
    CHECK(found && seq == 9 && store_etag_same(&got, &a));
    plant(FLASH_ETAG_B, 1, p, STORE_ETAG_LEN - 1u, 20);
    got = boot_load(&found, &seq);
    CHECK(found && seq == 9 && store_etag_same(&got, &a));

    /* A newest record with a good CRC but a payload refused (length 9, a
     * reserved byte, a byte after the ETag): no ETag; the older is not
     * used in its place. */
    for (unsigned k = 0; k < 4; k++) {
        payload_of(&b, p);
        if (k == 0) {
            p[0] = 9;
        } else if (k == 1) {
            p[1] = 1;
        } else if (k == 2) {
            p[3] = 0x80;
        } else {
            p[4 + b.len] = 1;
        }
        plant(FLASH_ETAG_B, 1, p, STORE_ETAG_LEN, 20);
        got = boot_load(&found, &seq);
        CHECK(!found);
    }

    /* One flipped bit anywhere in the newest record: the older one. */
    payload_of(&a, p);
    plant(FLASH_ETAG_A, 1, p, STORE_ETAG_LEN, 9);
    payload_of(&b, p);
    for (unsigned bit = 0; bit < (STORE_REC_HDR + STORE_ETAG_LEN + 4u) * 8u; bit++) {
        plant(FLASH_ETAG_B, 1, p, STORE_ETAG_LEN, 10);
        mem[FLASH_ETAG_B + bit / 8u] ^= (uint8_t)(1u << (bit % 8u));
        got = boot_load(&found, &seq);
        CHECK(found && seq == 9 && store_etag_same(&got, &a));
    }
    /* ... and in a single record: none. */
    memset(mem + FLASH_ETAG_A, 0xFF, FLASH_SECTOR);
    for (unsigned byte = 0; byte < STORE_REC_HDR + STORE_ETAG_LEN + 4u; byte++) {
        plant(FLASH_ETAG_B, 1, p, STORE_ETAG_LEN, 10);
        mem[FLASH_ETAG_B + byte] ^= 0x10u;
        got = boot_load(&found, &seq);
        CHECK(!found);
    }
}

/* Steps (programs + erases) of one uncut save. */
static unsigned steps_of_save(const struct store_etag *e) {
    unsigned before = fm.ops;
    bool     wrote;
    uint32_t seq;
    CHECK(save(e, &wrote, &seq) && wrote);
    return fm.ops - before;
}

/* A cut at every step of a save, from no, one and two records, 8 tears
 * each; the save before the cut is a clear in one run per history. */
static void test_cuts(void) {
    unsigned cases = 0;
    for (unsigned history = 0; history < 3; history++) {
        for (unsigned k = 1;; k++) {
            bool past_end = false;
            for (unsigned seed = 0; seed < 8 && !past_end; seed++) {
                fm.rnd = seed * 7919u + k * 31u + history + 1u;
                flash_fresh();
                reboot();
                uint32_t          sum = outside_sum(), seq = 0, old_seq = 0;
                struct store_etag old = NONE, neu = (seed & 1u) ? mk(8, 40) : mk(1, 41);
                bool              wrote;
                for (unsigned h = 0; h < history; h++) {
                    old =
                        (seed == 2 && h == history - 1u) ? NONE : mk((uint8_t)(h + 3u), (uint8_t)h);
                    CHECK(save(&old, &wrote, &seq) && wrote == (h > 0 || old.len > 0));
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
                bool              found;
                struct store_etag got = boot_load(&found, &seq);
                bool is_old           = store_etag_same(&got, &old) && (!found || seq == old_seq);
                bool is_new           = found && store_etag_same(&got, &neu) && seq == old_seq + 1u;
                CHECK(is_old || is_new);
                /* And it works on after the cut. */
                struct store_etag next = mk(5, 60);
                CHECK(save(&next, &wrote, &seq) && wrote);
                got = boot_load(&found, &seq);
                CHECK(found && store_etag_same(&got, &next));
                CHECK_EQ(outside_sum(), sum);
            }
            if (past_end) {
                break;
            }
        }
    }
    printf("test_etag: save cut at every step: %u cases\n", cases);
    flash_fresh();
    reboot();
    struct store_etag e = mk(8, 1);
    unsigned          n = steps_of_save(&e);
    /* One erase and two programs (the record but its magic, then the
     * magic); a cut at each of them, 3 histories x 8 tears. */
    CHECK_EQ(n, 3);
    CHECK_EQ(cases, 3u * 8u * n);
}

/* Programs and erases that fail with the power on. */
static void test_failing(void) {
    for (unsigned what = 0; what < 2; what++) {
        for (unsigned f = FAIL_NOTHING; f <= FAIL_SILENT; f++) {
            fm.rnd = 100u + f + what * 7u;
            flash_fresh();
            reboot();
            struct store_etag a = mk(4, 70), b = mk(7, 71), got;
            bool              wrote, found;
            uint32_t          seq = 0;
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
            CHECK(found && seq == 1 && store_etag_same(&got, &a));
            CHECK(save(&b, &wrote, &seq) && wrote);
            got = boot_load(&found, &seq);
            CHECK(found && store_etag_same(&got, &b));
        }
    }
}

/* --- etag.c ------------------------------------------------------------------- */
/* Before etag_boot(): nothing works and nothing is due. Must run first. */
static void test_module_before_boot(void) {
    struct store_etag e = mk(3, 1);
    CHECK(!etag_ready());
    CHECK(!etag_get(&e));
    CHECK(store_etag_same(&e, &NONE));
    uint8_t t[2] = {1, 2};
    CHECK(!etag_set(t, 2));
    CHECK(!etag_clear());
    CHECK(!etag_due(0));
    uint8_t  len;
    uint32_t seq;
    CHECK_EQ(etag_run(0, &len, &seq), ETAG_RUN_IDLE);
}

static bool set(const struct store_etag *e) {
    return e->len ? etag_set(e->tag, e->len) : etag_clear();
}

static void test_module(void) {
    fm.rnd = 5;
    flash_fresh();
    reboot();
    uint32_t              sum = outside_sum(), seq = 0, t = 1000u;
    uint8_t               len = 0;
    bool                  found;
    struct etag_boot_info info;
    struct store_etag     a = mk(8, 80), b = mk(3, 81), c = mk(5, 82), got;

    /* No flash at boot: the ETag lives in RAM, nothing is ever due. */
    unsigned ops = fm.programs + fm.erases;
    etag_boot(false, &info);
    CHECK(!info.flash && !info.found && info.len == 0);
    CHECK(etag_ready());
    CHECK(etag_get(&got) && got.len == 0);
    CHECK(set(&a));
    CHECK(etag_get(&got) && store_etag_same(&got, &a));
    CHECK(!etag_due(t) && !etag_due(t + ETAG_WRITE_GAP_MS));
    CHECK_EQ(etag_run(t, &len, &seq), ETAG_RUN_IDLE);
    CHECK_EQ(fm.programs + fm.erases, ops);

    /* Flash, no record: none; a first value is written at once. */
    etag_boot(true, &info);
    CHECK(info.flash && !info.found && info.len == 0);
    CHECK(etag_get(&got) && got.len == 0);
    CHECK(!etag_due(t));
    CHECK(etag_clear()); /* none already: nothing due */
    CHECK(!etag_due(t));
    CHECK(set(&a));
    CHECK(etag_due(t));
    CHECK_EQ(etag_run(t, &len, &seq), ETAG_RUN_WRITTEN);
    CHECK(len == 8 && seq == 1);
    CHECK(!fm.area);
    CHECK(!etag_due(t) && !etag_due(t + ETAG_WRITE_GAP_MS));
    got = boot_load(&found, &seq);
    CHECK(found && store_etag_same(&got, &a));

    /* The same value again: nothing due. */
    CHECK(set(&a));
    CHECK(!etag_due(t + ETAG_WRITE_GAP_MS));

    /* A new value within the gap waits for it; the latest value wins. */
    CHECK(set(&b));
    CHECK(etag_get(&got) && store_etag_same(&got, &b)); /* in RAM at once */
    CHECK(!etag_due(t + 1u));
    CHECK(!etag_due(t + ETAG_WRITE_GAP_MS - 1u));
    CHECK_EQ(etag_run(t + 1u, &len, &seq), ETAG_RUN_IDLE);
    CHECK(set(&c));
    CHECK(etag_due(t + ETAG_WRITE_GAP_MS));
    unsigned erases = fm.erases;
    t += ETAG_WRITE_GAP_MS;
    CHECK_EQ(etag_run(t, &len, &seq), ETAG_RUN_WRITTEN);
    CHECK(len == 5 && seq == 2);
    CHECK_EQ(fm.erases, erases + 1u); /* one erase per write */
    got = boot_load(&found, &seq);
    CHECK(found && store_etag_same(&got, &c));

    /* Away and back within the gap: no write at all. */
    CHECK(set(&a));
    CHECK(set(&c));
    t += ETAG_WRITE_GAP_MS;
    CHECK(etag_due(t));
    ops = fm.programs + fm.erases;
    CHECK_EQ(etag_run(t, &len, &seq), ETAG_RUN_SAME);
    CHECK_EQ(fm.programs + fm.erases, ops);
    CHECK(!etag_due(t));
    /* SAME starts no gap: the next change is written at once. */
    CHECK(set(&b));
    CHECK(etag_due(t));
    CHECK_EQ(etag_run(t, &len, &seq), ETAG_RUN_WRITTEN);
    CHECK_EQ(seq, 3);

    /* A value not yet written is lost by a reboot: the last written one
     * loads. */
    CHECK(set(&a));
    etag_boot(true, &info);
    CHECK(info.found && info.seq == 3 && info.len == 3);
    CHECK(etag_get(&got) && store_etag_same(&got, &b));
    CHECK(!etag_due(t));

    /* After a boot the first write is at once, whatever the clock. */
    CHECK(etag_clear());
    CHECK(etag_due(t + 1u));
    CHECK_EQ(etag_run(t + 1u, &len, &seq), ETAG_RUN_WRITTEN);
    CHECK(len == 0 && seq == 4);
    etag_boot(true, &info);
    CHECK(info.found && info.seq == 4 && info.len == 0);
    CHECK(etag_get(&got) && got.len == 0);

    /* Lengths other than 1..8 and NULL are refused, nothing changes. */
    uint8_t nine[9] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    CHECK(!etag_set(nine, 0));
    CHECK(!etag_set(nine, 9));
    CHECK(!etag_set(NULL, 3));
    CHECK(etag_get(&got) && got.len == 0);
    CHECK(!etag_due(t + 2u));

    /* A failing write: FAILED, tried again only after the gap. */
    t += 10u;
    CHECK(set(&a));
    fm.prog_fail = FAIL_PARTIAL;
    CHECK_EQ(etag_run(t, &len, &seq), ETAG_RUN_FAILED);
    CHECK(!fm.area);
    fm.prog_fail = FAIL_NONE;
    CHECK(!etag_due(t + ETAG_WRITE_GAP_MS - 1u));
    CHECK(etag_due(t + ETAG_WRITE_GAP_MS));
    t += ETAG_WRITE_GAP_MS;
    CHECK_EQ(etag_run(t, &len, &seq), ETAG_RUN_WRITTEN);
    got = boot_load(&found, &seq);
    CHECK(found && store_etag_same(&got, &a));

    /* The gap across the 32-bit millisecond clock's wrap. */
    etag_boot(true, &info);
    uint32_t w = UINT32_MAX - 1000u;
    CHECK(set(&b));
    CHECK_EQ(etag_run(w, &len, &seq), ETAG_RUN_WRITTEN);
    CHECK(set(&c));
    CHECK(!etag_due(w + ETAG_WRITE_GAP_MS - 1u)); /* wrapped */
    CHECK(etag_due(w + ETAG_WRITE_GAP_MS));
    t = w + ETAG_WRITE_GAP_MS;
    CHECK_EQ(etag_run(t, &len, &seq), ETAG_RUN_WRITTEN);

    /* The net task sets a new value while the radio task writes the old
     * one: the write finishes with the old value, and the new one is due
     * after the gap, not lost. */
    CHECK(set(&a));
    t += ETAG_WRITE_GAP_MS;
    fm.net_sets = &b;
    CHECK_EQ(etag_run(t, &len, &seq), ETAG_RUN_WRITTEN);
    CHECK(fm.net_sets == NULL);
    CHECK_EQ(len, a.len);
    got = boot_load(&found, &seq);
    CHECK(found && store_etag_same(&got, &a));
    CHECK(etag_get(&got) && store_etag_same(&got, &b));
    CHECK(!etag_due(t + ETAG_WRITE_GAP_MS - 1u));
    CHECK(etag_due(t + ETAG_WRITE_GAP_MS));
    t += ETAG_WRITE_GAP_MS;
    CHECK_EQ(etag_run(t, &len, &seq), ETAG_RUN_WRITTEN);
    got = boot_load(&found, &seq);
    CHECK(found && store_etag_same(&got, &b));
    CHECK(!etag_due(t + ETAG_WRITE_GAP_MS));

    CHECK_EQ(outside_sum(), sum);
    CHECK(!fm.area);
}

int main(void) {
    test_module_before_boot();
    test_valid();
    test_format();
    test_save_wear();
    test_load_rules();
    test_cuts();
    test_failing();
    test_module();
    return TEST_REPORT(TEST_NAME);
}
