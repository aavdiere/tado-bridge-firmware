/* The bridge's own reports (#59). See report.h. */
#include "report.h"

#include "fwupd.h"

#include <string.h>

_Static_assert(REPORT_TOKEN_LEN == PAIR_FOUND_TOKEN_LEN, "the joiner report's retransmission");
/* Block1 (RFC 7959 2.2): NUM << 4 | M << 3 | SZX in a uint of 0-3 bytes.
 * REPORT_COAP_MAX counts a two-byte value, NUM up to 4095 (#61: 64
 * devices take 23 blocks, NUM 0-22, two bytes from NUM 16 on). */
_Static_assert((REPORT_NBR_PAYLOAD_MAX + REPORT_BLOCK - 1u) / REPORT_BLOCK - 1u <= 0xFFFu,
               "a Block1 value in two bytes");
_Static_assert(REPORT_FW_PAYLOAD_MAX <= REPORT_NBR_PAYLOAD_MAX, "the payload buffer");
_Static_assert(REPORT_FW_PAYLOAD_MAX <= REPORT_BLOCK, "fw/state: as large as a neighbors block");
_Static_assert(REPORT_FW_MAJOR >= 40u && REPORT_FW_MAJOR <= 511u && REPORT_FW_MAJOR != 60u
                   && REPORT_FW_MAJOR != 92u,
               "a major stock does not use, at least 40 (stock formatter) and at most 511 (the "
               "word stays positive as int16)");
_Static_assert(FWUPD_SLOT_CAND == 0u && FWUPD_SLOT_PREV == 1u, "the slots' order");
_Static_assert(CONFIG_GET_TOKEN_LEN == REPORT_TOKEN_LEN && CONFIG_GET_SESSION == REPORT_SESSION_LEN,
               "GET config: the same token and session as the other reports");
_Static_assert(CONFIG_GET_COAP_MAX <= REPORT_COAP_MAX, "GET config: the request buffer");
_Static_assert(REPORT_CFG_RETRY_MIN_S <= REPORT_CFG_EVERY_S, "the retry's cap");

const uint16_t report_run_s[REPORT_RUN_LEN] = {0, 10, 20, 30, 40, 50, 60, 70, 80, 120};

static bool reached(uint32_t now_ms, uint32_t at_ms) {
    return (int32_t)(now_ms - at_ms) >= 0;
}

void report_init(struct report *r, uint32_t now_ms) {
    memset(r, 0, sizeof *r);
    r->empty_since_ms = now_ms;
    r->boot_ms        = now_ms;
    r->sen_due        = true; /* the first session after the boot */
    r->cfg_due        = true; /* the first session after the boot */
    r->cfg_retry_s    = REPORT_CFG_RETRY_MIN_S;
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
        r->fw_login       = !r->fw_acked;
        if (!r->cfg_ok || r->cfg_failed) {
            r->cfg_due = true; /* as stock: no config yet, or the last failed */
        }
    } else if (!ready && r->ready) {
        r->ready = false;
        if (r->kind == REPORT_SEN) {
            r->sen_due = true; /* cut off: the next session sends it */
        }
        if (r->kind == REPORT_CONFIG) {
            r->cfg_due = true; /* cut off: the next session sends it */
        }
        drop_in_flight(r);
    }
}

void report_fw(struct report *r, const struct report_fw *f) {
    r->fw_now = *f;
}

uint16_t report_fw_version(uint32_t fw_version) {
    uint32_t base = REPORT_FW_MAJOR << 6;
    return fw_version <= 0x7fffu - base ? (uint16_t)(base + fw_version) : 0x7fffu;
}

static bool same_id(const uint8_t a[FWIMG_ID_LEN], const uint8_t b[FWIMG_ID_LEN]) {
    return memcmp(a, b, FWIMG_ID_LEN) == 0;
}

