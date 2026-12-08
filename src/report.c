/* The bridge's own reports (#59). See report.h. */
#include "report.h"

#include <string.h>

_Static_assert(REPORT_TOKEN_LEN == PAIR_FOUND_TOKEN_LEN, "the joiner report's retransmission");
_Static_assert(REPORT_NBR_PAYLOAD_MAX <= 15u * REPORT_BLOCK, "a Block1 NUM in one byte");

const uint16_t report_run_s[REPORT_RUN_LEN] = {0, 10, 20, 30, 40, 50, 60, 70, 80, 120};

static bool reached(uint32_t now_ms, uint32_t at_ms) {
    return (int32_t)(now_ms - at_ms) >= 0;
}

void report_init(struct report *r, uint32_t now_ms) {
    memset(r, 0, sizeof *r);
    r->empty_since_ms = now_ms;
}

/* A device added or gone: a new neighbors run, its first report 10 s on. */
static void changed(struct report *r, uint32_t now_ms) {
    r->run      = true;
    r->run_t0   = now_ms;
    r->run_slot = REPORT_RUN_CHANGE_SLOT;
    if (r->nbr_n == 0u) {
        r->empty_since_ms = now_ms;
    }
}

void report_heard(struct report *r, const uint8_t ipv6[16], uint32_t now_ms) {
    struct report_nbr *free_slot = NULL, *oldest = NULL;
    for (unsigned i = 0; i < REPORT_NBR_MAX; i++) {
        struct report_nbr *n = &r->nbr[i];
        if (!n->used) {
            free_slot = free_slot ? free_slot : n;
            continue;
        }
        if (memcmp(n->ipv6, ipv6, 16) == 0) {
            n->heard_ms = now_ms;
            return;
        }
        if (!oldest || now_ms - n->heard_ms > now_ms - oldest->heard_ms) {
            oldest = n;
        }
    }
    struct report_nbr *n = free_slot ? free_slot : oldest;
    if (free_slot) {
        r->nbr_n++;
    }
    memcpy(n->ipv6, ipv6, 16);
    n->heard_ms = now_ms;
    n->used     = true;
    changed(r, now_ms);
}

static void expire(struct report *r, uint32_t now_ms) {
    bool gone = false;
    for (unsigned i = 0; i < REPORT_NBR_MAX; i++) {
        struct report_nbr *n = &r->nbr[i];
        if (n->used && now_ms - n->heard_ms >= REPORT_NBR_EXPIRE_MS) {
            memset(n, 0, sizeof *n);
            r->nbr_n--;
            gone = true;
        }
    }
    if (gone) {
        changed(r, now_ms);
    }
}

void report_pairing(struct report *r, bool open) {
    r->act_now = open;
}

static void drop_in_flight(struct report *r) {
    r->kind       = REPORT_NONE;
    r->tx.active  = false;
    r->next_block = false;
}

void report_session(struct report *r, bool ready, uint32_t now_ms) {
    if (ready && !r->ready) {
        r->ready          = true;
        r->run            = true;
        r->run_t0         = now_ms;
        r->run_slot       = 0;
        r->err_force      = true;
        r->err_extra      = r->had_session ? REPORT_ERR_RECONNECT : 0u;
        r->err_not_before = now_ms;
        r->had_session    = true;
    } else if (!ready && r->ready) {
        r->ready = false;
        drop_in_flight(r);
    }
}

uint32_t report_err_now(const struct report *r, uint32_t now_ms) {
    return r->nbr_n == 0u && now_ms - r->empty_since_ms >= REPORT_ERR_GRACE_MS
               ? REPORT_ERR_NO_DEVICE
               : 0u;
}

