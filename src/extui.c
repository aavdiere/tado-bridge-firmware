/* z/extui (#65 step 2). See extui.h.
 *
 * The requests, the record format and the decision whether to write are
 * ported from freedo: tado/build_extui.go (encodeAttrRecords,
 * parseAttrRecords, BuildExtuiWriteCoAP, extuiDefaultEndpoints),
 * tado/build_resources.go:102-128 (BuildGetCoAP) and tado/extui_read.go
 * (noteExtuiRead, extuiHolds; freedo 9dcb9b8).
 * Copyright 2026 The freedo contributors. Licensed under the Apache License,
 * Version 2.0; see https://www.apache.org/licenses/LICENSE-2.0. Changes for
 * this project: C, no allocation; the bridge reads a device when it pairs
 * and when it is first heard in a boot, not every declared valve and
 * thermostat after a start; the retries, the bounds and the log are this
 * project's own. */
#include "extui.h"

#include "coap.h"
#include "lowpan.h"

#include <stdio.h>
#include <string.h>

#define COAP_OPT_URI_PORT  7u
#define COAP_OPT_URI_QUERY 15u

static const char coap_scheme[] = "coap://";

/* --- Endpoints and requests ------------------------------------------------------ */
/* RFC 5952: lower case, no leading zeros, the longest run of two or more
 * zero groups (the first of equal runs) as "::". */
static size_t ipv6_text(const uint8_t a[16], char *out, size_t cap) {
    uint16_t g[8];
    for (unsigned i = 0; i < 8u; i++) {
        g[i] = (uint16_t)(a[2u * i] << 8 | a[2u * i + 1u]);
    }
    int best = -1, best_len = 1;
    for (int i = 0; i < 8;) {
        if (g[i] != 0) {
            i++;
            continue;
        }
        int j = i;
        while (j < 8 && g[j] == 0) {
            j++;
        }
        if (j - i > best_len) {
            best     = i;
            best_len = j - i;
        }
        i = j;
    }
    size_t n = 0;
    for (int i = 0; i < 8; i++) {
        if (i == best) {
            if (n + 2u >= cap) {
                return 0;
            }
            out[n++] = ':';
            out[n++] = ':';
            i += best_len - 1;
            continue;
        }
        int k = snprintf(out + n, cap - n, "%s%x", (n == 0 || out[n - 1u] == ':') ? "" : ":", g[i]);
        if (k < 0 || (size_t)k >= cap - n) {
            return 0;
        }
        n += (size_t)k;
    }
    out[n] = '\0';
    return n;
}

size_t extui_endpoint(const uint8_t own_wire[8], char res, char *out, size_t cap) {
    uint8_t a[16] = {0xAA, 0xAA};
    lowpan_iid_from_wire(own_wire, a + 8);
    char   ip[48];
    size_t n = ipv6_text(a, ip, sizeof ip);
    if (n == 0) {
        return 0;
    }
    int k = snprintf(out, cap, "[%s]/z/%c", ip, res);
    return k > 0 && (size_t)k < cap && (size_t)k <= EXTUI_ENDPOINT_MAX ? (size_t)k : 0u;
}

size_t extui_build_get(uint8_t *out, size_t cap, uint16_t mid, const uint8_t tok[EXTUI_TOKEN_LEN]) {
    static const uint8_t port[2] = {0xFF, 0xFF}; /* Uri-Port, as the stock bridge sends it */
    struct coap_writer   w;
    coap_begin(&w, out, cap, COAP_CON, COAP_GET, mid, tok, EXTUI_TOKEN_LEN);
    coap_option(&w, COAP_OPT_URI_PORT, port, sizeof port);
    coap_option(&w, COAP_OPT_URI_PATH, "z", 1);
    coap_option(&w, COAP_OPT_URI_PATH, "extui", 5);
    coap_option(&w, COAP_OPT_URI_QUERY, "lid=pzh", 7);
    return w.overflow ? 0u : w.len;
}

