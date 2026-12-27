/* Records in external flash: the slotted record format, which the boot
 * state also uses (#24, src/fwimg.c; this file is linked into the
 * bootloader), the identity record (#21, #39), the network record and the
 * counter log (#37), the config ETag record (#59), the device list record
 * (#61), the server record (#93), and the factory reset.
 * See store.h and docs/design.md "Persistent storage (#27)". */
#include "store.h"

#include "flash_layout.h"
#include "le.h"
#include "mac.h"
#include "txgate.h"

#include "mbedtls/platform_util.h"

#include <string.h>

_Static_assert(STORE_XFER_MAX <= FLASH_PAGE && FLASH_PAGE % STORE_XFER_MAX == 0,
               "a chunk never crosses a page");
_Static_assert(STORE_REC_HDR + STORE_REC_PAYLOAD + 4u <= FLASH_SECTOR, "record fits a slot");
_Static_assert(STORE_SECTOR == FLASH_SECTOR, "the store's sector is the flash's erase unit");
_Static_assert(FLASH_SECTOR == STORE_CTR_ENTRIES * STORE_CTR_ENTRY, "log entries fill a sector");
_Static_assert(STORE_CTR_LOW < STORE_CTR_AHEAD, "extend before the reservation runs out");

uint32_t store_crc32(const uint8_t *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (unsigned b = 0; b < 8; b++) {
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        }
    }
    return ~c;
}

/* Program src at addr in chunks that never cross a page, then read back. */
static bool program_verified(uint32_t addr, const uint8_t *src, size_t n) {
    uint8_t back[STORE_XFER_MAX];
    while (n) {
        size_t room = FLASH_PAGE - addr % FLASH_PAGE;
        size_t k    = n < STORE_XFER_MAX ? n : STORE_XFER_MAX;
        k           = k < room ? k : room;
        bool ok     = store_port_program(addr, src, k) && store_port_read(addr, back, k)
                      && memcmp(back, src, k) == 0;
        mbedtls_platform_zeroize(back, sizeof back);
        if (!ok) {
            return false;
        }
        addr += (uint32_t)k;
        src += k;
        n -= k;
    }
    return true;
}

/* Erase the sector and check that all of it reads 0xFF. */
static bool erase_verified(uint32_t sector) {
    if (!store_port_erase(sector)) {
        return false;
    }
    uint8_t buf[STORE_XFER_MAX];
    for (uint32_t off = 0; off < FLASH_SECTOR; off += sizeof buf) {
        if (!store_port_read(sector + off, buf, sizeof buf)) {
            return false;
        }
        for (unsigned i = 0; i < sizeof buf; i++) {
            if (buf[i] != 0xFF) {
                return false;
            }
        }
    }
    return true;
}

/* --- Slotted records ------------------------------------------------------- */
static uint8_t rec[STORE_REC_HDR + STORE_REC_PAYLOAD + 4u];

/* One slot: true if it holds a valid record of this kind; payload copied. */
static bool slot_read(uint32_t  addr,
                      uint32_t  magic,
                      uint16_t  version,
                      uint8_t  *payload,
                      uint16_t  len,
                      uint32_t *seq) {
    uint8_t m[4];
    if (!store_port_read(addr, m, sizeof m) || le_get32(m) != magic) {
        return false; /* not ours: read nothing more */
    }
    size_t total = STORE_REC_HDR + len + 4u;
    bool   ok    = store_port_read(addr, rec, total) && le_get32(rec) == magic
                   && le_get16(rec + 4) == version && le_get16(rec + 6) == len
                   && le_get32(rec + STORE_REC_HDR + len) == store_crc32(rec, STORE_REC_HDR + len);
    if (ok) {
        *seq = le_get32(rec + 8);
        memcpy(payload, rec + STORE_REC_HDR, len);
    }
    mbedtls_platform_zeroize(rec, sizeof rec);
    return ok;
}

bool store_slot_load(uint32_t  slot_a,
                     uint32_t  magic,
                     uint16_t  version,
                     uint8_t  *payload,
                     uint16_t  len,
                     uint32_t *seq) {
    if (len > STORE_REC_PAYLOAD) {
        return false;
    }
    uint8_t  pb[STORE_REC_PAYLOAD];
    uint32_t sa = 0, sb = 0;
    bool     va = slot_read(slot_a, magic, version, payload, len, &sa);
    bool     vb = slot_read(slot_a + FLASH_SECTOR, magic, version, pb, len, &sb);
    if (vb && (!va || sb > sa)) {
        memcpy(payload, pb, len);
        sa = sb;
    }
    mbedtls_platform_zeroize(pb, sizeof pb);
    if (va || vb) {
        *seq = sa;
    }
    return va || vb;
}

/* Where a write goes, from what the two slots hold (va, sa: slot A valid,
 * its seq; vb, sb: slot B): the older or invalid slot, slot B on equal
 * seqs, so the newer valid one (slot A on equal seqs, the one
 * store_slot_load() and store_id_load() take) stays untouched. *newest:
 * the higher seq of the two, 0 if neither is valid. False if the seq space
 * is used up (never in practice). */
static bool slot_pick(uint32_t  slot_a,
                      bool      va,
                      uint32_t  sa,
                      bool      vb,
                      uint32_t  sb,
                      uint32_t *target,
                      uint32_t *newest) {
    *target = (!va || (vb && sa < sb)) ? slot_a : slot_a + FLASH_SECTOR;
    *newest = va && vb ? (sa > sb ? sa : sb) : va ? sa : vb ? sb : 0;
    return *newest != 0xFFFFFFFEu;
}

/* Write the record (magic, version, payload, seq newest + 1) into the
 * sector target and read it back. *written: its seq, if not NULL. */
static bool slot_commit(uint32_t       target,
                        uint32_t       magic,
                        uint16_t       version,
                        const uint8_t *payload,
                        uint16_t       len,
                        uint32_t       newest,
                        uint32_t      *written) {
    size_t total = STORE_REC_HDR + len + 4u;
    le_put32(rec, magic);
    le_put16(rec + 4, version);
    le_put16(rec + 6, len);
    le_put32(rec + 8, newest + 1u);
    memcpy(rec + STORE_REC_HDR, payload, len);
    le_put32(rec + STORE_REC_HDR + len, store_crc32(rec, STORE_REC_HDR + len));

    /* Write new, verify, then mark: the magic goes in last. */
    bool ok = erase_verified(target) && program_verified(target + 4u, rec + 4, total - 4u)
              && program_verified(target, rec, 4u);
    mbedtls_platform_zeroize(rec, sizeof rec);
    if (!ok) {
        return false;
    }
    /* The whole record once more, as a boot would read it. */
    uint8_t  scratch[STORE_REC_PAYLOAD];
    uint32_t seq = 0;
    ok           = slot_read(target, magic, version, scratch, len, &seq) && seq == newest + 1u
                   && memcmp(scratch, payload, len) == 0;
    mbedtls_platform_zeroize(scratch, sizeof scratch);
    if (ok && written) {
        *written = seq;
    }
    return ok;
}

