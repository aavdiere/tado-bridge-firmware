/* Host tests for the server record (#93, src/store.c store_srv_*): host
 * and CA checks, payload layout, "no record" against "damaged record",
 * loading next to stock data, slot order, bit flips, a newest record that
 * is refused, records of another version, read failures, and a power cut
 * at every step of a write (as the provisioning tool, tools/server/,
 * performs it). The host names and the CA here are made up (a structurally
 * plausible DER blob, not a real certificate: the store checks only its
 * outer shape; src/tls.c parses it on the bridge).
 *
 * The flash model lets programs and erases reach the server record sectors
 * only, the tool's rule; the firmware's own driver refuses them altogether
 * (src/mx25r.c: they lie in none of the writable areas of
 * src/flash_layout.h). Checked after every cut: the record is the old one
 * or the new one, or, for a first write, none or a damaged one (never
 * another record); nothing outside the two sectors changes; no byte is
 * programmed twice without an erase. */
#include "store.h"

#include "flash_layout.h"
#include "le.h"

#include "test.h"

#include <stdint.h>

#define SRV_BEGIN FLASH_SRV_A
#define SRV_END   (FLASH_SRV_B + FLASH_SECTOR)
#define REC_TOTAL (STORE_REC_HDR + STORE_SRV_LEN + 4u)

_Static_assert(REC_TOTAL == 1624u, "the record's size as docs/design.md gives it");

static uint8_t mem[FLASH_SIZE];

static struct {
    long     cut_in; /* program/erase steps until the cut; 0: none armed */
    bool     dead;   /* after a cut, or forced: every access fails */
    unsigned ops;    /* programs and erases */
    unsigned reads;
    unsigned body_reads; /* reads of a slot beyond its 12-byte header */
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
    fm.reads++;
    if (fm.dead) {
        return false;
    }
    for (unsigned s = 0; s < 2u; s++) {
        uint32_t a = FLASH_SRV_A + s * FLASH_SECTOR;
        if (addr < a + FLASH_SECTOR && addr + n > a + STORE_REC_HDR) {
            fm.body_reads++;
        }
    }
    memcpy(dst, mem + addr, n);
    return true;
}