/* One record: tag, length, value. */
static bool
record_put(uint8_t *buf, size_t cap, size_t *len, uint16_t tag, const char *v, size_t vl) {
    if (vl > 255u || *len + 3u + vl > cap) {
        return false;
    }
    buf[(*len)++] = (uint8_t)(tag >> 8);
    buf[(*len)++] = (uint8_t)tag;
    buf[(*len)++] = (uint8_t)vl;
    memcpy(buf + *len, v, vl);
    *len += vl;
    return true;
}

size_t extui_build_put(uint8_t      *out,
                       size_t        cap,
                       uint16_t      mid,
                       const uint8_t tok[EXTUI_TOKEN_LEN],
                       const uint8_t own_wire[8]) {
    char   s[EXTUI_ENDPOINT_MAX + 1u], p[EXTUI_ENDPOINT_MAX + 1u];
    size_t sl = extui_endpoint(own_wire, 's', s, sizeof s);
    size_t pl = extui_endpoint(own_wire, 'p', p, sizeof p);
    /* The bridge sends 01d5 before 01d4 (freedo BuildExtuiWriteCoAP). */
    uint8_t body[2u * (3u + EXTUI_ENDPOINT_MAX)];
    size_t  bl = 0;
    if (sl == 0 || pl == 0 || !record_put(body, sizeof body, &bl, EXTUI_TAG_MEAS, p, pl)
        || !record_put(body, sizeof body, &bl, EXTUI_TAG_STATE, s, sl)) {
        return 0;
    }
    uint8_t            cf = COAP_CF_OCTET_STREAM;
    struct coap_writer w;
    coap_begin(&w, out, cap, COAP_CON, COAP_PUT, mid, tok, EXTUI_TOKEN_LEN);
    coap_option(&w, COAP_OPT_URI_PATH, "z", 1);
    coap_option(&w, COAP_OPT_URI_PATH, "extui", 5);
    coap_option(&w, COAP_OPT_CONTENT_FORMAT, &cf, 1);
    coap_option(&w, COAP_OPT_URI_QUERY, "lid=pzh", 7);
    coap_payload(&w, body, bl);
    return w.overflow ? 0u : w.len;
}

size_t extui_build_ack(uint8_t *out, size_t cap, uint16_t mid) {
    if (cap < EXTUI_ACK_LEN) {
        return 0;
    }
    out[0] = (uint8_t)(0x40u | COAP_ACK << 4); /* Ver 1, ACK, no token (RFC 7252 3) */
    out[1] = 0;                                /* 0.00: empty */
    out[2] = (uint8_t)(mid >> 8);
    out[3] = (uint8_t)mid;
    return EXTUI_ACK_LEN;
}

static enum extui_holds holds(const uint8_t *v, size_t vl, bool seen, const char *ours, size_t ol) {
    if (!seen) {
        return EXTUI_MISSING;
    }
    size_t sl = sizeof coap_scheme - 1u;
    if (vl >= sl && memcmp(v, coap_scheme, sl) == 0) {
        v += sl;
        vl -= sl;
    }
    return vl == ol && memcmp(v, ours, ol) == 0 ? EXTUI_OURS : EXTUI_OTHER;
}

/* extui_body_holds() against the endpoint texts s and p (sl, pl > 0). */
static bool body_holds(const uint8_t    *body,
                       size_t            len,
                       const char       *s,
                       size_t            sl,
                       const char       *p,
                       size_t            pl,
                       enum extui_holds *state,
                       enum extui_holds *meas) {
    *state = *meas    = EXTUI_OTHER;
    const uint8_t *sv = NULL, *pv = NULL;
    size_t         svl = 0, pvl = 0;
    for (size_t i = 0; body && i + 3u <= len;) {
        unsigned tag = (unsigned)body[i] << 8 | body[i + 1u];
        size_t   vl  = body[i + 2u];
        if (vl > EXTUI_ENDPOINT_MAX) {
            return false; /* the device's parser aborts: unreadable */
        }
        if (i + 3u + vl > len) {
            break; /* a truncated tail: the parser runs out of bytes */
        }
        if (tag != 0 && vl != 0) {
            if (tag == EXTUI_TAG_STATE) {
                sv  = body + i + 3u;
                svl = vl;
            } else if (tag == EXTUI_TAG_MEAS) {
                pv  = body + i + 3u;
                pvl = vl;
            }
        }
        i += 3u + vl;
    }
    *state = holds(sv, svl, sv != NULL, s, sl);
    *meas  = holds(pv, pvl, pv != NULL, p, pl);
    return *state == EXTUI_OURS && *meas == EXTUI_OURS;
}