bool store_slot_write(uint32_t       slot_a,
                      uint32_t       magic,
                      uint16_t       version,
                      const uint8_t *payload,
                      uint16_t       len,
                      uint32_t      *written) {
    if (len > STORE_REC_PAYLOAD || magic == 0xFFFFFFFFu) {
        return false;
    }
    uint32_t sa = 0, sb = 0, target, newest;
    bool     va, vb;
    {
        /* Its own scope: slot_commit()'s read-back buffer can take its place. */
        uint8_t scratch[STORE_REC_PAYLOAD];
        va = slot_read(slot_a, magic, version, scratch, len, &sa);
        vb = slot_read(slot_a + FLASH_SECTOR, magic, version, scratch, len, &sb);
        mbedtls_platform_zeroize(scratch, sizeof scratch);
    }
    return slot_pick(slot_a, va, sa, vb, sb, &target, &newest)
           && slot_commit(target, magic, version, payload, len, newest, written);
}

/* --- Identity record (#21, #39, #59) ---------------------------------------- */
#define ID_MAC_OFF  (STORE_ID_SERIAL_MAX + 8u)
#define ID_CRED_OFF (ID_MAC_OFF + 6u)
_Static_assert(STORE_ID_LEN_V1 == STORE_ID_SERIAL_MAX + 8u, "identity payload layout, v1");
_Static_assert(STORE_ID_LEN_V2 == STORE_ID_LEN_V1 + 6u && ID_MAC_OFF == STORE_ID_LEN_V1,
               "identity payload layout, v2: the v1 payload, then the MAC");
_Static_assert(STORE_ID_LEN_V3 == STORE_ID_LEN_V2 + STORE_ID_CRED_LEN
                   && ID_CRED_OFF == STORE_ID_LEN_V2,
               "identity payload layout, v3: the v2 payload, then the credential");
_Static_assert(STORE_ID_LEN_MAX <= STORE_REC_PAYLOAD, "identity payload fits");
_Static_assert(sizeof(((struct store_id *)0)->eui64) == 8u, "EUI-64");
_Static_assert(sizeof(((struct store_id *)0)->mac) == 6u, "Ethernet MAC");
_Static_assert(sizeof(((struct store_id *)0)->cred) == STORE_ID_CRED_LEN, "credential");

static bool upper(char c) {
    return c >= 'A' && c <= 'Z';
}

/* Are all n bytes equal to v? */
static bool all_are(const uint8_t *p, size_t n, uint8_t v) {
    uint8_t diff = 0;
    for (size_t i = 0; i < n; i++) {
        diff |= (uint8_t)(p[i] ^ v);
    }
    return diff == 0;
}

static bool mac_zero(const uint8_t m[6]) {
    return all_are(m, 6u, 0x00);
}

bool store_id_valid(const struct store_id *id) {
    size_t n = 0;
    while (n <= STORE_ID_SERIAL_MAX && id->serial[n] != '\0') {
        char c = id->serial[n];
        if (!(upper(c) || (n >= 2u && c >= '0' && c <= '9'))) {
            return false;
        }
        n++;
    }
    /* A MAC only with has_mac, and then a unicast one (IEEE 802.3: the
     * I/G bit, bit 0 of the first octet, clear), never all zero. */
    bool mac_ok =
        id->has_mac ? !mac_zero(id->mac) && (id->mac[0] & 0x01u) == 0u : mac_zero(id->mac);
    /* A credential only with has_cred, and then not blank: all 0x00 or all
     * 0xFF is an empty or erased field, not a value (#59). */
    bool cred_ok = id->has_cred ? !all_are(id->cred, STORE_ID_CRED_LEN, 0x00)
                                      && !all_are(id->cred, STORE_ID_CRED_LEN, 0xFF)
                                : all_are(id->cred, STORE_ID_CRED_LEN, 0x00);
    /* tado's OUI first, in stored order (docs/build.md P4). */
    return n >= 3u && n <= STORE_ID_SERIAL_MAX && id->eui64[0] == 0x00 && id->eui64[1] == 0x1B
           && id->eui64[2] == 0xC5 && mac_ok && cred_ok;
}

bool store_id_pack(const struct store_id *id,
                   uint8_t                p[STORE_ID_LEN_MAX],
                   uint16_t              *version,
                   uint16_t              *len) {
    memset(p, 0, STORE_ID_LEN_MAX);
    *version = 0;
    *len     = 0;
    if (!store_id_valid(id)) {
        return false;
    }
    memcpy(p, id->serial, strlen(id->serial));
    memcpy(p + STORE_ID_SERIAL_MAX, id->eui64, 8u);
    memcpy(p + ID_MAC_OFF, id->mac, 6u); /* all zero without has_mac */
    if (id->has_cred) {
        memcpy(p + ID_CRED_OFF, id->cred, STORE_ID_CRED_LEN);
        *version = STORE_ID_V3;
        *len     = STORE_ID_LEN_V3;
    } else if (id->has_mac) {
        *version = STORE_ID_V2;
        *len     = STORE_ID_LEN_V2;
    } else {
        *version = STORE_ID_V1;
        *len     = STORE_ID_LEN_V1;
    }
    return true;
}