bool store_port_program(uint32_t addr, const uint8_t *src, size_t n) {
    CHECK(addr >= SRV_BEGIN && addr + n <= SRV_END);
    CHECK(n >= 1 && n <= STORE_XFER_MAX && addr % FLASH_PAGE + n <= FLASH_PAGE);
    if (fm.dead) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        CHECK_EQ(mem[addr + i], 0xFF); /* never programmed twice without an erase */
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
    CHECK(addr >= SRV_BEGIN && addr + FLASH_SECTOR <= SRV_END);
    CHECK_EQ(addr % FLASH_SECTOR, 0);
    if (fm.dead) {
        return false;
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
    fm.dead   = false;
    fm.cut_in = 0;
}

/* The bench unit's stock image (docs/design.md, #37 notes): data in the
 * slots, 0x100000-0x100FFF and 0x102000-0x102FFF; the server record
 * sectors blank. */
static void flash_stock(void) {
    memset(mem, 0xFF, sizeof mem);
    static const uint32_t used[][2] = {
        {0x000000, 0x03E000}, {0x080000, 0x0BF000}, {0x100000, 0x101000}, {0x102000, 0x103000}};
    for (unsigned r = 0; r < 4; r++) {
        for (uint32_t a = used[r][0]; a < used[r][1]; a++) {
            mem[a] = (uint8_t)rnd();
        }
    }
}

static uint32_t outside_sum(void) {
    uint32_t h = 2166136261u;
    for (uint32_t a = 0; a < FLASH_SIZE; a++) {
        if (a < SRV_BEGIN || a >= SRV_END) {
            h = (h ^ mem[a]) * 16777619u;
        }
    }
    return h;
}

/* A made-up "certificate" of n bytes: SEQUENCE with the DER length form n
 * needs, then filler. Only its shape is real. DER has no 130- or 259-byte
 * SEQUENCE (body 127 takes the short form, 129 bytes; body 128 the 0x81
 * form, 131; likewise 258 and 260 around 0x82): asked for one, this gives
 * a longer form than DER allows. */
static void fake_der(uint8_t *ca, size_t n, uint8_t tag) {
    memset(ca, 0, STORE_SRV_CA_MAX);
    ca[0] = 0x30;
    size_t body;
    size_t h;
    if (n - 2u < 0x80u) {
        ca[1] = (uint8_t)(n - 2u);
        h     = 2;
    } else if (n - 3u >= 0x80u && n - 3u < 0x100u) {
        ca[1] = 0x81;
        ca[2] = (uint8_t)(n - 3u);
        h     = 3;
    } else {
        ca[1] = 0x82;
        ca[2] = (uint8_t)((n - 4u) >> 8);
        ca[3] = (uint8_t)(n - 4u);
        h     = 4;
    }
    body = n - h;
    for (size_t i = 0; i < body; i++) {
        ca[h + i] = (uint8_t)(tag + i * 7u);
    }
}

static struct store_srv make_srv(const char *host, uint16_t port, size_t ca_len, uint8_t tag) {
    struct store_srv s;
    memset(&s, 0, sizeof s);
    s.port = port;
    snprintf(s.host, sizeof s.host, "%s", host);
    s.ca_len = (uint16_t)ca_len;
    fake_der(s.ca, ca_len, tag);
    return s;
}

static bool same_srv(const struct store_srv *a, const struct store_srv *b) {
    return memcmp(a, b, sizeof *a) == 0;
}

/* --- Checks without flash ------------------------------------------------------ */
static void test_host(void) {
    char long63[64], long64[65], label63[70], label64[70];
    memset(long63, 'a', 63);
    long63[63] = '\0';
    for (unsigned i = 1; i < 63; i += 2) {
        long63[i] = '.'; /* a.a.a...: 32 one-letter labels, 63 characters */
    }
    memset(long64, 'b', 64);
    long64[64] = '\0';
    memset(label63, 'c', 63);
    memcpy(label63 + 63, ".io", 4);
    memset(label64, 'c', 64);
    memcpy(label64 + 64, ".io", 4);

    static const char *const good[] = {
        "10.42.0.1", "tanoclo", "tanoclo.example.org", "a", "a-b.c-d", "x1.y2.z3", "TANOCLO.Lan"};
    for (unsigned i = 0; i < sizeof good / sizeof good[0]; i++) {
        CHECK(store_srv_host_ok(good[i]));
    }
    CHECK(store_srv_host_ok(long63));
    CHECK(!store_srv_host_ok(long64)); /* 64 characters: lwIP would not look it up */
    CHECK_EQ(strlen(label63), 66u);
    CHECK(!store_srv_host_ok(label63)); /* 66 characters in all */
    char l63[64];
    memset(l63, 'd', 63);
    l63[63] = '\0';
    CHECK(store_srv_host_ok(l63)); /* one label of 63 */
    CHECK(!store_srv_host_ok(label64));

    static const char *const bad[] = {"",
                                      ".",
                                      ".a",
                                      "a.",
                                      "a..b",
                                      "-a",
                                      "a-",
                                      "a-.b",
                                      "a.-b",
                                      "host:988",
                                      "fe80::1",
                                      "a_b",
                                      "a b",
                                      "wss://a",
                                      "a/b",
                                      "\xc3\xa9t\xc3\xa9"};
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK(!store_srv_host_ok(bad[i]));
    }
    /* Not NUL-terminated within the field: refused, and not read past it. */
    char nonul[STORE_SRV_HOST_FIELD];
    memset(nonul, 'e', sizeof nonul);
    CHECK(!store_srv_host_ok(nonul));
}