bool extui_body_holds(const uint8_t    *body,
                      size_t            len,
                      const uint8_t     own_wire[8],
                      enum extui_holds *state,
                      enum extui_holds *meas) {
    char   s[EXTUI_ENDPOINT_MAX + 1u], p[EXTUI_ENDPOINT_MAX + 1u];
    size_t sl = extui_endpoint(own_wire, 's', s, sizeof s);
    size_t pl = extui_endpoint(own_wire, 'p', p, sizeof p);
    if (sl == 0 || pl == 0) {
        *state = *meas = EXTUI_OTHER;
        return false;
    }
    return body_holds(body, len, s, sl, p, pl, state, meas);
}

/* --- Exchanges -------------------------------------------------------------------- */
enum step { STEP_READ, STEP_WRITE, STEP_DONE };
enum phase { PH_DUE, PH_QUEUED, PH_WAIT };

struct dev {
    bool     used;
    bool     again; /* paired again during an exchange: read again after it */
    bool     asked; /* a request was queued in this boot: tok and mid are its last */
    uint8_t  eui[8];
    uint8_t  step, phase, tries;
    uint8_t  tok[EXTUI_TOKEN_LEN];
    uint16_t mid;
    /* The Message ID of the last CON answer taken from it, and when: a
     * copy the device sends again within EXTUI_CON_COPY_MS (our empty ACK
     * not there yet) is late and gets our ACK again, though the next
     * request has a new token by then. */
    bool     con_seen;
    uint16_t con_mid;
    uint32_t at_ms; /* PH_DUE: when; PH_WAIT: the answer's deadline */
    uint32_t con_ms;
};

/* Log events, formatted only when the radio task logs them (extui_log_next()). */
enum ev_kind {
    EV_FIRST,     /* first heard: read due */
    EV_PAIRED,    /* paired: read due */
    EV_SENT,      /* request queued */
    EV_ANSWER,    /* answer to the read or the write */
    EV_EMPTY_ACK, /* empty ACK: a separate answer may follow */
    EV_RST,
    EV_NOT_DELIVERED,
    EV_NO_ANSWER,
    EV_NOT_QUEUED,
    EV_GONE,
    EV_LATE,
    EV_FORGOTTEN,
    EV_FULL,
};
struct ev {
    uint8_t  kind, slot, step, tries;
    uint8_t  code, state, meas;
    bool     gave_up;
    bool     con; /* the answer was a CON: our empty ACK is due */
    uint16_t mid, len;
};
#define EV_RING 8u

static struct {
    uint8_t own[8];
    /* Our two endpoints' text, made once (extui_init()), so that an answer
     * taken in frame_done() needs no formatting. */
    char               ep_s[EXTUI_ENDPOINT_MAX + 1u], ep_p[EXTUI_ENDPOINT_MAX + 1u];
    uint8_t            ep_sl, ep_pl;
    struct dev         dev[EXTUI_DEVICES];
    bool               read_started;
    uint32_t           read_ms; /* the last read queued */
    struct extui_stats stats;
    struct ev          ring[EV_RING];
    uint8_t            ring_head, ring_n;
    bool               full_logged;
    uint32_t           full_log_ms; /* the last "table FULL" line */
} x;

static void ev_put(const struct ev *e) {
    if (x.ring_n == EV_RING) {
        x.stats.log_lost++;
        return;
    }
    x.ring[(x.ring_head + x.ring_n) % EV_RING] = *e;
    x.ring_n++;
}

static void ev_dev(uint8_t kind, const struct dev *d) {
    struct ev e = {.kind  = kind,
                   .slot  = (uint8_t)(d - x.dev),
                   .step  = d->step,
                   .tries = d->tries,
                   .mid   = d->mid};
    ev_put(&e);
}

