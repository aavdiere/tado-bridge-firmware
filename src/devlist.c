/* The devices of our network kept over reboots (#61). See devlist.h. */
#include "devlist.h"

#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"

#include <string.h>

/* The list in RAM. Written by the radio task alone (devlist_bind(),
 * devlist_heard()) under `gen`; read by the radio task (its own) and by
 * the net task under `gen`. Entries only ever go after list.n, except when
 * devlist_bind() empties the list for a new network. */
static struct store_devlist list;
/* A sequence lock over `list`, one writer: odd while the radio task changes
 * it, +2 per change. The net task copies an entry only between two equal
 * even reads. No critical section: the radio task never waits for it. */
static uint32_t gen;
static bool     ready; /* release/acquire, as etag_ready() */

/* Radio task only. */
static bool     flash;                       /* the flash was read at boot: write changes */
static bool     bound;                       /* list.net_id is the active network's */
static bool     loaded_ok;                   /* a valid record was loaded at boot ... */
static uint8_t  loaded_id[STORE_DEVLIST_ID]; /* ... for this network ... */
static unsigned loaded_n;                    /* ... with this many devices */
static bool     first_bind;                  /* devlist_bind() has not run since the boot */
static unsigned saved;                       /* the flash holds the first `saved` entries */
static unsigned paired_hi;                   /* entries below this include a paired device */
static bool     failed;                      /* the last write failed */
static uint32_t last_ms;                     /* the boot, or the last write started or failed */
static uint32_t refused;                     /* not added: full */
static bool     erased;                      /* devlist_erase() ran: nothing more */

void devlist_net_id(uint16_t      pan,
                    uint8_t       channel,
                    const uint8_t key[16],
                    uint8_t       id[STORE_DEVLIST_ID]) {
    static const char tag[] = "tado-bridge device list v1";
    uint8_t           in[sizeof tag - 1u + 3u + 16u], h[32];
    memcpy(in, tag, sizeof tag - 1u);
    in[sizeof tag - 1u]      = (uint8_t)pan;
    in[sizeof tag - 1u + 1u] = (uint8_t)(pan >> 8);
    in[sizeof tag - 1u + 2u] = channel;
    memcpy(in + sizeof tag - 1u + 3u, key, 16u);
    (void)mbedtls_sha256(in, sizeof in, h, 0);
    memcpy(id, h, STORE_DEVLIST_ID);
    mbedtls_platform_zeroize(in, sizeof in); /* it holds the key */
    mbedtls_platform_zeroize(h, sizeof h);
}

