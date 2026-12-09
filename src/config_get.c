/* GET d/<IB>/config (#59): request, Block2 transfer, TLV text. See
 * config_get.h. LOG ONLY: no TLV value leaves this file except as text. */
#include "config_get.h"

#include <stdio.h>
#include <string.h>

_Static_assert(CONFIG_GET_SZX <= 6u, "a valid SZX");
_Static_assert(CONFIG_GET_BODY_MAX / 16u < (1u << 12), "a Block2 NUM in two bytes");

void config_get_begin(struct config_get *g) {
    g->num      = 0;
    g->szx      = CONFIG_GET_SZX;
    g->blocks   = 0;
    g->len      = 0;
    g->etag_len = 0;
    g->why      = "";
}

size_t config_get_build(uint8_t       *out,
                        size_t         cap,
                        uint16_t       mid,
                        const uint8_t  token[CONFIG_GET_TOKEN_LEN],
                        const char    *serial,
                        const uint8_t *etag,
                        size_t         etag_len,
                        uint32_t       num,
                        unsigned       szx,
                        const uint8_t *session) {
    struct coap_writer w;
    coap_begin(&w, out, cap, COAP_CON, COAP_GET, mid, token, CONFIG_GET_TOKEN_LEN);
    if (etag_len > CONFIG_GET_ETAG_MAX) {
        return 0;
    }
    if (etag_len > 0u) {
        coap_option(&w, COAP_OPT_ETAG, etag, etag_len);
    }
    coap_option(&w, COAP_OPT_URI_PATH, "d", 1);
    coap_option(&w, COAP_OPT_URI_PATH, serial, strlen(serial));
    coap_option(&w, COAP_OPT_URI_PATH, "config", 6);
    uint8_t cf = COAP_CF_OCTET_STREAM;
    coap_option(&w, COAP_OPT_CONTENT_FORMAT, &cf, 1);
    uint8_t b[3];
    size_t  bl = coap_block1_put(num, false, szx, b); /* Block2 has Block1's encoding */
    coap_option(&w, COAP_OPT_BLOCK2, b, bl);
    if (session) {
        coap_option(&w, COAP_OPT_SESSION, session, CONFIG_GET_SESSION);
    }
    return w.overflow ? 0u : w.len;
}

/* The answer's first ETag option, if it is 1 to 8 bytes. */
static bool answer_etag(const struct coap_msg *m, const uint8_t **v, size_t *vl) {
    size_t         pos = 0;
    unsigned       num = 0;
    const uint8_t *val;
    size_t         len;
    while (coap_next_option(m, &pos, &num, &val, &len)) {
        if (num == COAP_OPT_ETAG) {
            if (len == 0u || len > CONFIG_GET_ETAG_MAX) {
                return false;
            }
            *v  = val;
            *vl = len;
            return true;
        }
        if (num > COAP_OPT_ETAG) {
            break;
        }
    }
    return false;
}

static enum config_get_rc bad(struct config_get *g, const char *why) {
    g->why = why;
    return CONFIG_GET_BAD;
}