void extui_init(const uint8_t own_wire[8]) {
    memset(&x, 0, sizeof x);
    memcpy(x.own, own_wire, 8);
    x.ep_sl = (uint8_t)extui_endpoint(own_wire, 's', x.ep_s, sizeof x.ep_s);
    x.ep_pl = (uint8_t)extui_endpoint(own_wire, 'p', x.ep_p, sizeof x.ep_p);
}

const struct extui_stats *extui_stats(void) {
    return &x.stats;
}

static struct dev *find(const uint8_t wire[8]) {
    for (unsigned i = 0; i < EXTUI_DEVICES; i++) {
        if (x.dev[i].used && memcmp(x.dev[i].eui, wire, 8) == 0) {
            return &x.dev[i];
        }
    }
    return NULL;
}

static bool in_flight(const struct dev *d) {
    return d->step != STEP_DONE && d->phase != PH_DUE;
}

static void start_read(struct dev *d, uint32_t at_ms) {
    d->step  = STEP_READ;
    d->phase = PH_DUE;
    d->tries = 0;
    d->again = false;
    d->at_ms = at_ms;
}

void extui_heard(const uint8_t wire[8], bool paired, uint32_t now_ms) {
    struct dev *d = find(wire);
    if (!d) {
        for (unsigned i = 0; i < EXTUI_DEVICES && !d; i++) {
            if (!x.dev[i].used) {
                d = &x.dev[i];
            }
        }
        if (!d) {
            x.stats.full++;
            if (!x.full_logged || (uint32_t)(now_ms - x.full_log_ms) >= EXTUI_FULL_LOG_MS) {
                x.full_logged = true;
                x.full_log_ms = now_ms;
                struct ev e   = {.kind = EV_FULL};
                ev_put(&e);
            }
            return;
        }
        memset(d, 0, sizeof *d);
        d->used = true;
        memcpy(d->eui, wire, 8);
        start_read(d, now_ms + (paired ? EXTUI_PAIRED_DELAY_MS : EXTUI_HEARD_DELAY_MS));
        ev_dev(paired ? EV_PAIRED : EV_FIRST, d);
        return;
    }
    if (!paired) {
        return;
    }
    if (in_flight(d)) {
        d->again = true; /* after the exchange in flight */
        return;
    }
    start_read(d, now_ms + EXTUI_PAIRED_DELAY_MS);
    ev_dev(EV_PAIRED, d);
}

void extui_forget(const uint8_t wire[8]) {
    struct dev *d = find(wire);
    if (d) {
        x.stats.forgotten++;
        ev_dev(EV_FORGOTTEN, d);
        memset(d, 0, sizeof *d);
    }
}

/* The exchange is over: done, or read again for a pairing meanwhile. */
static void finish(struct dev *d, uint32_t now_ms) {
    if (d->again) {
        start_read(d, now_ms + EXTUI_PAIRED_DELAY_MS);
        ev_dev(EV_PAIRED, d);
        return;
    }
    d->step  = STEP_DONE;
    d->phase = PH_DUE;
}

/* A try of the step in flight failed. */
static void fail_try(struct dev *d, uint8_t kind, uint32_t now_ms) {
    x.stats.failed_tries++;
    struct ev e = {.kind  = kind,
                   .slot  = (uint8_t)(d - x.dev),
                   .step  = d->step,
                   .tries = d->tries,
                   .mid   = d->mid};
    if (d->tries >= EXTUI_TRIES) {
        e.gave_up = true;
        x.stats.gave_up++;
        ev_put(&e);
        finish(d, now_ms);
        return;
    }
    ev_put(&e);
    d->phase = PH_DUE;
    d->at_ms = now_ms + EXTUI_RETRY_MS;
}