/* Radio task: change `list` under the sequence lock. */
static void lock(void) {
    uint32_t g = __atomic_load_n(&gen, __ATOMIC_RELAXED);
    __atomic_store_n(&gen, g + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static void unlock(void) {
    uint32_t g = __atomic_load_n(&gen, __ATOMIC_RELAXED);
    __atomic_store_n(&gen, g + 1u, __ATOMIC_RELEASE);
}

void devlist_boot(bool flash_ok, uint32_t now_ms, struct devlist_boot_info *info) {
    uint32_t seq = 0;
    lock();
    loaded_ok = flash_ok && store_devlist_load(&list, &seq);
    loaded_n  = loaded_ok ? list.n : 0u;
    memset(loaded_id, 0, sizeof loaded_id);
    if (loaded_ok) {
        memcpy(loaded_id, list.net_id, STORE_DEVLIST_ID);
    }
    /* Not this network's yet: nothing listed until devlist_bind(). The
     * loaded devices stay in `list` (n 0) for the first bind to take. */
    list.n = 0;
    unlock();
    *info = (struct devlist_boot_info){
        .flash = flash_ok, .found = loaded_ok, .n = loaded_n, .seq = loaded_ok ? seq : 0u};
    flash      = flash_ok;
    bound      = false;
    first_bind = true;
    saved      = 0;
    paired_hi  = 0;
    failed     = false;
    last_ms    = now_ms;
    refused    = 0;
    erased     = false;
}

enum devlist_bind_rc devlist_bind(const uint8_t net_id[STORE_DEVLIST_ID]) {
    if (bound && memcmp(list.net_id, net_id, STORE_DEVLIST_ID) == 0) {
        return DEVLIST_BIND_SAME;
    }
    bool take = first_bind && loaded_ok && memcmp(loaded_id, net_id, STORE_DEVLIST_ID) == 0;
    enum devlist_bind_rc rc = take        ? DEVLIST_BIND_LOADED
                              : loaded_ok ? DEVLIST_BIND_OTHER
                                          : DEVLIST_BIND_NONE;
    lock();
    if (take) {
        list.n = (uint8_t)loaded_n; /* the loaded entries are still in place */
    } else {
        memset(&list, 0, sizeof list);
        memcpy(list.net_id, net_id, STORE_DEVLIST_ID);
    }
    unlock();
    first_bind = false; /* a later bind (a new network) never takes the record */
    bound      = !erased;
    saved      = list.n; /* what a boot loads for this network now */
    paired_hi  = 0;
    failed     = false;
    return rc;
}

void devlist_publish(void) {
    __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
}

/* The entry of iid, or list.n if it is not listed. */
static unsigned index_of(const uint8_t iid[8]) {
    unsigned i = 0;
    while (i < list.n && memcmp(list.iid[i], iid, 8) != 0) {
        i++;
    }
    return i;
}

static bool listed(const uint8_t iid[8]) {
    return index_of(iid) < list.n;
}

void devlist_heard(const uint8_t ipv6[16], bool paired) {
    static const uint8_t ll[8] = {0xFE, 0x80, 0, 0, 0, 0, 0, 0};
    const uint8_t       *iid   = ipv6 + 8;
    if (!bound || memcmp(ipv6, ll, sizeof ll) != 0 || !store_devlist_entry_ok(iid)) {
        return;
    }
    unsigned i = index_of(iid);
    if (i < list.n) {
        /* Listed when its d/pair went (devlist_take()), or by an uplink:
         * its pairing makes a write not yet done due at once. */
        if (paired && i + 1u > paired_hi) {
            paired_hi = i + 1u;
        }
        return;
    }
    if (list.n >= STORE_DEVLIST_MAX) {
        refused++;
        return;
    }
    lock();
    memcpy(list.iid[list.n], iid, 8);
    list.n++;
    unlock();
    if (paired) {
        paired_hi = list.n;
    }
}

bool devlist_room(const uint8_t ipv6[16]) {
    return !bound || list.n < STORE_DEVLIST_MAX || listed(ipv6 + 8);
}

bool devlist_take(const uint8_t ipv6[16]) {
    if (!devlist_room(ipv6)) {
        refused++;
        return false;
    }
    devlist_heard(ipv6, false);
    return true;
}

bool devlist_due(uint32_t now_ms, bool pairing) {
    return flash && bound && list.n != saved
           && ((paired_hi > saved && !failed) || (!pairing && now_ms - last_ms >= DEVLIST_GAP_MS));
}

enum devlist_run_rc devlist_run(uint32_t now_ms, bool pairing, unsigned *n, uint32_t *seq) {
    *n   = 0;
    *seq = 0;
    if (!devlist_due(now_ms, pairing)) {
        return DEVLIST_RUN_IDLE;
    }
    /* Entries below k never change while the list is bound, and
     * devlist_bind() does not run inside flash work: a device heard
     * during the write goes after them, into a later write. */
    unsigned k     = list.n;
    bool     wrote = false;
    *n             = k;
    devlist_port_area(true);
    bool ok = store_devlist_save(&list, k, &wrote, seq);
    devlist_port_area(false);
    if (wrote || !ok) {
        last_ms = now_ms;
    }
    failed = !ok;
    if (!ok) {
        return DEVLIST_RUN_FAILED;
    }
    saved = k;
    return wrote ? DEVLIST_RUN_WRITTEN : DEVLIST_RUN_SAME;
}

bool devlist_erase(void) {
    erased = true;
    bound  = false; /* nothing added or due from now on */
    devlist_port_area(true);
    bool ok = store_devlist_erase();
    devlist_port_area(false);
    return ok;
}

void devlist_state(struct devlist_state *s) {
    *s = (struct devlist_state){.bound = bound, .n = list.n, .saved = saved, .refused = refused};
}

bool devlist_ready(void) {
    return __atomic_load_n(&ready, __ATOMIC_ACQUIRE);
}

unsigned devlist_count(void) {
    if (!devlist_ready()) {
        return 0;
    }
    return __atomic_load_n(&list.n, __ATOMIC_ACQUIRE);
}

bool devlist_entry(unsigned i, uint8_t iid[8]) {
    if (!devlist_ready()) {
        return false;
    }
    uint32_t g1 = __atomic_load_n(&gen, __ATOMIC_ACQUIRE);
    if (g1 & 1u) {
        return false;
    }
    unsigned n  = __atomic_load_n(&list.n, __ATOMIC_RELAXED);
    bool     ok = i < n && i < STORE_DEVLIST_MAX;
    for (unsigned b = 0; ok && b < 8u; b++) {
        iid[b] = __atomic_load_n(&list.iid[i][b], __ATOMIC_RELAXED);
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return ok && __atomic_load_n(&gen, __ATOMIC_RELAXED) == g1;
}