void report_fw_from(struct report_fw        *f,
                    const struct fwupd_info *in,
                    const char               build[REPORT_FW_BUILD_LEN],
                    uint8_t                  reset) {
    memset(f, 0, sizeof *f);
    f->known          = in->boot_read && in->slots_read;
    bool run_ok       = !in->testing;
    f->run_ver        = report_fw_version(in->run_fw);
    f->run_st         = (uint8_t)(REPORT_FW_ST_IMAGE | REPORT_FW_ST_ACTIVE
                                  | (run_ok ? REPORT_FW_ST_CONFIRMED : 0u));
    uint8_t  st[2]    = {0, 0};
    uint16_t ver[2]   = {0, 0};
    bool     has_boot = in->boot.state != FWIMG_BOOT_NONE; /* else no ids */
    for (unsigned i = 0; i < 2u; i++) {
        const struct fwupd_slot *sl = &in->slot[i];
        if (!sl->valid) {
            continue;
        }
        ver[i] = report_fw_version(sl->fw_version);
        st[i]  = REPORT_FW_ST_IMAGE;
        bool confirmed =
            (run_ok && same_id(sl->id, in->run_id))
            || (has_boot && same_id(sl->id, in->boot.prev_id))
            || (in->boot.state == FWIMG_BOOT_CONFIRMED && same_id(sl->id, in->boot.cand_id));
        if (confirmed) {
            st[i] |= REPORT_FW_ST_CONFIRMED;
        }
        if (in->boot.state == FWIMG_BOOT_PENDING && same_id(sl->id, in->boot.cand_id)) {
            st[i] |= REPORT_FW_ST_PENDING;
        }
    }
    f->cand_ver = ver[FWUPD_SLOT_CAND];
    f->cand_st  = st[FWUPD_SLOT_CAND];
    f->prev_ver = ver[FWUPD_SLOT_PREV];
    f->prev_st  = st[FWUPD_SLOT_PREV];
    memcpy(f->build, build, REPORT_FW_BUILD_LEN);
    f->reset = reset;
}

static bool fw_same(const struct report_fw *a, const struct report_fw *b) {
    return a->run_ver == b->run_ver && a->cand_ver == b->cand_ver && a->prev_ver == b->prev_ver
           && a->run_st == b->run_st && a->cand_st == b->cand_st && a->prev_st == b->prev_st
           && memcmp(a->build, b->build, REPORT_FW_BUILD_LEN) == 0 && a->reset == b->reset;
}

static void put_u8(uint8_t *out, size_t *len, uint16_t fid, uint8_t v) {
    (void)tlv_put(out, REPORT_FW_PAYLOAD_MAX, len, fid, &v, 1);
}

static void put_u16(uint8_t *out, size_t *len, uint16_t fid, uint16_t v) {
    uint8_t b[2] = {(uint8_t)(v >> 8), (uint8_t)v};
    (void)tlv_put(out, REPORT_FW_PAYLOAD_MAX, len, fid, b, 2);
}

size_t
report_fw_payload(const struct report_fw *f, bool first, uint8_t out[REPORT_FW_PAYLOAD_MAX]) {
    size_t len = 0;
    put_u8(out, &len, REPORT_FID_FW_TYPE, REPORT_FW_TYPE);
    put_u16(out, &len, REPORT_FID_FW_RUN, f->run_ver);
    put_u8(out, &len, REPORT_FID_FW_RUN_ST, f->run_st);
    put_u16(out, &len, REPORT_FID_FW_CAND, f->cand_ver);
    put_u16(out, &len, REPORT_FID_FW_PREV, f->prev_ver);
    put_u8(out, &len, REPORT_FID_FW_CAND_ST, f->cand_st);
    put_u8(out, &len, REPORT_FID_FW_PREV_ST, f->prev_st);
    (void)tlv_put(
        out, REPORT_FW_PAYLOAD_MAX, &len, REPORT_FID_FW_BUILD, f->build, REPORT_FW_BUILD_LEN);
    put_u8(out, &len, REPORT_FID_FW_RESET, f->reset);
    if (first) {
        put_u8(out, &len, REPORT_FID_FW_FIRST, 1u);
    }
    return len;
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
    o->fw       = r->fw_sent;
    o->fw_first = r->fw_first;
    o->kind     = r->kind;
    o->mid      = r->tx.mid;
    o->value    = r->value;
    o->nbrs     = r->nbrs;
    o->block    = r->block;
    o->blocks   = r->kind == REPORT_NEIGHBORS ? blocks_of(r->plen) : 1u;
    o->sends    = r->tx.sends;
    o->ms       = now_ms - r->tx.first_ms;
    if (r->kind == REPORT_CONFIG) {
        o->block     = r->cfg.num;
        o->blocks    = r->cfg.blocks;
        o->cfg_len   = r->cfg.len;
        o->etag_sent = r->cfg_etag_len;
        o->why       = "";
    }
}

