/* The config ETag kept over reboots (#59). See etag.h. */
#include "etag.h"

#include <string.h>

/* The net task's value. Written by the radio task in etag_boot() before
 * `ready` (release), afterwards by the net task alone, in etag_set() under
 * `gen`; read by the net task (its own value) and by the radio task under
 * `gen`. */
static struct store_etag want;
/* A sequence lock over `want`, one writer: odd while the net task changes
 * it, +2 per change. The radio task copies `want` only between two equal
 * even reads, so it never writes half of one value and half of another to
 * the flash. No critical section: the radio task's interrupts are never
 * masked for it. */
static uint32_t gen;
static bool     ready; /* release/acquire, as identity_state() */

/* Radio task only. */
static bool     flash;    /* the flash was read at boot: write changes */
static uint32_t done;     /* the gen whose value the flash holds */
static bool     tried;    /* a write was started since boot */
static uint32_t tried_at; /* ... at this time (ms) */

void etag_boot(bool flash_ok, struct etag_boot_info *info) {
    uint32_t seq = 0;
    memset(&want, 0, sizeof want);
    bool found = flash_ok && store_etag_load(&want, &seq);
    *info      = (struct etag_boot_info){
        .flash = flash_ok, .found = found, .len = want.len, .seq = found ? seq : 0u};
    flash = flash_ok;
    done  = 0;
    tried = false;
    __atomic_store_n(&gen, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
}

bool etag_ready(void) {
    return __atomic_load_n(&ready, __ATOMIC_ACQUIRE);
}

bool etag_due(uint32_t now_ms) {
    uint32_t g = __atomic_load_n(&gen, __ATOMIC_ACQUIRE);
    return flash && etag_ready() && g != done && (g & 1u) == 0u
           && (!tried || now_ms - tried_at >= ETAG_WRITE_GAP_MS);
}

/* Radio task: a whole copy of `want`, or false while the net task changes it. */
static bool want_copy(struct store_etag *out, uint32_t *g) {
    uint32_t g1 = __atomic_load_n(&gen, __ATOMIC_ACQUIRE);
    if (g1 & 1u) {
        return false;
    }
    const uint8_t *src = (const uint8_t *)&want;
    uint8_t       *dst = (uint8_t *)out;
    for (size_t i = 0; i < sizeof want; i++) {
        dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    *g = g1;
    return __atomic_load_n(&gen, __ATOMIC_RELAXED) == g1;
}

enum etag_run_rc etag_run(uint32_t now_ms, uint8_t *len, uint32_t *seq) {
    struct store_etag e;
    uint32_t          g = 0;
    *len                = 0;
    *seq                = 0;
    if (!etag_due(now_ms) || !want_copy(&e, &g)) {
        return ETAG_RUN_IDLE;
    }
    *len       = e.len;
    bool wrote = false;
    etag_port_area(true);
    bool ok = store_etag_save(&e, &wrote, seq);
    etag_port_area(false);
    if (wrote || !ok) {
        /* The gap starts with every write, and with every failure, so a
         * failing flash is not retried on every pass of the loop. */
        tried    = true;
        tried_at = now_ms;
    }
    if (!ok) {
        return ETAG_RUN_FAILED;
    }
    done = g;
    return wrote ? ETAG_RUN_WRITTEN : ETAG_RUN_SAME;
}

bool etag_get(struct store_etag *e) {
    memset(e, 0, sizeof *e);
    if (!etag_ready()) {
        return false;
    }
    *e = want; /* the net task is its only writer */
    return true;
}

/* Net task: change `want` under the sequence lock. */
static bool want_set(const struct store_etag *e) {
    if (!etag_ready() || !store_etag_valid(e)) {
        return false;
    }
    if (store_etag_same(&want, e)) {
        return true; /* the radio task's view is already this value */
    }
    uint32_t g = __atomic_load_n(&gen, __ATOMIC_RELAXED);
    __atomic_store_n(&gen, g + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    const uint8_t *src = (const uint8_t *)e;
    uint8_t       *dst = (uint8_t *)&want;
    for (size_t i = 0; i < sizeof want; i++) {
        __atomic_store_n(&dst[i], src[i], __ATOMIC_RELAXED);
    }
    __atomic_store_n(&gen, g + 2u, __ATOMIC_RELEASE);
    return true;
}

bool etag_set(const uint8_t *tag, uint8_t len) {
    if (tag == NULL || len == 0u || len > STORE_ETAG_MAX) {
        return false;
    }
    struct store_etag e = {.len = len};
    memcpy(e.tag, tag, len);
    return want_set(&e);
}

bool etag_clear(void) {
    static const struct store_etag none = {0};
    return want_set(&none);
}
