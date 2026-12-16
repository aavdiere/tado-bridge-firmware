/* Clear channel assessment from RSSI samples: see cca.h. Interrupt-safe
 * (no state outside *c), so the Enhanced ACK's listen (src/cc110l.c) uses
 * it from the GDO2 interrupt. */
#include "cca.h"

void cca_begin(struct cca *c, uint32_t now_us, int thr_dbm) {
    c->begin_us    = now_us;
    c->last_us     = now_us;
    c->samples     = 0;
    c->max_gap_us  = 0;
    c->max_x2      = -2 * 200;
    c->thr_x2      = 2 * thr_dbm;
    c->hit         = false;
    c->read_failed = false;
}

void cca_sample(struct cca *c, uint32_t now_us, bool ok, int x2) {
    uint32_t gap = now_us - c->last_us;
    if (gap > c->max_gap_us) {
        c->max_gap_us = gap;
    }
    c->last_us = now_us;
    if (!ok) {
        c->read_failed = true;
        return;
    }
    c->samples++;
    if (x2 > c->max_x2) {
        c->max_x2 = x2;
    }
    if (x2 >= c->thr_x2) {
        c->hit = true;
    }
}

enum cca_verdict cca_verdict(const struct cca *c, uint32_t now_us) {
    if (c->read_failed) {
        return CCA_BUSY_READ;
    }
    if (c->hit) {
        return CCA_BUSY_RSSI;
    }
    if (c->samples == 0 || c->max_gap_us > CCA_GAP_MAX_US || now_us - c->last_us > CCA_GAP_MAX_US) {
        return CCA_BUSY_GAP;
    }
    if (now_us - c->begin_us < CCA_MIN_US) {
        return CCA_BUSY_SHORT;
    }
    return CCA_CLEAR;
}