/* GET config is over: a config came (ok), or the transfer failed. */
static void cfg_end(struct report *r, bool ok, uint32_t now_ms, struct report_out *out) {
    r->cfg_failed = !ok;
    r->cfg_timer  = true;
    if (ok) {
        r->cfg_ok      = true;
        r->cfg_retry_s = REPORT_CFG_RETRY_MIN_S;
        r->cfg_at      = now_ms + REPORT_CFG_EVERY_S * 1000u;
        return;
    }
    out->retry_s = r->cfg_retry_s;
    r->cfg_at    = now_ms + r->cfg_retry_s * 1000u;
    r->cfg_retry_s =
        r->cfg_retry_s >= REPORT_CFG_EVERY_S / 2u ? REPORT_CFG_EVERY_S : r->cfg_retry_s * 2u;
}

/* The report is over (answered or given up): what it said is now told. */
static void settle(struct report *r, uint32_t now_ms) {
    if (r->kind == REPORT_ACT) {
        r->act_told = r->value != 0u;
    } else if (r->kind == REPORT_ERR) {
        r->err_told       = r->value;
        r->err_not_before = now_ms + REPORT_ERR_GAP_MS;
    } else if (r->kind == REPORT_FW) {
        r->fw_told       = r->fw_sent;
        r->fw_told_valid = true;
        r->fw_login      = false; /* again at the next session start, unless acknowledged */
    }
    drop_in_flight(r);
}

/* Builds and starts the request of r->kind: the block r->block of a
 * neighbors transfer, or the act or err report (r->payload). */