bool store_id_unpack(uint16_t version, const uint8_t *p, struct store_id *out) {
    memset(out, 0, sizeof *out);
    if (version != STORE_ID_V1 && version != STORE_ID_V2 && version != STORE_ID_V3) {
        return false;
    }
    memcpy(out->serial, p, STORE_ID_SERIAL_MAX); /* serial[16] stays NUL */
    size_t n = strlen(out->serial);
    for (size_t i = n; i < STORE_ID_SERIAL_MAX; i++) {
        if (p[i] != 0) {
            memset(out, 0, sizeof *out);
            return false; /* padding must be zero: one way to write a serial */
        }
    }
    memcpy(out->eui64, p + STORE_ID_SERIAL_MAX, 8u);
    if (version == STORE_ID_V2) {
        out->has_mac = true;
        memcpy(out->mac, p + ID_MAC_OFF, 6u);
    } else if (version == STORE_ID_V3) {
        /* The MAC is optional here: all zero means none (placeholder MAC,
         * src/net.c), as has_mac false packs it. */
        memcpy(out->mac, p + ID_MAC_OFF, 6u);
        out->has_mac  = !mac_zero(out->mac);
        out->has_cred = true;
        memcpy(out->cred, p + ID_CRED_OFF, STORE_ID_CRED_LEN);
    }
    if (!store_id_valid(out)) {
        mbedtls_platform_zeroize(out, sizeof *out);
        return false;
    }
    return true;
}

/* One identity slot: true if it holds a valid record (magic, header, CRC)
 * of version 1, 2 or 3; its payload, version and seq copied. A record's
 * version field holds one value, so at most one of the reads finds it; a
 * slot with another magic is read for its first 4 bytes only (once per
 * version), as by store_slot_load(). Version 3 is tried last, so the reads
 * of a slot holding a version 1 or 2 record are those from before #59. */
static bool id_slot(uint32_t addr, uint8_t p[STORE_ID_LEN_MAX], uint16_t *version, uint32_t *seq) {
    if (slot_read(addr, STORE_ID_MAGIC, STORE_ID_V2, p, STORE_ID_LEN_V2, seq)) {
        *version = STORE_ID_V2;
        return true;
    }
    if (slot_read(addr, STORE_ID_MAGIC, STORE_ID_V1, p, STORE_ID_LEN_V1, seq)) {
        *version = STORE_ID_V1;
        return true;
    }
    if (slot_read(addr, STORE_ID_MAGIC, STORE_ID_V3, p, STORE_ID_LEN_V3, seq)) {
        *version = STORE_ID_V3;
        return true;
    }
    return false;
}

bool store_id_load(struct store_id *out, uint32_t *seq, uint16_t *version) {
    uint8_t  pa[STORE_ID_LEN_MAX], pb[STORE_ID_LEN_MAX];
    uint16_t ra = 0, rb = 0;
    uint32_t sa = 0, sb = 0;
    bool     va = id_slot(FLASH_ID_A, pa, &ra, &sa);
    bool     vb = id_slot(FLASH_ID_A + FLASH_SECTOR, pb, &rb, &sb);
    bool     ok = false;
    /* The newest slot of any version, slot A on equal seq (as
     * store_slot_load()); only that one is unpacked. */
    if (vb && (!va || sb > sa)) {
        ok   = store_id_unpack(rb, pb, out);
        *seq = sb;
        ra   = rb;
    } else if (va) {
        ok   = store_id_unpack(ra, pa, out);
        *seq = sa;
    }
    /* Both may hold a credential (#59). */
    mbedtls_platform_zeroize(pa, sizeof pa);
    mbedtls_platform_zeroize(pb, sizeof pb);
    if (!ok) {
        memset(out, 0, sizeof *out);
    }
    if (version) {
        *version = ok ? ra : 0u;
    }
    return ok;
}

/* store_slot_write() with the slot choice over all versions: the newest
 * record of any version stays untouched, and the new seq is above both.
 * store_slot_write() itself sees only records of the version it writes, so
 * a version 2 write next to a single version 1 record would erase that one.
 * The slot rule and the commit steps are store_slot_write()'s
 * (slot_pick(), slot_commit()). */
bool store_id_write(const struct store_id *id, uint32_t *seq) {
    uint8_t  p[STORE_ID_LEN_MAX], scratch[STORE_ID_LEN_MAX];
    uint16_t version, len, ra = 0, rb = 0;
    uint32_t sa = 0, sb = 0, target, newest;
    if (!store_id_pack(id, p, &version, &len)) {
        return false;
    }
    bool va = id_slot(FLASH_ID_A, scratch, &ra, &sa);
    bool vb = id_slot(FLASH_ID_A + FLASH_SECTOR, scratch, &rb, &sb);
    bool ok = slot_pick(FLASH_ID_A, va, sa, vb, sb, &target, &newest)
              && slot_commit(target, STORE_ID_MAGIC, version, p, len, newest, seq);
    mbedtls_platform_zeroize(p, sizeof p);
    mbedtls_platform_zeroize(scratch, sizeof scratch);
    return ok;
}

/* --- Network record -------------------------------------------------------- */
_Static_assert(STORE_NET_LEN == 2u + 1u + 1u + CCM_KEY_LEN + 4u, "network payload layout");
_Static_assert(STORE_NET_LEN <= STORE_REC_PAYLOAD, "network payload fits");

bool store_net_allowed(const struct store_net *n) {
    return n->channel == TXGATE_TEST_CHANNEL
           && (n->channel != TXGATE_PROTECTED_CHANNEL || TXGATE_NET_ON_PROTECTED)
           && mac_pan_usable(n->pan_id);
}

bool store_net_load(struct store_net *out, uint32_t *seq) {
    uint8_t p[STORE_NET_LEN];
    bool    ok = store_slot_load(FLASH_NET_A, STORE_NET_MAGIC, STORE_NET_VERSION, p, sizeof p, seq);
    if (ok) {
        out->pan_id  = le_get16(p);
        out->channel = p[2];
        memcpy(out->key, p + 4, CCM_KEY_LEN);
        out->counter_floor = le_get32(p + 4 + CCM_KEY_LEN);
        ok                 = p[3] == 0 && store_net_allowed(out);
        if (!ok) {
            mbedtls_platform_zeroize(out, sizeof *out);
        }
    }
    mbedtls_platform_zeroize(p, sizeof p);
    return ok;
}