/* A 2.05: the block asked for, or (block 0 without Block2) all of it. */
static enum config_get_rc content(struct config_get *g, const struct coap_msg *m) {
    uint32_t           num  = 0;
    bool               more = false;
    unsigned           szx  = 0;
    enum coap_block_rc b    = coap_block(m, COAP_OPT_BLOCK2, &num, &more, &szx);
    if (b == COAP_BLOCK_BAD) {
        return bad(g, "malformed Block2");
    }
    if (b == COAP_BLOCK_NONE) {
        if (g->num != 0u) {
            return bad(g, "no Block2 in the answer to a later block");
        }
        szx  = g->szx;
        more = false;
        if (m->payload_len > CONFIG_GET_BODY_MAX) {
            return bad(g, "config larger than the buffer");
        }
    } else {
        if (num != g->num) {
            return bad(g, "block number not the one asked for");
        }
        if (szx > g->szx) {
            return bad(g, "block larger than asked for");
        }
        if (num != 0u && szx != g->szx) {
            return bad(g, "block size changed during the transfer");
        }
        size_t size = (size_t)1u << (szx + 4u);
        if (m->payload_len > size || (more && m->payload_len != size)) {
            return bad(g, "block length does not match its size");
        }
    }
    const uint8_t *ev = NULL;
    size_t         el = 0;
    bool           et = answer_etag(m, &ev, &el);
    if (g->num == 0u) {
        g->etag_len = 0;
        if (et) {
            memcpy(g->etag, ev, el);
            g->etag_len = (uint8_t)el;
        }
    } else if (et && g->etag_len != 0u && (el != g->etag_len || memcmp(ev, g->etag, el) != 0)) {
        return bad(g, "ETag changed during the transfer");
    }
    size_t off = (size_t)g->num << (g->szx + 4u);
    if (g->num == 0u) {
        off = 0; /* a smaller size than asked: block 0 is still at 0 */
    }
    if (off != g->len) {
        return bad(g, "block not next to the one before");
    }
    if (m->payload_len > CONFIG_GET_BODY_MAX - g->len) {
        return bad(g, "config larger than the buffer");
    }
    if (m->payload_len > 0u) { /* no payload: m->payload may be NULL */
        memcpy(g->body + g->len, m->payload, m->payload_len);
        g->len += m->payload_len;
    }
    g->blocks++;
    g->szx = szx; /* the server's size from block 0 on */
    if (more) {
        g->num++;
        return CONFIG_GET_NEXT;
    }
    return CONFIG_GET_CONTENT;
}

enum config_get_rc config_get_answer(struct config_get *g, const struct coap_msg *m) {
    if (m->type == COAP_RST) {
        return bad(g, "Reset");
    }
    if (m->type != COAP_ACK) {
        return bad(g, "not an ACK");
    }
    unsigned cls = m->code >> 5;
    if (m->code == COAP_UNAUTH || cls == 5u) {
        return CONFIG_GET_IGNORED;
    }
    if (cls == 4u) {
        return CONFIG_GET_CLEAR;
    }
    if (m->code == COAP_VALID) {
        return g->num == 0u ? CONFIG_GET_VALID : bad(g, "2.03 to a later block");
    }
    if (m->code == COAP_CONTENT) {
        return content(g, m);
    }
    if (m->code == 0u) {
        return bad(g, "empty ACK (a separate answer is not taken)");
    }
    return bad(g, "unexpected code");
}

/* The config TLVs named in the log (P8.2 research notes section 3 [D]):
 * what stock does with each, and that we do nothing with any of them. */
struct known {
    uint16_t    fid;
    const char *name;
};
static const struct known known[] = {
    {0x0143u, "stock: feature flags"},
    {0x015cu, "home id"},
    {0x0158u, "stock: stored only"},
    {0x016au, "RF channel: logged only, never applied"},
    {0x021bu, "stock: u16"},
    {0x0221u, "stock: u8"},
    {0x015au, "stock: an ETag in the body; not used"},
};

bool config_get_tlv_line(const struct config_get *g, size_t *pos, char *out, size_t cap) {
    size_t p = *pos;
    if (cap == 0u || p >= g->len) {
        return false;
    }
    if (g->len - p < 3u) {
        snprintf(
            out, cap, "%u byte(s) left at byte %u, not a TLV", (unsigned)(g->len - p), (unsigned)p);
        *pos = g->len;
        return true;
    }
    unsigned fid = (unsigned)g->body[p] << 8 | g->body[p + 1u];
    size_t   l   = g->body[p + 2u];
    if (l > g->len - p - 3u) {
        snprintf(
            out, cap, "0x%04x (%u B) runs past the end at byte %u", fid, (unsigned)l, (unsigned)p);
        *pos = g->len;
        return true;
    }
    const char *name = NULL;
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++) {
        if (known[i].fid == fid) {
            name = known[i].name;
        }
    }
    if (name && l >= 1u && l <= 4u) {
        uint32_t v = 0;
        for (size_t i = 0; i < l; i++) {
            v = v << 8 | g->body[p + 3u + i];
        }
        snprintf(out, cap, "0x%04x (%u B) = %lu (%s)", fid, (unsigned)l, (unsigned long)v, name);
    } else if (name) {
        snprintf(out, cap, "0x%04x (%u B) (%s)", fid, (unsigned)l, name);
    } else {
        snprintf(out, cap, "0x%04x (%u B)", fid, (unsigned)l);
    }
    *pos = p + 3u + l;
    return true;
}