static void test_ca_shape(void) {
    uint8_t ca[STORE_SRV_CA_MAX + 8];
    /* Each length form around its limits. */
    static const size_t ok_len[] = {
        STORE_SRV_CA_MIN, 129, 131, 132, 257, 258, 260, 261, 410, 639, STORE_SRV_CA_MAX};
    for (unsigned i = 0; i < sizeof ok_len / sizeof ok_len[0]; i++) {
        fake_der(ca, ok_len[i], 1);
        CHECK(store_srv_ca_shape_ok(ca, ok_len[i]));
        CHECK(!store_srv_ca_shape_ok(ca, ok_len[i] + 1u)); /* length covers less */
        CHECK(!store_srv_ca_shape_ok(ca, ok_len[i] - 1u)); /* or more */
    }
    /* The lengths DER cannot give: refused in any form. */
    fake_der(ca, 130, 1);
    CHECK(!store_srv_ca_shape_ok(ca, 130));
    fake_der(ca, 259, 1);
    CHECK(!store_srv_ca_shape_ok(ca, 259));
    fake_der(ca, 410, 1);
    ca[0] = 0x31; /* a SET, not a SEQUENCE */
    CHECK(!store_srv_ca_shape_ok(ca, 410));
    /* Too small, too large. */
    fake_der(ca, STORE_SRV_CA_MIN, 1);
    CHECK(store_srv_ca_shape_ok(ca, STORE_SRV_CA_MIN));
    uint8_t tiny[STORE_SRV_CA_MAX];
    fake_der(tiny, 100, 1);
    CHECK(!store_srv_ca_shape_ok(tiny, 100));
    memset(ca, 0, sizeof ca);
    ca[0] = 0x30;
    ca[1] = 0x82;
    ca[2] = (uint8_t)((STORE_SRV_CA_MAX + 1u - 4u) >> 8);
    ca[3] = (uint8_t)(STORE_SRV_CA_MAX + 1u - 4u);
    CHECK(!store_srv_ca_shape_ok(ca, STORE_SRV_CA_MAX + 1u));
    /* Not the shortest length form (DER), and forms we never take. */
    memset(ca, 0, sizeof ca);
    ca[0] = 0x30;
    ca[1] = 0x81;
    ca[2] = 0x7F; /* would fit the short form */
    CHECK(!store_srv_ca_shape_ok(ca, 3u + 0x7Fu));
    ca[1] = 0x82;
    ca[2] = 0x00;
    ca[3] = 0xFF; /* would fit 0x81 */
    CHECK(!store_srv_ca_shape_ok(ca, 4u + 0xFFu));
    ca[1] = 0x83;
    ca[2] = 0x00;
    ca[3] = 0x01;
    ca[4] = 0x00;
    CHECK(!store_srv_ca_shape_ok(ca, 5u + 0x100u));
    ca[1] = 0x80; /* indefinite: not DER */
    CHECK(!store_srv_ca_shape_ok(ca, 410));
}

static void test_valid(void) {
    struct store_srv s = make_srv("tanoclo.example.org", 988, 410, 3);
    CHECK(store_srv_valid(&s));
    struct store_srv t = s;
    t.port             = 0;
    CHECK(!store_srv_valid(&t));
    t      = s;
    t.port = 65535;
    CHECK(store_srv_valid(&t));
    /* Padding after the host's NUL must be zero. */
    t                                = s;
    t.host[STORE_SRV_HOST_FIELD - 1] = 'x';
    CHECK(!store_srv_valid(&t));
    t                          = s;
    t.host[strlen(t.host) + 1] = 'x';
    CHECK(!store_srv_valid(&t));
    /* The CA's bytes after ca_len must be zero. */
    t              = s;
    t.ca[s.ca_len] = 1;
    CHECK(!store_srv_valid(&t));
    t                          = s;
    t.ca[STORE_SRV_CA_MAX - 1] = 1;
    CHECK(!store_srv_valid(&t));
    /* ca_len past the field. */
    t        = s;
    t.ca_len = STORE_SRV_CA_MAX + 1u;
    CHECK(!store_srv_valid(&t));
    t        = s;
    t.ca_len = 0;
    CHECK(!store_srv_valid(&t));
    /* A host that is too long (64 characters fill the field, no NUL). */
    t = s;
    memset(t.host, 'a', sizeof t.host);
    CHECK(!store_srv_valid(&t));
    t = make_srv("", 988, 410, 3);
    CHECK(!store_srv_valid(&t));
}