bool store_net_other_channel(uint8_t *channel, uint32_t *seq) {
    /* Each slot either holds no record (no magic: never written, erased,
     * or a write cut before its commit mark) or a valid one for a usable
     * PAN on the plan; anything else (a damaged record, a read error)
     * gives false, as store_net_probe() then counts it as a network that
     * may still have devices. The newest must be on another channel. */
    uint8_t  p[STORE_NET_LEN];
    uint32_t newest = 0;
    uint8_t  ch     = 0;
    bool     ok = true, any = false;
    for (unsigned i = 0; i < 2u && ok; i++) {
        uint32_t addr = FLASH_NET_A + i * FLASH_SECTOR;
        uint8_t  m[4];
        uint32_t s = 0;
        if (!store_port_read(addr, m, sizeof m)) {
            ok = false;
        } else if (le_get32(m) == STORE_NET_MAGIC) {
            ok = slot_read(addr, STORE_NET_MAGIC, STORE_NET_VERSION, p, sizeof p, &s)
                 && mac_pan_usable(le_get16(p)) && p[3] == 0 && p[2] <= TXGATE_MAX_CHANNEL;
            if (ok && (!any || s > newest)) {
                newest = s;
                ch     = p[2];
                any    = true;
            }
        }
    }
    mbedtls_platform_zeroize(p, sizeof p);
    ok = ok && any && ch != TXGATE_TEST_CHANNEL;
    if (ok) {
        *channel = ch;
        *seq     = newest;
    }
    return ok;
}

bool store_net_probe(bool *any) {
    uint8_t a[4], b[4];
    if (!store_port_read(FLASH_NET_A, a, sizeof a) || !store_port_read(FLASH_NET_B, b, sizeof b)) {
        return false;
    }
    *any = le_get32(a) == STORE_NET_MAGIC || le_get32(b) == STORE_NET_MAGIC;
    return true;
}

bool store_net_write(const struct store_net *n, uint32_t *seq) {
    if (!store_net_allowed(n)) {
        return false;
    }
    uint8_t p[STORE_NET_LEN];
    le_put16(p, n->pan_id);
    p[2] = n->channel;
    p[3] = 0;
    memcpy(p + 4, n->key, CCM_KEY_LEN);
    le_put32(p + 4 + CCM_KEY_LEN, n->counter_floor);
    bool ok = store_slot_write(FLASH_NET_A, STORE_NET_MAGIC, STORE_NET_VERSION, p, sizeof p, seq);
    mbedtls_platform_zeroize(p, sizeof p);
    return ok;
}

bool store_net_commit(const struct store_net *n, struct store_net *out, uint32_t *seq) {
    uint32_t written = 0;
    bool     ok      = store_net_write(n, &written) && store_net_load(out, seq) && *seq == written
                       && out->pan_id == n->pan_id && out->channel == n->channel
                       && memcmp(out->key, n->key, CCM_KEY_LEN) == 0
                       && out->counter_floor == n->counter_floor;
    if (!ok) {
        mbedtls_platform_zeroize(out, sizeof *out);
    }
    return ok;
}

/* --- Counter log ----------------------------------------------------------- */
static const uint32_t ctr_sector[2] = {FLASH_CTR_A, FLASH_CTR_B};

static struct {
    bool     scanned, found;
    uint32_t max;     /* highest valid entry */
    unsigned max_sec; /* sector holding it (meaningful if found): never erased */
    unsigned cur;     /* sector being appended to (after a scan: max_sec, or A) */
    unsigned next;    /* first slot after the last one not blank in cur */
} ctr;

void store_ctr_forget(void) {
    memset(&ctr, 0, sizeof ctr);
}

static bool ctr_scan(void) {
    unsigned last[2] = {0, 0}; /* one past the last slot not blank */
    store_ctr_forget();
    for (unsigned s = 0; s < 2; s++) {
        uint8_t buf[STORE_XFER_MAX];
        for (unsigned i = 0; i < STORE_CTR_ENTRIES; i += sizeof buf / STORE_CTR_ENTRY) {
            if (!store_port_read(ctr_sector[s] + i * STORE_CTR_ENTRY, buf, sizeof buf)) {
                return false;
            }
            for (unsigned k = 0; k < sizeof buf / STORE_CTR_ENTRY; k++) {
                uint32_t v = le_get32(buf + k * STORE_CTR_ENTRY);
                uint32_t w = le_get32(buf + k * STORE_CTR_ENTRY + 4);
                if (v == 0xFFFFFFFFu && w == 0xFFFFFFFFu) {
                    continue;
                }
                last[s] = i + k + 1u;
                if (v == ~w && (!ctr.found || v > ctr.max)) {
                    ctr.found   = true;
                    ctr.max     = v;
                    ctr.max_sec = s;
                    ctr.cur     = s;
                }
            }
        }
    }
    ctr.next    = last[ctr.cur];
    ctr.scanned = true;
    return true;
}

bool store_ctr_highest(uint32_t *max, bool *found) {
    if (!ctr.scanned && !ctr_scan()) {
        return false;
    }
    *found = ctr.found;
    *max   = ctr.found ? ctr.max : 0;
    return true;
}

/* Append one entry above every entry in the log. */
static bool ctr_append(uint32_t value) {
    if (!ctr.scanned && !ctr_scan()) {
        return false;
    }
    if (ctr.found && value <= ctr.max) {
        return false;
    }
    if (ctr.next >= STORE_CTR_ENTRIES) {
        /* Full: continue in the other sector. Until its first entry is
         * written, the highest one stays readable in this one. If the
         * highest entry is in the other sector (every slot here failed after
         * the last change), erasing it would lose the reservation and let a
         * reboot reuse counters: fail closed instead. The coordinator stops
         * at its limit; the next boot's scan returns to the highest entry's
         * sector, which is full, and erases this one. */
        unsigned other = ctr.cur ^ 1u;
        if (ctr.found && other == ctr.max_sec) {
            return false;
        }
        if (!erase_verified(ctr_sector[other])) {
            return false;
        }
        ctr.cur  = other;
        ctr.next = 0;
    }
    uint8_t e[STORE_CTR_ENTRY];
    le_put32(e, value);
    le_put32(e + 4, ~value);
    uint32_t addr = ctr_sector[ctr.cur] + ctr.next * STORE_CTR_ENTRY;
    ctr.next++; /* used even if the write fails: never program a slot twice */
    if (!program_verified(addr, e, sizeof e)) {
        return false;
    }
    ctr.found   = true;
    ctr.max     = value;
    ctr.max_sec = ctr.cur;
    return true;
}

#define CTR_TRIES 3u /* a failed slot is skipped, so try the next one */

static bool ctr_append_retry(uint32_t value) {
    for (unsigned t = 0; t < CTR_TRIES; t++) {
        if (ctr_append(value)) {
            return true;
        }
        if (!ctr.scanned) {
            return false; /* cannot even read the log */
        }
    }
    return false;
}

