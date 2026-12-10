/* Uplinks of a joiner held until its joiner report has gone. See
 * uplink_hold.h. */
#include "uplink_hold.h"

#include <string.h>

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* The length of the held uplink at off. */
static size_t len_at(const struct uplink_hold *h, size_t off) {
    return (size_t)(h->buf[off] | h->buf[off + 1u] << 8);
}

void uplink_hold_init(struct uplink_hold *h) {
    memset(h, 0, sizeof *h);
}

unsigned uplink_hold_count(const struct uplink_hold *h) {
    unsigned n = 0;
    for (size_t off = 0; off < h->used; off += UPLINK_HOLD_ENTRY + len_at(h, off)) {
        n++;
    }
    return n;
}

/* The hold has an uplink of the device at ipv6. */
static bool has(const struct uplink_hold *h, const uint8_t *ipv6) {
    size_t off = 0;
    while (off < h->used) {
        size_t len = len_at(h, off);
        if (memcmp(h->buf + off + UPLINK_HOLD_ENTRY + UPLINK_HOLD_SRC, ipv6, 16) == 0) {
            return true;
        }
        off += UPLINK_HOLD_ENTRY + len;
    }
    return false;
}

/* Held uplinks whose time has come, in order. A device's uplinks are in
 * the order they arrived and the older ones reach UPLINK_HOLD_MS first, so
 * none of them overtakes an older one of the same device. False if a
 * deliver() failed. */
static bool release(struct uplink_hold *h, const struct uplink_hold_io *io, uint32_t now_ms) {
    size_t off = 0;
    while (off < h->used) {
        size_t         len = len_at(h, off);
        size_t         sz  = UPLINK_HOLD_ENTRY + len;
        const uint8_t *m   = h->buf + off + UPLINK_HOLD_ENTRY;
        uint32_t       age = now_ms - rd32(h->buf + off + 2u);
        bool           cap = age >= UPLINK_HOLD_MS;
        if (!cap && io->held(io->ctx, m + UPLINK_HOLD_SRC)) {
            off += sz;
            continue;
        }
        struct uplink_hold_rel rel = {.held_ms = age, .capped = cap};
        if (!io->deliver(io->ctx, m, len, &rel)) {
            return false;
        }
        h->released++;
        h->capped += cap ? 1u : 0u;
        memmove(h->buf + off, h->buf + off + sz, h->used - off - sz);
        h->used -= sz;
        memset(h->buf + h->used, 0, sz);
    }
    return true;
}

void uplink_hold_run(struct uplink_hold          *h,
                     const struct uplink_hold_io *io,
                     uint8_t                     *buf,
                     size_t                       cap,
                     uint32_t                     now_ms) {
    if (!release(h, io, now_ms)) {
        return;
    }
    size_t n;
    while ((n = io->peek(io->ctx, buf, cap)) != 0) {
        const uint8_t         *src  = buf + UPLINK_HOLD_SRC;
        bool                   hold = n >= RELAY_HDR_LEN && (has(h, src) || io->held(io->ctx, src));
        bool                   waited = h->head_waits;
        struct uplink_hold_rel rel    = {.held_ms = waited ? now_ms - h->head_t0 : 0u};
        if (hold) {
            rel.capped = rel.held_ms >= UPLINK_HOLD_MS;
            if (!rel.capped) {
                if (h->used + UPLINK_HOLD_ENTRY + n > sizeof h->buf) {
                    /* No room: it waits here, and the queue behind it. */
                    if (!waited) {
                        h->head_waits = true;
                        h->head_t0    = now_ms;
                    }
                    return;
                }
                /* Aside, with the time it first waited. */
                uint32_t t0 = waited ? h->head_t0 : now_ms;
                uint8_t *e  = h->buf + h->used;
                e[0]        = (uint8_t)n;
                e[1]        = (uint8_t)(n >> 8);
                e[2]        = (uint8_t)t0;
                e[3]        = (uint8_t)(t0 >> 8);
                e[4]        = (uint8_t)(t0 >> 16);
                e[5]        = (uint8_t)(t0 >> 24);
                memcpy(e + UPLINK_HOLD_ENTRY, buf, n);
                h->used += UPLINK_HOLD_ENTRY + n;
                h->held++;
                h->head_waits = false;
                io->pop(io->ctx);
                if (io->on_hold) {
                    io->on_hold(io->ctx, buf, n);
                }
                continue;
            }
            /* Waited UPLINK_HOLD_MS at the head: it goes. Its device has
             * nothing left in the hold: what it had went there before this
             * one began to wait, so it reached UPLINK_HOLD_MS first and
             * release() handed it on above. */
        }
        /* Not held (any more): it goes, also after it waited at the head
         * (its device's report went meanwhile, or the session ended). */
        if (!io->deliver(io->ctx, buf, n, hold || waited ? &rel : NULL)) {
            return; /* kept at the head; head_waits and head_t0 stay */
        }
        if (hold || waited) {
            h->released++;
            h->capped += rel.capped ? 1u : 0u;
        }
        h->head_waits = false;
        io->pop(io->ctx);
    }
}