bool extui_due(uint32_t now_ms, uint32_t rnd, bool may_send, struct extui_req *req) {
    unsigned    busy = 0;
    struct dev *pick = NULL;
    for (unsigned i = 0; i < EXTUI_DEVICES; i++) {
        struct dev *d = &x.dev[i];
        if (!d->used || d->step == STEP_DONE) {
            continue;
        }
        if (d->phase != PH_DUE && (int32_t)(now_ms - d->at_ms) >= 0) {
            fail_try(d, d->phase == PH_WAIT ? EV_NO_ANSWER : EV_NOT_DELIVERED, now_ms);
        }
        if (in_flight(d)) {
            busy++;
            continue;
        }
        if (d->step == STEP_DONE || (int32_t)(now_ms - d->at_ms) < 0) {
            continue;
        }
        /* A write goes before any read; reads in slot order. */
        if (!pick || (d->step == STEP_WRITE && pick->step != STEP_WRITE)) {
            pick = d;
        }
    }
    if (!may_send || !pick || busy >= EXTUI_BUSY_MAX) {
        return false;
    }
    if (pick->step == STEP_READ && x.read_started
        && (uint32_t)(now_ms - x.read_ms) < EXTUI_READ_GAP_MS) {
        /* Reads are spaced; a write due would have been picked. */
        return false;
    }
    /* A new token and Message ID for every send. */
    uint32_t h   = rnd * 2654435761u;
    pick->tok[0] = (uint8_t)rnd;
    pick->tok[1] = (uint8_t)(rnd >> 8);
    pick->tok[2] = (uint8_t)(rnd >> 16);
    pick->tok[3] = (uint8_t)(rnd >> 24);
    pick->mid    = (uint16_t)(h >> 16);
    memset(req, 0, sizeof *req);
    memcpy(req->dst, pick->eui, 8);
    req->slot  = (uint8_t)(pick - x.dev);
    req->write = pick->step == STEP_WRITE;
    req->mid   = pick->mid;
    req->len   = req->write
                     ? extui_build_put(req->coap, sizeof req->coap, pick->mid, pick->tok, x.own)
                     : extui_build_get(req->coap, sizeof req->coap, pick->mid, pick->tok);
    return req->len != 0;
}

void extui_queued(const struct extui_req *req, enum extui_queued q, uint32_t now_ms) {
    if (req->slot >= EXTUI_DEVICES) {
        return;
    }
    struct dev *d = &x.dev[req->slot];
    if (!d->used || d->step == STEP_DONE || d->phase != PH_DUE
        || memcmp(d->eui, req->dst, 8) != 0) {
        return;
    }
    if (q == EXTUI_Q_NOT_MEMBER) {
        ev_dev(EV_GONE, d);
        d->again = false;
        finish(d, now_ms);
        return;
    }
    d->tries++;
    if (q != EXTUI_Q_OK) {
        fail_try(d, EV_NOT_QUEUED, now_ms);
        return;
    }
    d->phase = PH_QUEUED;
    d->asked = true;
    d->at_ms = now_ms + EXTUI_QUEUED_MAX_MS; /* never expected: the report ends it */
    if (d->step == STEP_READ) {
        x.stats.reads++;
        x.read_started = true;
        x.read_ms      = now_ms;
    } else {
        x.stats.writes++;
    }
    ev_dev(EV_SENT, d);
}

void extui_report(uint16_t id, const uint8_t dst[8], bool final, bool delivered, uint32_t now_ms) {
    if (id < EXTUI_ID_FIRST || id > EXTUI_ID_LAST) {
        return;
    }
    unsigned    k     = id - EXTUI_ID_FIRST;
    struct dev *d     = &x.dev[k / 2u];
    bool        write = (k & 1u) != 0;
    if (!d->used || d->step == STEP_DONE || d->phase != PH_QUEUED || !final
        || write != (d->step == STEP_WRITE) || memcmp(d->eui, dst, 8) != 0) {
        /* An answer came first, a MAC retry follows, the other step's, or
         * a device forgotten since (its slot now another's). */
        return;
    }
    if (!delivered) {
        fail_try(d, EV_NOT_DELIVERED, now_ms);
        return;
    }
    d->phase = PH_WAIT;
    d->at_ms = now_ms + EXTUI_ANSWER_MS;
}