bool store_counter_boot(uint32_t floor, uint32_t *first, uint32_t *limit) {
    uint32_t max;
    bool     found;
    if (!ctr_scan() || !store_ctr_highest(&max, &found)) {
        return false;
    }
    uint32_t start = found && max > floor ? max : floor;
    if (start > UINT32_MAX - STORE_CTR_AHEAD) {
        return false; /* counter space used up: never send again */
    }
    if (!ctr_append_retry(start + STORE_CTR_AHEAD)) {
        return false;
    }
    *first = start;
    *limit = start + STORE_CTR_AHEAD;
    return true;
}

bool store_counter_due(uint32_t next, uint32_t limit) {
    return next > limit || limit - next < STORE_CTR_LOW;
}

bool store_counter_extend(uint32_t next, uint32_t *limit) {
    if (next > *limit) {
        return false; /* cannot happen: the coordinator stops at the limit */
    }
    if (!store_counter_due(next, *limit)) {
        return true;
    }
    if (next > UINT32_MAX - STORE_CTR_AHEAD || !ctr_append_retry(next + STORE_CTR_AHEAD)) {
        return false;
    }
    *limit = next + STORE_CTR_AHEAD;
    return true;
}

/* --- Config ETag record (#59) --------------------------------------------- */
_Static_assert(STORE_ETAG_LEN == 1u + 1u + 2u + STORE_ETAG_MAX, "ETag payload layout");
_Static_assert(STORE_ETAG_LEN <= STORE_REC_PAYLOAD, "ETag payload fits");
_Static_assert(sizeof(((struct store_etag *)0)->tag) == STORE_ETAG_MAX, "ETag bytes");

bool store_etag_valid(const struct store_etag *e) {
    return e->len <= STORE_ETAG_MAX && all_are(e->tag + e->len, STORE_ETAG_MAX - e->len, 0x00);
}

bool store_etag_same(const struct store_etag *a, const struct store_etag *b) {
    return a->len == b->len && memcmp(a->tag, b->tag, STORE_ETAG_MAX) == 0;
}

bool store_etag_load(struct store_etag *out, uint32_t *seq) {
    uint8_t p[STORE_ETAG_LEN];
    memset(out, 0, sizeof *out);
    bool ok = store_slot_load(FLASH_ETAG_A, STORE_ETAG_MAGIC, STORE_ETAG_VERSION, p, sizeof p, seq);
    if (ok) {
        out->len = p[0];
        memcpy(out->tag, p + 4, STORE_ETAG_MAX);
        ok = p[1] == 0 && p[2] == 0 && p[3] == 0 && store_etag_valid(out);
        if (!ok) {
            memset(out, 0, sizeof *out);
        }
    }
    return ok;
}

bool store_etag_save(const struct store_etag *e, bool *wrote, uint32_t *seq) {
    *wrote = false;
    if (!store_etag_valid(e)) {
        return false;
    }
    struct store_etag cur;
    uint32_t          cur_seq = 0;
    /* What a boot would load now; none if there is no valid record. */
    (void)store_etag_load(&cur, &cur_seq);
    if (store_etag_same(&cur, e)) {
        return true; /* nothing to change: no erase (wear) */
    }
    uint8_t p[STORE_ETAG_LEN] = {0};
    p[0]                      = e->len;
    memcpy(p + 4, e->tag, STORE_ETAG_MAX);
    uint32_t written = 0;
    *wrote           = true;
    bool ok =
        store_slot_write(FLASH_ETAG_A, STORE_ETAG_MAGIC, STORE_ETAG_VERSION, p, sizeof p, &written)
        && store_etag_load(&cur, seq) && *seq == written && store_etag_same(&cur, e);
    return ok;
}

/* --- Device list record (#61) ---------------------------------------------- */
_Static_assert(sizeof(struct store_devlist) == STORE_DEVLIST_LEN, "the struct is the payload");
_Static_assert(STORE_DEVLIST_LEN == 524u, "device list payload layout");
_Static_assert(STORE_REC_HDR + STORE_DEVLIST_LEN + 4u <= FLASH_SECTOR, "record fits a slot");
_Static_assert(STORE_DEVLIST_MAX <= 255u, "the count in one byte");

#define DL_TOTAL (STORE_REC_HDR + STORE_DEVLIST_LEN + 4u) /* 540 bytes */

static const uint32_t dl_slot[2] = {FLASH_DEVLIST_A, FLASH_DEVLIST_B};

/* CRC-32 of the bytes before p (crc, the value store_crc32() gave for
 * them; 0 for none) and p: store_crc32(a || b) == crc_more(store_crc32(a), b). */
static uint32_t crc_more(uint32_t crc, const uint8_t *p, size_t n) {
    uint32_t c = ~crc;
    while (n--) {
        c ^= *p++;
        for (unsigned b = 0; b < 8; b++) {
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        }
    }
    return ~c;
}

bool store_devlist_entry_ok(const uint8_t iid[8]) {
    return iid[0] == 0x02 && iid[1] == 0x1B && iid[2] == 0xC5;
}

/* The first n entries: each a tado device's, none twice. */
static bool dl_entries_ok(const uint8_t (*iid)[8], unsigned n) {
    for (unsigned i = 0; i < n; i++) {
        if (!store_devlist_entry_ok(iid[i])) {
            return false;
        }
        for (unsigned j = 0; j < i; j++) {
            if (memcmp(iid[i], iid[j], 8) == 0) {
                return false;
            }
        }
    }
    return true;
}

bool store_devlist_valid(const struct store_devlist *l) {
    return l->n <= STORE_DEVLIST_MAX && all_are(l->rsv, sizeof l->rsv, 0x00)
           && dl_entries_ok(l->iid, l->n)
           && all_are((const uint8_t *)l->iid + 8u * l->n, 8u * (STORE_DEVLIST_MAX - l->n), 0x00);
}

/* Byte off of the payload store_devlist_save(l, n) writes. */
static uint8_t dl_byte(const struct store_devlist *l, unsigned n, size_t off) {
    if (off < STORE_DEVLIST_ID) {
        return l->net_id[off];
    }
    if (off == STORE_DEVLIST_ID) {
        return (uint8_t)n;
    }
    if (off < STORE_DEVLIST_ID + 4u) {
        return 0;
    }
    size_t e = (off - STORE_DEVLIST_ID - 4u) / 8u;
    return e < n ? l->iid[e][(off - STORE_DEVLIST_ID - 4u) % 8u] : 0u;
}