/* --- On the flash model -------------------------------------------------------- */
static void test_basic(void) {
    flash_stock();
    reboot();
    uint32_t         sum = outside_sum();
    struct store_srv got, a = make_srv("10.42.0.1", 988, 410, 1);
    uint32_t         seq = 0;

    /* Never provisioned: none, reading only the two headers. */
    fm.body_reads = 0;
    CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_NONE);
    CHECK_EQ(fm.body_reads, 0u);
    struct store_srv zero;
    memset(&zero, 0, sizeof zero);
    CHECK(same_srv(&got, &zero));

    /* A refused record is not written: no flash access at all. */
    struct store_srv bad = a;
    bad.port             = 0;
    unsigned ops = fm.ops, reads = fm.reads;
    CHECK(!store_srv_write(&bad, &seq));
    CHECK_EQ(fm.ops, ops);
    CHECK_EQ(fm.reads, reads);

    /* First write to slot A, seq 1, as the payload layout says. */
    CHECK(store_srv_write(&a, &seq));
    CHECK_EQ(seq, 1u);
    CHECK_EQ(le_get32(mem + FLASH_SRV_A), STORE_SRV_MAGIC);
    CHECK_EQ(le_get16(mem + FLASH_SRV_A + 4), STORE_SRV_VERSION);
    CHECK_EQ(le_get16(mem + FLASH_SRV_A + 6), STORE_SRV_LEN);
    CHECK_EQ(le_get32(mem + FLASH_SRV_A + 8), 1u);
    const uint8_t *p = mem + FLASH_SRV_A + STORE_REC_HDR;
    CHECK_EQ(le_get16(p), 988u);
    CHECK_EQ(p[2], 9u); /* strlen("10.42.0.1") */
    CHECK_EQ(p[3], 0u);
    CHECK_EQ(le_get16(p + 4), 410u);
    CHECK_EQ(le_get16(p + 6), 0u);
    CHECK_MEM(p + 8, "10.42.0.1\0\0", 11);
    CHECK_MEM(p + 8 + STORE_SRV_HOST_FIELD, a.ca, STORE_SRV_CA_MAX);
    CHECK_EQ(le_get32(p + STORE_SRV_LEN),
             store_crc32(mem + FLASH_SRV_A, STORE_REC_HDR + STORE_SRV_LEN));
    /* The rest of the sector stays erased; slot B untouched. */
    for (uint32_t i = REC_TOTAL; i < FLASH_SECTOR; i++) {
        CHECK_EQ(mem[FLASH_SRV_A + i], 0xFF);
    }
    for (uint32_t i = 0; i < FLASH_SECTOR; i++) {
        CHECK_EQ(mem[FLASH_SRV_B + i], 0xFF);
    }
    CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_OK);
    CHECK_EQ(seq, 1u);
    CHECK(same_srv(&got, &a));
    CHECK_EQ(strcmp(got.host, "10.42.0.1"), 0);

    /* Slot order A, B, A; each load takes the newest. */
    struct store_srv b = make_srv("tanoclo.example.org", 8988, STORE_SRV_CA_MAX, 2);
    CHECK(store_srv_write(&b, &seq));
    CHECK_EQ(seq, 2u);
    CHECK_EQ(le_get32(mem + FLASH_SRV_B + 8), 2u);
    CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_OK);
    CHECK_EQ(seq, 2u);
    CHECK(same_srv(&got, &b));
    struct store_srv c = make_srv("a", 1, STORE_SRV_CA_MIN, 3);
    CHECK(store_srv_write(&c, &seq));
    CHECK_EQ(seq, 3u);
    CHECK_EQ(le_get32(mem + FLASH_SRV_A + 8), 3u);
    CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_OK);
    CHECK(same_srv(&got, &c));
    CHECK_EQ(outside_sum(), sum);

    /* Erased again (the tool's --erase): none. */
    memset(mem + FLASH_SRV_A, 0xFF, 2u * FLASH_SECTOR);
    CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_NONE);

    /* Equal seqs: slot A is the record, a write goes to B. */
    CHECK(store_srv_write(&a, &seq));
    memcpy(mem + FLASH_SRV_B, mem + FLASH_SRV_A, FLASH_SECTOR);
    CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_OK);
    CHECK_EQ(seq, 1u);
    CHECK(store_srv_write(&b, &seq));
    CHECK_EQ(seq, 2u);
    CHECK_EQ(le_get32(mem + FLASH_SRV_B + 8), 2u);
    CHECK_EQ(le_get32(mem + FLASH_SRV_A + 8), 1u);

    /* A read that fails: never "none". */
    fm.dead = true;
    CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_BAD);
    CHECK(same_srv(&got, &zero));
    reboot();
}

