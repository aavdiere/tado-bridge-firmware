#ifndef MINUTE_SLOTS_H
#define MINUTE_SLOTS_H

#include <stdbool.h>
#include <stdint.h>

/* Spreads the once-a-minute report over the minute (owner decision
 * 2026-12-15, docs/README.md "Project decisions"; open-questions.md row 45).
 * The RTT up buffer holds 1 KB (src/rtt.c) and the whole report is several
 * KB, so written in one burst its tail was dropped. Instead the report is cut
 * into steps of at most two lines (about 400 bytes) and one step is written
 * every MINUTE_SLOT_MS, the first right at the minute's start.
 *
 * Hardware independent: the caller keeps a struct minute_slots, calls
 * minute_slots_begin() at the minute's start and then, on every pass of its
 * loop, minute_slots_next(); a step number >= 0 means "write that step now".
 * Times are the caller's tick count (1 tick = 1 ms, configTICK_RATE_HZ); the
 * comparison is wrap-safe. A step that has nothing to write simply writes
 * nothing. Tests: tests/host/test_minute_slots.c. */
#define MINUTE_SLOT_MS 4000u

struct minute_slots {
    uint32_t next; /* tick of the next step */
    uint8_t  step; /* the next step's number */
    uint8_t  n;    /* steps in all; 0 = idle */
};

/* Start a minute of n steps; the first is due at now. */
static inline void minute_slots_begin(struct minute_slots *s, uint32_t now, uint8_t n) {
    s->next = now;
    s->step = 0;
    s->n    = n;
}

/* The step to write at tick now, or -1 if none is due. Each step is returned
 * once; the next is due MINUTE_SLOT_MS after this call (so a late pass
 * delays the rest, never writes two steps at once). */
static inline int minute_slots_next(struct minute_slots *s, uint32_t now) {
    if (s->step >= s->n || (int32_t)(now - s->next) < 0) {
        return -1;
    }
    s->next = now + MINUTE_SLOT_MS;
    return s->step++;
}

/* Every step has been handed out. */
static inline bool minute_slots_done(const struct minute_slots *s) {
    return s->step >= s->n;
}

#endif