/* One slot, read in chunks: true if it holds a record of this kind (magic,
 * version, length, CRC-32); *seq its seq. Reads only the magic of a slot
 * that is not ours. Optionally on the way: the payload into *out (garbage
 * on false), a compare with what store_devlist_save(expect, expect_n)
 * writes (false if any byte differs), and the payload's first 12 bytes
 * into head (net_id, n, rsv). */
static bool dl_scan(uint32_t                    addr,
                    uint32_t                   *seq,
                    struct store_devlist       *out,
                    const struct store_devlist *expect,
                    unsigned                    expect_n,
                    uint8_t                     head[STORE_DEVLIST_ID + 4u]) {
    uint8_t hdr[STORE_REC_HDR], buf[STORE_XFER_MAX];
    if (!store_port_read(addr, hdr, 4u) || le_get32(hdr) != STORE_DEVLIST_MAGIC) {
        return false;
    }
    if (!store_port_read(addr, hdr, sizeof hdr) || le_get16(hdr + 4) != STORE_DEVLIST_VERSION
        || le_get16(hdr + 6) != STORE_DEVLIST_LEN) {
        return false;
    }
    uint32_t crc  = crc_more(0, hdr, sizeof hdr);
    bool     same = true;
    for (size_t off = 0; off < STORE_DEVLIST_LEN; off += sizeof buf) {
        size_t k = STORE_DEVLIST_LEN - off < sizeof buf ? STORE_DEVLIST_LEN - off : sizeof buf;
        if (!store_port_read(addr + STORE_REC_HDR + (uint32_t)off, buf, k)) {
            return false;
        }
        crc = crc_more(crc, buf, k);
        if (out) {
            memcpy((uint8_t *)out + off, buf, k);
        }
        if (off == 0u && head) {
            memcpy(head, buf, STORE_DEVLIST_ID + 4u);
        }
        for (size_t i = 0; expect && i < k; i++) {
            same = same && buf[i] == dl_byte(expect, expect_n, off + i);
        }
    }
    uint8_t c[4];
    if (!store_port_read(addr + STORE_REC_HDR + STORE_DEVLIST_LEN, c, sizeof c)
        || le_get32(c) != crc) {
        return false;
    }
    *seq = le_get32(hdr + 8);
    return same;
}

/* At a boot: a read that fails once must not cost the home its device list, so
 * a slot that gives no record is read once more. */
static bool dl_read(uint32_t addr, uint32_t *seq, struct store_devlist *out) {
    return dl_scan(addr, seq, out, NULL, 0, NULL) || dl_scan(addr, seq, out, NULL, 0, NULL);
}

bool store_devlist_load(struct store_devlist *out, uint32_t *seq) {
    uint32_t sa = 0, sb = 0, s = 0;
    bool     va = dl_read(dl_slot[0], &sa, NULL);
    bool     vb = dl_read(dl_slot[1], &sb, NULL);
    /* The newest (slot A on equal seq, as store_slot_load()), read again
     * into *out: the only buffer of its size. If it can't be read any more,
     * the older one, as if it had not been readable from the start. */
    unsigned newest = vb && (!va || sb > sa) ? 1u : 0u;
    bool     ok     = (va || vb) && dl_read(dl_slot[newest], &s, out);
    if (!ok && va && vb) {
        ok = dl_read(dl_slot[1u - newest], &s, out);
    }
    ok = ok && store_devlist_valid(out);
    if (ok) {
        *seq = s;
    } else {
        memset(out, 0, sizeof *out);
    }
    return ok;
}

/* Program the record (header with seq, payload of store_devlist_save(l, n),
 * CRC-32) into the erased sector target, everything but the magic first,
 * then the magic, in chunks that never cross a page. */
static bool dl_program(uint32_t target, const struct store_devlist *l, unsigned n, uint32_t seq) {
    uint8_t hdr[STORE_REC_HDR], buf[STORE_XFER_MAX], c[4];
    le_put32(hdr, STORE_DEVLIST_MAGIC);
    le_put16(hdr + 4, STORE_DEVLIST_VERSION);
    le_put16(hdr + 6, STORE_DEVLIST_LEN);
    le_put32(hdr + 8, seq);
    uint32_t crc = crc_more(0, hdr, sizeof hdr);
    for (size_t off = 0; off < STORE_DEVLIST_LEN; off += sizeof buf) {
        size_t k = STORE_DEVLIST_LEN - off < sizeof buf ? STORE_DEVLIST_LEN - off : sizeof buf;
        for (size_t i = 0; i < k; i++) {
            buf[i] = dl_byte(l, n, off + i);
        }
        crc = crc_more(crc, buf, k);
    }
    le_put32(c, crc);
    for (size_t off = 4u; off < DL_TOTAL;) {
        size_t room = FLASH_PAGE - (target + off) % FLASH_PAGE;
        size_t k    = DL_TOTAL - off < sizeof buf ? DL_TOTAL - off : sizeof buf;
        k           = k < room ? k : room;
        for (size_t i = 0; i < k; i++) {
            size_t o = off + i;
            buf[i]   = o < STORE_REC_HDR ? hdr[o]
                       : o < STORE_REC_HDR + STORE_DEVLIST_LEN
                           ? dl_byte(l, n, o - STORE_REC_HDR)
                           : c[o - STORE_REC_HDR - STORE_DEVLIST_LEN];
        }
        if (!program_verified(target + (uint32_t)off, buf, k)) {
            return false;
        }
        off += k;
    }
    return program_verified(target, hdr, 4u); /* the commit mark */
}

bool store_devlist_save(const struct store_devlist *l, unsigned n, bool *wrote, uint32_t *seq) {
    *wrote = false;
    if (n > STORE_DEVLIST_MAX || !dl_entries_ok(l->iid, n)) {
        return false;
    }
    uint8_t  head[STORE_DEVLIST_ID + 4u] = {0};
    uint32_t sa = 0, sb = 0, s = 0, target, newest;
    bool     va = dl_scan(dl_slot[0], &sa, NULL, NULL, 0, NULL);
    bool     vb = dl_scan(dl_slot[1], &sb, NULL, NULL, 0, NULL);
    if (va || vb) {
        /* What a boot would load: the newest valid record. */
        uint32_t at = vb && (!va || sb > sa) ? dl_slot[1] : dl_slot[0];
        if (dl_scan(at, &s, NULL, l, n, head)) {
            return true; /* it holds exactly this list: no erase (wear) */
        }
        if (n == 0u
            && (memcmp(head, l->net_id, STORE_DEVLIST_ID) != 0 || head[STORE_DEVLIST_ID] == 0u)) {
            return true; /* another network's, or none listed: no device for this one */
        }
    } else if (n == 0u) {
        return true; /* no record: no device */
    }
    if (!slot_pick(dl_slot[0], va, sa, vb, sb, &target, &newest)) {
        return false;
    }
    *wrote = true;
    if (!erase_verified(target) || !dl_program(target, l, n, newest + 1u)) {
        return false;
    }
    /* Read back as a boot would read it: the target, with this list, and
     * the newest (the other slot's seq is at most newest). */
    if (!dl_scan(target, &s, NULL, l, n, NULL) || s != newest + 1u) {
        return false;
    }
    *seq = s;
    return true;
}

