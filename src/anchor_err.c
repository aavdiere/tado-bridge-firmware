/* The minute summary of the CSL anchor error (S2-1, #68): src/anchor_err.h. */
#include "anchor_err.h"

#include "csl_guard.h"

#include <stdio.h>
#include <string.h>

_Static_assert(ANCHOR_ERR_PPM == CSL_GUARD_PPM, "base is the part the guard's drift term leaves");

void anchor_err_add(struct anchor_err_minute *m, uint8_t slot, int32_t err_us, uint32_t age_ms) {
    if (m->n >= ANCHOR_ERR_SAMPLES) {
        if (m->lost < UINT16_MAX) {
            m->lost++;
        }
        return;
    }
    uint32_t age_s = age_ms / 1000u;
    m->s[m->n++]   = (struct anchor_err_sample){
        .err_us = err_us,
        .age_s  = age_s > UINT16_MAX ? UINT16_MAX : (uint16_t)age_s,
        .slot   = slot,
    };
}

static bool before(const struct anchor_err_sample *a, const struct anchor_err_sample *b) {
    return a->slot < b->slot || (a->slot == b->slot && a->err_us < b->err_us);
}

/* Insertion sort: at most 48 samples, once a minute, in the radio task's
 * quiet moment (about 1200 comparisons at worst). */
void anchor_err_sort(struct anchor_err_minute *m) {
    for (unsigned i = 1; i < m->n; i++) {
        struct anchor_err_sample x = m->s[i];
        unsigned                 j = i;
        while (j > 0 && before(&x, &m->s[j - 1u])) {
            m->s[j] = m->s[j - 1u];
            j--;
        }
        m->s[j] = x;
    }
}

/* The end of the device (slot) whose samples start at i. */
static unsigned group_end(const struct anchor_err_minute *m, unsigned i) {
    unsigned j = i;
    while (j < m->n && m->s[j].slot == m->s[i].slot) {
        j++;
    }
    return j;
}

unsigned anchor_err_devices(const struct anchor_err_minute *m) {
    unsigned d = 0;
    for (unsigned i = 0; i < m->n; i = group_end(m, i)) {
        d++;
    }
    return d;
}

/* One device's entry, samples [i, j): " s<slot> n<count> min/med/max age
 * <oldest s> base <us>;". */
static int entry(const struct anchor_err_minute *m, unsigned i, unsigned j, char *b, size_t cap) {
    uint16_t age  = 0;
    int32_t  base = INT32_MIN;
    for (unsigned k = i; k < j; k++) {
        const struct anchor_err_sample *s = &m->s[k];
        int32_t mag = s->err_us < 0 ? -s->err_us : s->err_us; /* |err| < 500001 */
        int32_t x   = mag - (int32_t)(ANCHOR_ERR_PPM * s->age_s);
        age         = s->age_s > age ? s->age_s : age;
        base        = x > base ? x : base;
    }
    return snprintf(b,
                    cap,
                    " s%u n%u %+ld/%+ld/%+ld age %u base %+ld;",
                    (unsigned)m->s[i].slot,
                    j - i,
                    (long)m->s[i].err_us,
                    (long)m->s[i + (j - i - 1u) / 2u].err_us,
                    (long)m->s[j - 1u].err_us,
                    (unsigned)age,
                    (long)base);
}

/* Room kept at the end of the last line for the count of devices not
 * shown. */
#define TRAILER_MAX 24u

bool anchor_err_line(const struct anchor_err_minute *m, unsigned *pos, bool last, char *out) {
    int len;
    if (*pos == 0u) {
        if (m->n == 0u && m->lost == 0u && m->first == 0u && m->no_stamp == 0u) {
            return false;
        }
        len = snprintf(out,
                       ANCHOR_ERR_LINE_MAX + 1u,
                       "csl: 60 s anchor err us (new %u, no stamp %u, not kept %u):",
                       (unsigned)m->first,
                       (unsigned)m->no_stamp,
                       (unsigned)m->lost);
    } else {
        if (*pos - 1u >= m->n) {
            return false;
        }
        len = snprintf(out, ANCHOR_ERR_LINE_MAX + 1u, "csl: 60 s anchor err us, more:");
    }
    unsigned i = *pos == 0u ? 0u : *pos - 1u;
    while (i < m->n) {
        char     e[64];
        unsigned j    = group_end(m, i);
        int      el   = entry(m, i, j, e, sizeof e);
        unsigned room = ANCHOR_ERR_LINE_MAX - (unsigned)len;
        /* The last line keeps room for the count unless this is the last
         * device. */
        unsigned need = (unsigned)el + (last && j < m->n ? TRAILER_MAX : 0u);
        if (el <= 0 || need > room) {
            break;
        }
        memcpy(out + len, e, (size_t)el + 1u);
        len += el;
        i = j;
    }
    if (last && i < m->n) {
        unsigned rest = 0;
        for (unsigned k = i; k < m->n; k = group_end(m, k)) {
            rest++;
        }
        snprintf(out + len, ANCHOR_ERR_LINE_MAX + 1u - (size_t)len, " +%u slots not shown", rest);
        i = m->n;
    }
    *pos = i + 1u;
    return true;
}

/* --- Wake train phase (#91) ------------------------------------------------- */
/* " s<slot> <+ppm.d>": tenths of a ppm, rounded half away from zero. */
static int drift_entry(uint8_t slot, int16_t mppm, char *b, size_t cap) {
    int32_t t   = ((int32_t)mppm + (mppm < 0 ? -50 : 50)) / 100;
    int32_t mag = t < 0 ? -t : t;
    return snprintf(b,
                    cap,
                    " s%u %c%ld.%ld",
                    (unsigned)slot,
                    t < 0 ? '-' : '+',
                    (long)(mag / 10),
                    (long)(mag % 10));
}

bool anchor_drift_line(const struct anchor_drift_minute *m, unsigned *pos, bool last, char *out) {
    int len;
    if (*pos == 0u) {
        if (m->anchored == 0u && m->n == 0u && m->drift_kept == 0u) {
            return false;
        }
        len = snprintf(out,
                       ANCHOR_ERR_LINE_MAX + 1u,
                       "csl: 60 s phase: short trains %lu, steered %lu (mean %lu us), no drift "
                       "estimate %lu, wide %lu, drift kept %lu; drift ppm:",
                       (unsigned long)m->anchored,
                       (unsigned long)m->steered,
                       (unsigned long)(m->steered ? m->shift_us / m->steered : 0u),
                       (unsigned long)m->no_drift,
                       (unsigned long)m->wide,
                       (unsigned long)m->drift_kept);
    } else {
        if (*pos - 1u >= m->n) {
            return false;
        }
        len = snprintf(out, ANCHOR_ERR_LINE_MAX + 1u, "csl: drift ppm, more:");
    }
    unsigned i = *pos == 0u ? 0u : *pos - 1u;
    while (i < m->n) {
        char     e[24];
        int      el   = drift_entry(m->slot[i], m->mppm[i], e, sizeof e);
        unsigned room = ANCHOR_ERR_LINE_MAX - (unsigned)len;
        unsigned need = (unsigned)el + (last && i + 1u < m->n ? TRAILER_MAX : 0u);
        if (el <= 0 || need > room) {
            break;
        }
        memcpy(out + len, e, (size_t)el + 1u);
        len += el;
        i++;
    }
    if (last && i < m->n) {
        snprintf(
            out + len, ANCHOR_ERR_LINE_MAX + 1u - (size_t)len, " +%u slots not shown", m->n - i);
        i = m->n;
    }
    *pos = i + 1u;
    return true;
}