bool extui_answer(
    const uint8_t src[8], const uint8_t *coap, size_t len, uint32_t now_ms, struct extui_ack *ack) {
    ack->due          = false;
    struct dev     *d = find(src);
    struct coap_msg m;
    if (!d || !d->asked || !coap_parse(coap, len, &m)) {
        return false;
    }
    bool tok_ok = m.tkl == EXTUI_TOKEN_LEN && memcmp(m.token, d->tok, EXTUI_TOKEN_LEN) == 0;
    bool again  = m.type == COAP_CON && (m.code >> 5) >= 2u && d->con_seen && m.mid == d->con_mid
                  && (uint32_t)(now_ms - d->con_ms) < EXTUI_CON_COPY_MS;
    /* An empty ACK carries no token (RFC 7252 4.1, fw-reviewer L1 of #65);
     * one with our token is taken as well. */
    bool empty    = m.code == 0 && m.tkl == 0;
    bool by_mid   = (m.type == COAP_ACK && (tok_ok || empty)) || (m.type == COAP_RST && m.tkl == 0);
    bool separate = (m.type == COAP_CON || m.type == COAP_NON) && (m.code >> 5) >= 2u && tok_ok;
    if (!((by_mid && m.mid == d->mid) || separate || again)) {
        return false;
    }
    if (m.type == COAP_CON) {
        ack->due    = true; /* copies too: the device waits for it */
        ack->mid    = m.mid;
        d->con_seen = true;
        d->con_mid  = m.mid;
        d->con_ms   = now_ms;
    }
    if (again || !in_flight(d)) {
        x.stats.late++;
        struct ev e = {.kind = EV_LATE,
                       .slot = (uint8_t)(d - x.dev),
                       .step = d->step,
                       .mid  = d->mid,
                       .con  = ack->due};
        ev_put(&e);
        return true;
    }
    struct ev e = {.kind  = EV_ANSWER,
                   .slot  = (uint8_t)(d - x.dev),
                   .step  = d->step,
                   .tries = d->tries,
                   .mid   = d->mid,
                   .code  = m.code,
                   .len   = (uint16_t)m.payload_len,
                   .con   = ack->due};
    if (m.type == COAP_RST) {
        e.kind = EV_RST;
        x.stats.refused++;
        ev_put(&e);
        finish(d, now_ms);
        return true;
    }
    if (m.type == COAP_ACK && m.code == 0) {
        /* An empty ACK: the answer comes separately, with our token. */
        e.kind   = EV_EMPTY_ACK;
        d->phase = PH_WAIT;
        d->at_ms = now_ms + EXTUI_ANSWER_MS;
        ev_put(&e);
        return true;
    }
    if (d->step == STEP_READ) {
        if (m.code != COAP_CONTENT) {
            x.stats.no_write++;
            ev_put(&e);
            finish(d, now_ms);
            return true;
        }
        enum extui_holds s = EXTUI_OTHER, p = EXTUI_OTHER; /* no endpoint text: write */
        bool             same =
            x.ep_sl && x.ep_pl
            && body_holds(m.payload, m.payload_len, x.ep_s, x.ep_sl, x.ep_p, x.ep_pl, &s, &p);
        e.state = (uint8_t)s;
        e.meas  = (uint8_t)p;
        ev_put(&e);
        if (same) {
            x.stats.same++;
            finish(d, now_ms);
        } else {
            d->step  = STEP_WRITE;
            d->phase = PH_DUE;
            d->tries = 0;
            d->at_ms = now_ms;
        }
        return true;
    }
    ev_put(&e);
    if ((m.code >> 5) == 2u) {
        x.stats.written++;
    } else {
        x.stats.refused++;
    }
    finish(d, now_ms);
    return true;
}

/* --- Log ---------------------------------------------------------------------------- */
static const char *holds_text(uint8_t h) {
    return h == EXTUI_OURS ? "ours" : h == EXTUI_MISSING ? "missing" : "another node's";
}

static const char *req_text(uint8_t step) {
    return step == STEP_WRITE ? "PUT" : "GET";
}