size_t report_build(uint8_t       *out,
                    size_t         cap,
                    uint16_t       mid,
                    const uint8_t  token[REPORT_TOKEN_LEN],
                    const char    *serial,
                    const char    *name,
                    bool           block1,
                    uint32_t       num,
                    bool           more,
                    const uint8_t *session,
                    const uint8_t *payload,
                    size_t         plen) {
    struct coap_writer w;
    coap_begin(&w, out, cap, COAP_CON, COAP_PUT, mid, token, REPORT_TOKEN_LEN);
    coap_option(&w, COAP_OPT_URI_PATH, "d", 1);
    coap_option(&w, COAP_OPT_URI_PATH, serial, strlen(serial));
    for (const char *s = name; *s;) {
        const char *e = strchr(s, '/');
        size_t      n = e ? (size_t)(e - s) : strlen(s);
        coap_option(&w, COAP_OPT_URI_PATH, s, n);
        s += n + (e ? 1u : 0u);
    }
    uint8_t cf = COAP_CF_OCTET_STREAM;
    coap_option(&w, COAP_OPT_CONTENT_FORMAT, &cf, 1);
    if (block1) {
        uint8_t b[3];
        size_t  bl = coap_block1_put(num, more, REPORT_BLOCK_SZX, b);
        coap_option(&w, COAP_OPT_BLOCK1, b, bl);
    }
    if (session) {
        coap_option(&w, COAP_OPT_SESSION, session, REPORT_SESSION_LEN);
    }
    coap_payload(&w, payload, plen);
    return w.overflow ? 0u : w.len;
}

size_t report_neighbors_payload(const struct report *r,
                                const uint8_t        own[16],
                                uint8_t              out[REPORT_NBR_PAYLOAD_MAX],
                                unsigned            *n) {
    size_t len = 0;
    *n         = 0;
    (void)tlv_put(out, REPORT_NBR_PAYLOAD_MAX, &len, REPORT_FID_SELF, own, 16);
    for (unsigned i = 0; i < REPORT_NBR_MAX; i++) {
        if (!r->nbr[i].used) {
            continue;
        }
        uint8_t in[19];
        size_t  il = 0;
        (void)tlv_put(in, sizeof in, &il, REPORT_FID_NBR_IP6, r->nbr[i].ipv6, 16);
        if (tlv_put(out, REPORT_NBR_PAYLOAD_MAX, &len, REPORT_FID_NBR, in, il)) {
            (*n)++;
        }
    }
    return len;
}

static uint32_t blocks_of(size_t plen) {
    return (uint32_t)((plen + REPORT_BLOCK - 1u) / REPORT_BLOCK);
}

static void fill_out(const struct report *r, struct report_out *o, uint32_t now_ms) {
    memset(o, 0, sizeof *o);
    o->kind   = r->kind;
    o->mid    = r->tx.mid;
    o->value  = r->value;
    o->nbrs   = r->nbrs;
    o->block  = r->block;
    o->blocks = r->kind == REPORT_NEIGHBORS ? blocks_of(r->plen) : 1u;
    o->sends  = r->tx.sends;
    o->ms     = now_ms - r->tx.first_ms;
}

/* Builds and starts the request of r->kind: the block r->block of a
 * neighbors transfer, or the act or err report (r->payload). */
static enum report_do
start(struct report *r, const struct report_ctx *c, uint32_t now_ms, struct report_out *out) {
    uint16_t    mid  = (*c->mid)++;
    const char *name = r->kind == REPORT_NEIGHBORS ? "neighbors"
                       : r->kind == REPORT_ACT     ? "act"
                                                   : "err";
    size_t      off = 0, n = r->plen;
    bool        more = false;
    if (r->kind == REPORT_NEIGHBORS) {
        off  = (size_t)r->block * REPORT_BLOCK;
        n    = r->plen - off < REPORT_BLOCK ? r->plen - off : REPORT_BLOCK;
        more = off + n < r->plen;
    }
    r->msg_len = report_build(r->msg,
                              sizeof r->msg,
                              mid,
                              r->token,
                              c->serial,
                              name,
                              r->kind == REPORT_NEIGHBORS,
                              r->block,
                              more,
                              c->session,
                              r->payload + off,
                              n);
    pair_found_tx_start(&r->tx, mid, r->token, now_ms, c->rnd());
    fill_out(r, out, now_ms);
    if (r->msg_len == 0u) {
        /* Never: REPORT_COAP_MAX holds the largest (host test). */
        r->kind = REPORT_NONE;
        return REPORT_IDLE;
    }
    return REPORT_SEND;
}

static void new_token(struct report *r, uint32_t rnd) {
    r->token[0] = (uint8_t)rnd;
    r->token[1] = (uint8_t)(rnd >> 8);
    r->token[2] = (uint8_t)(rnd >> 16);
    r->token[3] = (uint8_t)(rnd >> 24);
}