static enum report_do
start(struct report *r, const struct report_ctx *c, uint32_t now_ms, struct report_out *out) {
    uint16_t    mid  = (*c->mid)++;
    const char *name = r->kind == REPORT_NEIGHBORS ? "neighbors"
                       : r->kind == REPORT_ACT     ? "act"
                       : r->kind == REPORT_FW      ? "fw/state"
                       : r->kind == REPORT_SEN     ? "sen"
                                                   : "err";
    size_t      off = 0, n = r->plen;
    bool        more = false;
    if (r->kind == REPORT_NEIGHBORS) {
        off  = (size_t)r->block * REPORT_BLOCK;
        n    = r->plen - off < REPORT_BLOCK ? r->plen - off : REPORT_BLOCK;
        more = off + n < r->plen;
    }
    if (r->kind == REPORT_CONFIG) {
        /* The ETag with block 0 only (src/config_get.h). */
        r->msg_len = config_get_build(r->msg,
                                      sizeof r->msg,
                                      mid,
                                      r->token,
                                      c->serial,
                                      r->cfg_etag,
                                      r->cfg.num == 0u ? r->cfg_etag_len : 0u,
                                      r->cfg.num,
                                      r->cfg.szx,
                                      c->session);
    } else {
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
    }
    pair_found_tx_start(&r->tx, mid, r->token, now_ms, c->rnd());
    fill_out(r, out, now_ms);
    if (r->msg_len == 0u) {
        /* Never: REPORT_COAP_MAX holds the largest (host test). A GET
         * config still counts as failed, so that it is asked again. */
        if (r->kind == REPORT_CONFIG) {
            cfg_end(r, false, now_ms, out);
        }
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

/* The answer to a GET config block (report_answer()). */
static bool
cfg_answer(struct report *r, const struct coap_msg *m, uint32_t now_ms, struct report_out *out) {
    enum config_get_rc rc = config_get_answer(&r->cfg, m);
    out->cfg              = rc;
    out->blocks           = r->cfg.blocks;
    out->cfg_len          = r->cfg.len;
    out->why              = r->cfg.why;
    if (rc == CONFIG_GET_NEXT) {
        r->block      = r->cfg.num;
        r->next_block = true; /* asked for on the next poll, with a new Message ID */
        return true;
    }
    out->done = true;
    bool ok   = rc == CONFIG_GET_VALID || rc == CONFIG_GET_CONTENT;
    if (rc == CONFIG_GET_CONTENT && r->cfg.etag_len != 0u) {
        out->etag_do  = REPORT_ETAG_SET;
        out->etag_len = r->cfg.etag_len;
        memcpy(out->etag, r->cfg.etag, r->cfg.etag_len);
    } else if (rc == CONFIG_GET_CLEAR) {
        out->etag_do = REPORT_ETAG_CLEAR;
    }
    cfg_end(r, ok, now_ms, out);
    drop_in_flight(r);
    return true;
}

/* fw/state is due: its fields are known, and no 2.xx came since the boot
 * and a session start asks for one, or a field changed since the last. */
static bool fw_due(const struct report *r) {
    return r->fw_now.known
           && ((r->fw_login && !r->fw_acked)
               || (r->fw_told_valid && !fw_same(&r->fw_now, &r->fw_told)));
}

enum report_do
report_poll(struct report *r, const struct report_ctx *c, uint32_t now_ms, struct report_out *out) {
    memset(out, 0, sizeof *out);
    expire(r, now_ms);
    if (r->sen_timer && reached(now_ms, r->sen_at)) {
        r->sen_timer = false;
        r->sen_due   = true; /* sent now, or in the next session */
    }
    if (r->cfg_timer && reached(now_ms, r->cfg_at)) {
        r->cfg_timer = false;
        r->cfg_due   = true; /* sent now, or in the next session */
    }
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
                if (r->kind == REPORT_CONFIG) {
                    out->cfg = CONFIG_GET_BAD;
                    out->why = "no answer";
                    cfg_end(r, false, now_ms, out);
                }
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
    if (fw_due(r)) {
        r->kind     = REPORT_FW;
        r->fw_sent  = r->fw_now;
        r->fw_first = !r->fw_acked;
        r->plen     = report_fw_payload(&r->fw_sent, r->fw_first, r->payload);
        r->value    = 0;
        r->block    = 0;
        r->nbrs     = 0;
        new_token(r, c->rnd());
        return start(r, c, now_ms, out);
    }
    if (r->cfg_due && c->etag && c->etag(r->cfg_etag, &r->cfg_etag_len)) {
        if (r->cfg_etag_len > CONFIG_GET_ETAG_MAX) {
            r->cfg_etag_len = 0; /* never (src/etag.h): sent without one */
        }
        r->cfg_due   = false;
        r->cfg_timer = false;
        r->kind      = REPORT_CONFIG;
        r->value     = 0;
        r->block     = 0;
        r->nbrs      = 0;
        r->plen      = 0;
        config_get_begin(&r->cfg);
        new_token(r, c->rnd());
        return start(r, c, now_ms, out);
    }
    if (r->sen_due) {
        /* As stock: the next one (900 + uptime mod 300) s after this send. */
        uint32_t up_s = (now_ms - r->boot_ms) / 1000u;
        r->sen_due    = false;
        r->sen_timer  = true;
        r->sen_at     = now_ms + (REPORT_SEN_BASE_S + up_s % REPORT_SEN_SPREAD_S) * 1000u;
        r->kind       = REPORT_SEN;
        r->value      = REPORT_SEN_VALUE;
        r->payload[0] = (uint8_t)(REPORT_FID_SEN >> 8);
        r->payload[1] = (uint8_t)REPORT_FID_SEN;
        r->payload[2] = 1u;
        r->payload[3] = REPORT_SEN_VALUE;
        r->plen       = 4u;
        r->block      = 0;
        r->nbrs       = 0;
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
    if (r->kind == REPORT_CONFIG) {
        return cfg_answer(r, m, now_ms, out);
    }
    bool more = r->kind == REPORT_NEIGHBORS && (size_t)(r->block + 1u) * REPORT_BLOCK < r->plen;
    if (more && m->type == COAP_ACK && m->code == COAP_CONTINUE) {
        r->block++;
        r->next_block = true; /* sent on the next poll, with a new Message ID */
        return true;
    }
    out->done = true;
    if (r->kind == REPORT_FW && m->code >> 5 == 2u) {
        r->fw_acked = true; /* 0x014c no more, and no fw/state at a session start */
    }
    settle(r, now_ms);
    return true;
}