/* Other data in the sectors (another firmware's, a stray write): not a
 * record, and not "none" either. Only the header of each slot is read. */
static void test_other_data(void) {
    struct store_srv got;
    uint32_t         seq = 0;
    for (unsigned slot = 0; slot < 2u; slot++) {
        for (unsigned byte = 0; byte < STORE_REC_HDR; byte++) {
            flash_stock();
            reboot();
            mem[FLASH_SRV_A + slot * FLASH_SECTOR + byte] = 0x00;
            fm.body_reads                                 = 0;
            CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_BAD);
            CHECK_EQ(fm.body_reads, 0u);
        }
        /* Data after the header only: that slot counts as blank. */
        flash_stock();
        mem[FLASH_SRV_A + slot * FLASH_SECTOR + STORE_REC_HDR] = 0x00;
        CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_NONE);
    }
    /* The tool writes over other data: the record then loads. */
    flash_stock();
    for (uint32_t i = 0; i < 2u * FLASH_SECTOR; i++) {
        mem[FLASH_SRV_A + i] = (uint8_t)rnd();
    }
    struct store_srv a = make_srv("10.42.0.1", 988, 410, 1);
    CHECK(store_srv_write(&a, &seq));
    CHECK_EQ(seq, 1u);
    CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_OK);
    CHECK(same_srv(&got, &a));
}

/* Build a record by hand at addr: magic, version, length, seq, payload
 * (raw bytes), CRC-32 over all of it, the CRC optionally wrong. */
static void raw_record(uint32_t       addr,
                       uint32_t       magic,
                       uint16_t       version,
                       uint16_t       len,
                       uint32_t       seq,
                       const uint8_t *payload,
                       bool           good_crc) {
    memset(mem + addr, 0xFF, FLASH_SECTOR);
    uint8_t *r = mem + addr;
    le_put32(r, magic);
    le_put16(r + 4, version);
    le_put16(r + 6, len);
    le_put32(r + 8, seq);
    memcpy(r + STORE_REC_HDR, payload, len);
    uint32_t crc = store_crc32(r, STORE_REC_HDR + len);
    le_put32(r + STORE_REC_HDR + len, good_crc ? crc : crc ^ 1u);
}

/* The payload store_srv_write() gives for s, as bytes. */
static void payload_of(const struct store_srv *s, uint8_t p[STORE_SRV_LEN]) {
    memset(p, 0, STORE_SRV_LEN);
    le_put16(p, s->port);
    p[2] = (uint8_t)strlen(s->host);
    le_put16(p + 4, s->ca_len);
    memcpy(p + 8, s->host, STORE_SRV_HOST_FIELD);
    memcpy(p + 8 + STORE_SRV_HOST_FIELD, s->ca, STORE_SRV_CA_MAX);
}