bool extui_log_next(char *out, size_t cap) {
    if (x.ring_n == 0 || cap == 0) {
        return false;
    }
    struct ev e = x.ring[x.ring_head];
    x.ring_head = (uint8_t)((x.ring_head + 1u) % EV_RING);
    x.ring_n--;
    char        tail[48] = "";
    const char *step     = req_text(e.step);
    const char *con      = e.con ? " (a CON: empty ACK due)" : "";
    if (e.kind == EV_NOT_DELIVERED || e.kind == EV_NO_ANSWER || e.kind == EV_NOT_QUEUED) {
        if (e.gave_up) {
            snprintf(tail, sizeof tail, ": GAVE UP after %u tries", (unsigned)e.tries);
        } else {
            snprintf(tail,
                     sizeof tail,
                     ": try %u of %u in %u s",
                     (unsigned)e.tries + 1u,
                     EXTUI_TRIES,
                     EXTUI_RETRY_MS / 1000u);
        }
    }
    switch (e.kind) {
        case EV_FIRST:
        case EV_PAIRED:
            snprintf(out,
                     cap,
                     "device %u %s: GET z/extui?lid=pzh due in %u s",
                     (unsigned)e.slot,
                     e.kind == EV_FIRST ? "first heard this boot" : "paired",
                     (e.kind == EV_FIRST ? EXTUI_HEARD_DELAY_MS : EXTUI_PAIRED_DELAY_MS) / 1000u);
            break;
        case EV_SENT:
            snprintf(out,
                     cap,
                     "device %u: %s z/extui?lid=pzh mid %04x (try %u of %u) queued as datagram %u",
                     (unsigned)e.slot,
                     step,
                     (unsigned)e.mid,
                     (unsigned)e.tries,
                     EXTUI_TRIES,
                     (unsigned)EXTUI_ID(e.slot, e.step == STEP_WRITE));
            break;
        case EV_ANSWER: {
            char        c[8];
            const char *what;
            snprintf(c, sizeof c, "%u.%02u", (unsigned)(e.code >> 5), (unsigned)(e.code & 0x1Fu));
            if (e.step == STEP_READ && e.code == COAP_CONTENT) {
                bool same = e.state == EXTUI_OURS && e.meas == EXTUI_OURS;
                snprintf(out,
                         cap,
                         "device %u: answer %s to GET mid %04x, %u B: z/s %s, z/p %s: %s%s",
                         (unsigned)e.slot,
                         c,
                         (unsigned)e.mid,
                         (unsigned)e.len,
                         holds_text(e.state),
                         holds_text(e.meas),
                         same ? "holds our endpoints, no write" : "write due",
                         con);
                break;
            }
            if (e.step == STEP_READ) {
                what = "no write";
            } else {
                what = (e.code >> 5) == 2u ? "written" : "REFUSED";
            }
            snprintf(out,
                     cap,
                     "device %u: answer %s to %s mid %04x, %u B: %s%s",
                     (unsigned)e.slot,
                     c,
                     step,
                     (unsigned)e.mid,
                     (unsigned)e.len,
                     what,
                     con);
            break;
        }
        case EV_EMPTY_ACK:
            snprintf(out,
                     cap,
                     "device %u: empty ACK to %s mid %04x: waiting for the answer",
                     (unsigned)e.slot,
                     step,
                     (unsigned)e.mid);
            break;
        case EV_RST:
            snprintf(out,
                     cap,
                     "device %u: RST to %s mid %04x: REFUSED",
                     (unsigned)e.slot,
                     step,
                     (unsigned)e.mid);
            break;
        case EV_NOT_DELIVERED:
        case EV_NO_ANSWER:
        case EV_NOT_QUEUED:
            snprintf(out,
                     cap,
                     "device %u: %s mid %04x %s%s",
                     (unsigned)e.slot,
                     step,
                     (unsigned)e.mid,
                     e.kind == EV_NOT_DELIVERED ? "not delivered (no MAC ACK)"
                     : e.kind == EV_NO_ANSWER   ? "delivered, no answer in time"
                                                : "not queued",
                     tail);
            break;
        case EV_GONE:
            snprintf(out, cap, "device %u: no longer a member: not sent", (unsigned)e.slot);
            break;
        case EV_LATE:
            snprintf(out,
                     cap,
                     "device %u: late answer to %s mid %04x: taken, nothing done%s",
                     (unsigned)e.slot,
                     step,
                     (unsigned)e.mid,
                     con);
            break;
        case EV_FORGOTTEN:
            snprintf(
                out, cap, "device %u: left the member set: forgotten, slot free", (unsigned)e.slot);
            break;
        default:
            snprintf(out, cap, "table FULL (%u devices): a member not checked", EXTUI_DEVICES);
            break;
    }
    return true;
}