bool store_devlist_erase(void) {
    bool a = erase_verified(dl_slot[0]);
    bool b = erase_verified(dl_slot[1]);
    return a && b;
}

/* --- Server record (#93) ---------------------------------------------------- */
#define SRV_HDR   8u                                   /* port, host_len, 0, ca_len, 0 */
#define SRV_HOST  SRV_HDR                              /* host field offset */
#define SRV_CA    (SRV_HOST + STORE_SRV_HOST_FIELD)    /* CA field offset */
#define SRV_TOTAL (STORE_REC_HDR + STORE_SRV_LEN + 4u) /* 1624 bytes */
_Static_assert(STORE_SRV_LEN == 1608u && SRV_CA + STORE_SRV_CA_MAX == STORE_SRV_LEN,
               "server payload layout");
_Static_assert(SRV_TOTAL <= FLASH_SECTOR, "server record fits a slot");
_Static_assert(STORE_SRV_HOST_MAX < STORE_SRV_HOST_FIELD && STORE_SRV_HOST_MAX <= 255u,
               "host length in one byte, NUL inside the field");
_Static_assert(STORE_SRV_CA_MAX <= 0xFFFFu && STORE_SRV_CA_MIN <= STORE_SRV_CA_MAX,
               "CA length in two bytes");

static const uint32_t srv_slot[2] = {FLASH_SRV_A, FLASH_SRV_B};

static bool ldh(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
}

bool store_srv_host_ok(const char *host) {
    size_t n = 0, label = 0;
    for (; n < STORE_SRV_HOST_FIELD && host[n] != '\0'; n++) {
        char c = host[n];
        if (c == '.') {
            if (label == 0u || host[n - 1u] == '-') {
                return false; /* empty label, or one ending with a hyphen */
            }
            label = 0;
        } else if (!ldh(c) || (label == 0u && c == '-')) {
            return false;
        } else {
            label++; /* at most 63 (RFC 1123): the whole name is (below) */
        }
    }
    /* NUL inside the field; at least one character; the last label not
     * empty (no trailing dot) and not ending with a hyphen. */
    return n < STORE_SRV_HOST_FIELD && n >= 1u && n <= STORE_SRV_HOST_MAX && label != 0u
           && host[n - 1u] != '-';
}

bool store_srv_ca_shape_ok(const uint8_t *ca, size_t ca_len) {
    if (ca_len < STORE_SRV_CA_MIN || ca_len > STORE_SRV_CA_MAX || ca[0] != 0x30u) {
        return false;
    }
    /* X.690 8.1.3: definite length, short form below 0x80, else 0x81 or
     * 0x82 and that many length bytes (DER: the shortest form). */
    size_t body;
    size_t hdr;
    if (ca[1] < 0x80u) {
        body = ca[1];
        hdr  = 2u;
    } else if (ca[1] == 0x81u && ca[2] >= 0x80u) {
        body = ca[2];
        hdr  = 3u;
    } else if (ca[1] == 0x82u && ca[2] != 0u) {
        body = ((size_t)ca[2] << 8) | ca[3];
        hdr  = 4u;
    } else {
        return false;
    }
    return hdr + body == ca_len;
}

bool store_srv_valid(const struct store_srv *s) {
    if (s->port == 0u || !store_srv_host_ok(s->host)) {
        return false;
    }
    size_t n = strlen(s->host); /* < STORE_SRV_HOST_FIELD: store_srv_host_ok() */
    return all_are((const uint8_t *)s->host + n, STORE_SRV_HOST_FIELD - n, 0x00)
           && store_srv_ca_shape_ok(s->ca, s->ca_len)
           && all_are(s->ca + s->ca_len, STORE_SRV_CA_MAX - s->ca_len, 0x00);
}

/* Byte off of the payload store_srv_write(s) writes. s is valid, so the
 * host and CA fields are already zero after their contents. */
static uint8_t srv_byte(const struct store_srv *s, size_t off) {
    switch (off) {
        case 0:
            return (uint8_t)(s->port & 0xFFu);
        case 1:
            return (uint8_t)(s->port >> 8);
        case 2:
            return (uint8_t)strlen(s->host);
        case 4:
            return (uint8_t)(s->ca_len & 0xFFu);
        case 5:
            return (uint8_t)(s->ca_len >> 8);
        default:
            break;
    }
    if (off < SRV_HOST) {
        return 0; /* bytes 3, 6, 7 */
    }
    if (off < SRV_CA) {
        return (uint8_t)s->host[off - SRV_HOST];
    }
    return s->ca[off - SRV_CA];
}

/* One slot, read in chunks: true if it holds a record of this kind (magic,
 * version, length, CRC-32); *seq its seq. *blank: the slot's first
 * STORE_REC_HDR bytes read back all 0xFF (erased, never written); false
 * also if that read failed. Reads only those bytes of a slot that is not
 * ours. Optionally on the way: the payload into *out (header fields
 * parsed, not checked; garbage on false) or a compare with what
 * store_srv_write(expect) writes (false if any byte differs). */