static void test_newest_refused(void) {
    struct store_srv got, a = make_srv("10.42.0.1", 988, 410, 1);
    uint32_t         seq = 0;
    uint8_t          p[STORE_SRV_LEN], q[STORE_SRV_LEN];
    payload_of(&a, p);

    /* The hand-made record equals the store's. */
    flash_stock();
    reboot();
    raw_record(FLASH_SRV_A, STORE_SRV_MAGIC, STORE_SRV_VERSION, STORE_SRV_LEN, 1, p, true);
    CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_OK);
    CHECK(same_srv(&got, &a));

    /* Payload faults with a good CRC, in the newest slot next to a valid
     * older one: refused, and the older one is not used. */
    struct {
        size_t  off;
        uint8_t val;
    } const faults[] = {
        {0, 0x00},                              /* port 0 (with byte 1 below) */
        {2, 8},                                 /* host_len not the host's */
        {2, 64},                                /* host_len past the limit */
        {3, 1},                                 /* reserved */
        {6, 1},                                 /* reserved */
        {7, 1},                                 /* reserved */
        {8, '-'},                               /* host starts with a hyphen */
        {8 + 9, 'x'},                           /* NUL overwritten: host_len wrong */
        {8 + 10, 'x'},                          /* padding after the NUL */
        {8 + STORE_SRV_HOST_FIELD - 1, 'x'},    /* last host byte */
        {4, 0x00},                              /* ca_len 0x0100: shape wrong */
        {8 + STORE_SRV_HOST_FIELD, 0x31},       /* CA not a SEQUENCE */
        {8 + STORE_SRV_HOST_FIELD + 410, 0x01}, /* CA padding */
        {STORE_SRV_LEN - 1, 0x01},              /* last CA byte */
    };
    for (unsigned i = 0; i < sizeof faults / sizeof faults[0]; i++) {
        flash_stock();
        reboot();
        memcpy(q, p, sizeof q);
        q[faults[i].off] = faults[i].val;
        if (faults[i].off == 0) {
            q[1] = 0; /* port 0 */
        }
        raw_record(FLASH_SRV_A, STORE_SRV_MAGIC, STORE_SRV_VERSION, STORE_SRV_LEN, 1, p, true);
        raw_record(FLASH_SRV_B, STORE_SRV_MAGIC, STORE_SRV_VERSION, STORE_SRV_LEN, 2, q, true);
        CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_BAD);
        /* Alone, too. */
        memset(mem + FLASH_SRV_A, 0xFF, FLASH_SECTOR);
        CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_BAD);
        /* The tool writes over it into the older or invalid slot: it loads. */
        CHECK(store_srv_write(&a, &seq));
        CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_OK);
        CHECK(same_srv(&got, &a));
    }

    /* Another version or length is not ours: the older valid one is used,
     * as for the identity; alone it is not "none". */
    static const uint16_t vl[][2] = {
        {2, STORE_SRV_LEN}, {1, STORE_SRV_LEN - 4u}, {0, STORE_SRV_LEN}};
    for (unsigned i = 0; i < 3; i++) {
        flash_stock();
        reboot();
        raw_record(FLASH_SRV_A, STORE_SRV_MAGIC, STORE_SRV_VERSION, STORE_SRV_LEN, 1, p, true);
        raw_record(FLASH_SRV_B, STORE_SRV_MAGIC, vl[i][0], vl[i][1], 2, p, true);
        CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_OK);
        CHECK_EQ(seq, 1u);
        CHECK(same_srv(&got, &a));
        memset(mem + FLASH_SRV_A, 0xFF, FLASH_SECTOR);
        CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_BAD);
    }
    /* Another record's magic (the identity's) in a slot: not ours. */
    flash_stock();
    raw_record(FLASH_SRV_A, STORE_ID_MAGIC, STORE_SRV_VERSION, STORE_SRV_LEN, 1, p, true);
    CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_BAD);
    /* A wrong CRC: not a record. */
    flash_stock();
    raw_record(FLASH_SRV_A, STORE_SRV_MAGIC, STORE_SRV_VERSION, STORE_SRV_LEN, 1, p, false);
    CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_BAD);
}

/* One flipped bit anywhere in a single record: damaged, never "none" and
 * never another record. In the newer of two: the older one is the record. */