/* The report is over (answered or given up): what it said is now told. */
static void settle(struct report *r, uint32_t now_ms) {
    if (r->kind == REPORT_ACT) {
        r->act_told = r->value != 0u;
    } else if (r->kind == REPORT_ERR) {
        r->err_told       = r->value;
        r->err_not_before = now_ms + REPORT_ERR_GAP_MS;
    }
    drop_in_flight(r);
}

enum report_do
report_poll(struct report *r, const struct report_ctx *c, uint32_t now_ms, struct report_out *out) {
    memset(out, 0, sizeof *out);
    expire(r, now_ms);
    if (!r->ready) {
        return REPORT_IDLE;
    }
    if (r->kind != REPORT_NONE) {
        if (r->next_block) {
            r->next_block = false;
            return start(r, c, now_ms, out);
        }
        switch (pair_found_tx_due(&r->tx, now_ms)) {
            case PAIR_FOUND_RESEND:
                fill_out(r, out, now_ms);
                return REPORT_RESEND;
            case PAIR_FOUND_GIVE_UP:
                fill_out(r, out, now_ms);
                out->done = true;
                settle(r, now_ms);
                return REPORT_GIVE_UP;
            default:
                return REPORT_IDLE;
        }
    }
    if (r->run && reached(now_ms, r->run_t0 + report_run_s[r->run_slot] * 1000u)) {
        /* Slots that passed while another report was out are skipped. */
        while (r->run_slot < REPORT_RUN_LEN
               && reached(now_ms, r->run_t0 + report_run_s[r->run_slot] * 1000u)) {
            r->run_slot++;
        }
        r->run   = r->run_slot < REPORT_RUN_LEN;
        r->kind  = REPORT_NEIGHBORS;
        r->plen  = report_neighbors_payload(r, c->own, r->payload, &r->nbrs);
        r->block = 0;
        r->value = 0;
        new_token(r, c->rnd());
        return start(r, c, now_ms, out);
    }
    if (r->act_now != r->act_told) {
        r->kind       = REPORT_ACT;
        r->value      = r->act_now ? 1u : 0u;
        r->payload[0] = (uint8_t)(REPORT_FID_ACT >> 8);
        r->payload[1] = (uint8_t)REPORT_FID_ACT;
        r->payload[2] = 1u;
        r->payload[3] = (uint8_t)r->value;
        r->plen       = 4u;
        r->block      = 0;
        r->nbrs       = 0;
        new_token(r, c->rnd());
        return start(r, c, now_ms, out);
    }
    uint32_t e = report_err_now(r, now_ms);
    if ((r->err_force || e != r->err_told) && reached(now_ms, r->err_not_before)) {
        r->kind       = REPORT_ERR;
        r->value      = e | r->err_extra;
        r->err_extra  = 0;
        r->err_force  = false;
        r->payload[0] = (uint8_t)(REPORT_FID_ERR >> 8);
        r->payload[1] = (uint8_t)REPORT_FID_ERR;
        r->payload[2] = 4u;
        r->payload[3] = (uint8_t)(r->value >> 24);
        r->payload[4] = (uint8_t)(r->value >> 16);
        r->payload[5] = (uint8_t)(r->value >> 8);
        r->payload[6] = (uint8_t)r->value;
        r->plen       = 7u;
        r->block      = 0;
        r->nbrs       = 0;
        new_token(r, c->rnd());
        return start(r, c, now_ms, out);
    }
    return REPORT_IDLE;
}

bool report_answer(struct report         *r,
                   const struct coap_msg *m,
                   uint32_t               now_ms,
                   struct report_out     *out) {
    if (r->kind == REPORT_NONE || r->next_block || !pair_found_tx_match(&r->tx, m)) {
        return false;
    }
    fill_out(r, out, now_ms);
    out->code    = m->code;
    r->tx.active = false;
    bool more    = r->kind == REPORT_NEIGHBORS && (size_t)(r->block + 1u) * REPORT_BLOCK < r->plen;
    if (more && m->type == COAP_ACK && m->code == COAP_CONTINUE) {
        r->block++;
        r->next_block = true; /* sent on the next poll, with a new Message ID */
        return true;
    }
    out->done = true;
    settle(r, now_ms);
    return true;
}