static bool srv_scan(uint32_t                addr,
                     bool                   *blank,
                     uint32_t               *seq,
                     struct store_srv       *out,
                     const struct store_srv *expect) {
    uint8_t hdr[STORE_REC_HDR], buf[STORE_XFER_MAX], ph[SRV_HDR] = {0};
    *blank = false;
    if (!store_port_read(addr, hdr, sizeof hdr)) {
        return false;
    }
    *blank = all_are(hdr, sizeof hdr, 0xFF);
    if (le_get32(hdr) != STORE_SRV_MAGIC || le_get16(hdr + 4) != STORE_SRV_VERSION
        || le_get16(hdr + 6) != STORE_SRV_LEN) {
        return false;
    }
    uint32_t crc  = crc_more(0, hdr, sizeof hdr);
    bool     same = true;
    for (size_t off = 0; off < STORE_SRV_LEN; off += sizeof buf) {
        size_t k = STORE_SRV_LEN - off < sizeof buf ? STORE_SRV_LEN - off : sizeof buf;
        if (!store_port_read(addr + STORE_REC_HDR + (uint32_t)off, buf, k)) {
            return false;
        }
        crc = crc_more(crc, buf, k);
        for (size_t i = 0; i < k; i++) {
            size_t o = off + i;
            if (out) {
                if (o < SRV_HOST) {
                    ph[o] = buf[i];
                } else if (o < SRV_CA) {
                    out->host[o - SRV_HOST] = (char)buf[i];
                } else {
                    out->ca[o - SRV_CA] = buf[i];
                }
            }
            if (expect) {
                same = same && buf[i] == srv_byte(expect, o);
            }
        }
    }
    uint8_t c[4];
    if (!store_port_read(addr + STORE_REC_HDR + STORE_SRV_LEN, c, sizeof c) || le_get32(c) != crc) {
        return false;
    }
    if (out) {
        out->port   = le_get16(ph);
        out->ca_len = le_get16(ph + 4);
        /* The reserved bytes and host_len must match what a write gives:
         * one way to write each record. host_len is checked against the
         * host itself by the caller (store_srv_valid() needs it NUL
         * terminated, which the host field's last byte being 0 ensures). */
        same = same && ph[3] == 0u && ph[6] == 0u && ph[7] == 0u
               && out->host[STORE_SRV_HOST_FIELD - 1u] == '\0'
               && ph[2] == (uint8_t)strlen(out->host);
    }
    *seq = le_get32(hdr + 8);
    return same;
}

enum store_srv_result store_srv_load(struct store_srv *out, uint32_t *seq) {
    uint32_t              sa = 0, sb = 0, s = 0;
    bool                  ea = false, eb = false, m = false;
    bool                  va = srv_scan(srv_slot[0], &ea, &sa, NULL, NULL);
    bool                  vb = srv_scan(srv_slot[1], &eb, &sb, NULL, NULL);
    enum store_srv_result r;
    if (!va && !vb) {
        /* Nothing valid: "no record" only if both headers are erased, so
         * a damaged record (a flipped bit in its magic, a write cut after
         * its header) is never taken for none (server_cfg.h: no fallback
         * to the build values then). */
        r = ea && eb ? STORE_SRV_NONE : STORE_SRV_BAD;
    } else {
        /* The newest (slot A on equal seq, as store_slot_load()), read
         * again into *out: the only buffer of its size. */
        bool ok = srv_scan(vb && (!va || sb > sa) ? srv_slot[1] : srv_slot[0], &m, &s, out, NULL)
                  && store_srv_valid(out);
        r       = ok ? STORE_SRV_OK : STORE_SRV_BAD;
    }
    if (r == STORE_SRV_OK) {
        *seq = s;
    } else {
        memset(out, 0, sizeof *out);
    }
    return r;
}

/* Program the record (header with seq, payload of store_srv_write(s),
 * CRC-32) into the erased sector target, everything but the magic first,
 * then the magic, in chunks that never cross a page. */
static bool srv_program(uint32_t target, const struct store_srv *s, uint32_t seq) {
    uint8_t hdr[STORE_REC_HDR], buf[STORE_XFER_MAX], c[4];
    le_put32(hdr, STORE_SRV_MAGIC);
    le_put16(hdr + 4, STORE_SRV_VERSION);
    le_put16(hdr + 6, STORE_SRV_LEN);
    le_put32(hdr + 8, seq);
    uint32_t crc = crc_more(0, hdr, sizeof hdr);
    for (size_t off = 0; off < STORE_SRV_LEN; off += sizeof buf) {
        size_t k = STORE_SRV_LEN - off < sizeof buf ? STORE_SRV_LEN - off : sizeof buf;
        for (size_t i = 0; i < k; i++) {
            buf[i] = srv_byte(s, off + i);
        }
        crc = crc_more(crc, buf, k);
    }
    le_put32(c, crc);
    for (size_t off = 4u; off < SRV_TOTAL;) {
        size_t room = FLASH_PAGE - (target + off) % FLASH_PAGE;
        size_t k    = SRV_TOTAL - off < sizeof buf ? SRV_TOTAL - off : sizeof buf;
        k           = k < room ? k : room;
        for (size_t i = 0; i < k; i++) {
            size_t o = off + i;
            buf[i]   = o < STORE_REC_HDR                   ? hdr[o]
                       : o < STORE_REC_HDR + STORE_SRV_LEN ? srv_byte(s, o - STORE_REC_HDR)
                                                           : c[o - STORE_REC_HDR - STORE_SRV_LEN];
        }
        if (!program_verified(target + (uint32_t)off, buf, k)) {
            return false;
        }
        off += k;
    }
    return program_verified(target, hdr, 4u); /* the commit mark */
}

bool store_srv_write(const struct store_srv *s, uint32_t *seq) {
    if (!store_srv_valid(s)) {
        return false;
    }
    uint32_t sa = 0, sb = 0, got = 0, target, newest;
    bool     ea, eb, m;
    bool     va = srv_scan(srv_slot[0], &ea, &sa, NULL, NULL);
    bool     vb = srv_scan(srv_slot[1], &eb, &sb, NULL, NULL);
    if (!slot_pick(srv_slot[0], va, sa, vb, sb, &target, &newest) || !erase_verified(target)
        || !srv_program(target, s, newest + 1u)) {
        return false;
    }
    /* Read back as a boot would read it: the target, with this record, and
     * the newest (the other slot's seq is at most newest). */
    if (!srv_scan(target, &m, &got, NULL, s) || got != newest + 1u) {
        return false;
    }
    if (seq) {
        *seq = got;
    }
    return true;
}

/* --- Factory reset ------------------------------------------------------------- */
bool store_factory_reset(void) {
    /* Network first: see store.h. */
    static const uint32_t order[] = {FLASH_NET_A, FLASH_NET_B, FLASH_CTR_A, FLASH_CTR_B};
    bool                  ok      = true;
    for (unsigned i = 0; ok && i < sizeof order / sizeof order[0]; i++) {
        ok = erase_verified(order[i]);
    }
    store_ctr_forget(); /* the log is read again before its next use */
    return ok;
}