static void test_flips(void) {
    struct store_srv got, a = make_srv("tanoclo.example.org", 988, 639, 1);
    struct store_srv b   = make_srv("10.42.0.1", 988, 410, 2);
    uint32_t         seq = 0;
    flash_stock();
    reboot();
    CHECK(store_srv_write(&a, &seq));
    uint8_t one[REC_TOTAL];
    memcpy(one, mem + FLASH_SRV_A, sizeof one);
    unsigned flips = 0;
    for (uint32_t i = 0; i < REC_TOTAL; i++) {
        for (unsigned bit = 0; bit < 8; bit++) {
            mem[FLASH_SRV_A + i] ^= (uint8_t)(1u << bit);
            CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_BAD);
            mem[FLASH_SRV_A + i] ^= (uint8_t)(1u << bit);
            flips++;
        }
    }
    CHECK_MEM(mem + FLASH_SRV_A, one, sizeof one);
    CHECK(store_srv_write(&b, &seq)); /* slot B, seq 2 */
    for (uint32_t i = 0; i < REC_TOTAL; i++) {
        for (unsigned bit = 0; bit < 8; bit++) {
            mem[FLASH_SRV_B + i] ^= (uint8_t)(1u << bit);
            CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_OK);
            CHECK_EQ(seq, 1u);
            CHECK(same_srv(&got, &a));
            mem[FLASH_SRV_B + i] ^= (uint8_t)(1u << bit);
            flips++;
        }
    }
    CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_OK);
    CHECK_EQ(seq, 2u);
    CHECK(same_srv(&got, &b));
    printf("test_server_rec: %u bit flips\n", flips);
}

/* A power cut at every program and erase of a write, from no, one and two
 * records, 8 random tears each. */
static void test_cuts(void) {
    unsigned cases = 0;
    for (unsigned history = 0; history < 3; history++) {
        for (unsigned k = 1;; k++) {
            bool past_end = false;
            for (unsigned seed = 0; seed < 8 && !past_end; seed++) {
                flash_stock();
                reboot();
                uint32_t         sum = outside_sum();
                struct store_srv old = make_srv("old.example", 988, 410, 7), got;
                struct store_srv neu = make_srv("tanoclo.example.org", 8988, 639, 9);
                uint32_t         seq = 0, old_seq = 0;
                for (unsigned h = 0; h < history; h++) {
                    old = make_srv(h ? "older.example" : "old.example", 988, 410 + h, (uint8_t)h);
                    CHECK(store_srv_write(&old, NULL));
                    old_seq = h + 1u;
                }
                fm.rnd    = seed * 7919u + k;
                fm.cut_in = k;
                bool ok   = store_srv_write(&neu, NULL);
                if (fm.cut_in != 0) {
                    CHECK(ok);
                    past_end = true;
                    continue;
                }
                CHECK(!ok);
                cases++;
                reboot();
                enum store_srv_result r = store_srv_load(&got, &seq);
                if (history == 0) {
                    /* None (cut at the erase of a blank sector, or before
                     * the header got a bit), damaged, or the new record. */
                    CHECK(r == STORE_SRV_NONE || r == STORE_SRV_BAD
                          || (r == STORE_SRV_OK && seq == 1u && same_srv(&got, &neu)));
                } else {
                    CHECK_EQ(r, STORE_SRV_OK);
                    CHECK((seq == old_seq && same_srv(&got, &old))
                          || (seq == old_seq + 1u && same_srv(&got, &neu)));
                }
                /* Provisioning again after the cut works. */
                uint32_t before = r == STORE_SRV_OK ? seq : 0;
                CHECK(store_srv_write(&neu, NULL));
                CHECK_EQ(store_srv_load(&got, &seq), STORE_SRV_OK);
                CHECK_EQ(seq, before + 1u);
                CHECK(same_srv(&got, &neu));
                CHECK_EQ(outside_sum(), sum);
            }
            if (past_end) {
                break;
            }
        }
    }
    /* Erase, 26 programs of the record after its magic (chunks of at most
     * 64 bytes within a page: 4 in page 0 from byte 4, 4 in each of pages
     * 1-5, 2 for the 88 bytes in page 6), the magic: 28 steps; 3
     * histories, 8 seeds. */
    CHECK_EQ(cases, 28u * 3u * 8u);
    printf("test_server_rec: %u power cuts\n", cases);
}

int main(void) {
    test_host();
    test_ca_shape();
    test_valid();
    test_basic();
    test_other_data();
    test_newest_refused();
    test_flips();
    test_cuts();
    return TEST_REPORT("test_server_rec");
}
