/* Minimal CoAP codec (RFC 7252 section 3) and tado TLV (#15). */
#include "coap.h"

#include <string.h>

static void put(struct coap_writer *w, const void *d, size_t n) {
    if (w->overflow || w->len + n > w->cap) {
        w->overflow = true;
        return;
    }
    memcpy(w->buf + w->len, d, n);
    w->len += n;
}

static void put8(struct coap_writer *w, uint8_t v) {
    put(w, &v, 1);
}

void coap_begin(struct coap_writer *w,
                uint8_t            *buf,
                size_t              cap,
                uint8_t             type,
                uint8_t             code,
                uint16_t            mid,
                const uint8_t      *token,
                size_t              tkl) {
    *w = (struct coap_writer){.buf = buf, .cap = cap};
    /* Ver 1, T, TKL; Code; Message ID (RFC 7252 3). */
    put8(w, (uint8_t)(0x40u | (type << 4) | (tkl & 0x0Fu)));
    put8(w, code);
    put8(w, (uint8_t)(mid >> 8));
    put8(w, (uint8_t)mid);
    put(w, token, tkl);
}

/* Delta or length nibble with 1- or 2-byte extension (RFC 7252 3.1). */
static uint8_t nibble(unsigned v, uint8_t ext[2], size_t *ext_len) {
    if (v < 13u) {
        *ext_len = 0;
        return (uint8_t)v;
    }
    if (v < 269u) {
        ext[0]   = (uint8_t)(v - 13u);
        *ext_len = 1;
        return 13u;
    }
    v -= 269u;
    ext[0]   = (uint8_t)(v >> 8);
    ext[1]   = (uint8_t)v;
    *ext_len = 2;
    return 14u;
}

void coap_option(struct coap_writer *w, unsigned num, const void *val, size_t len) {
    uint8_t de[2], le[2];
    size_t  dn, ln;
    uint8_t d = nibble(num - w->last_opt, de, &dn);
    uint8_t l = nibble((unsigned)len, le, &ln);
    put8(w, (uint8_t)(d << 4 | l));
    put(w, de, dn);
    put(w, le, ln);
    put(w, val, len);
    w->last_opt = num;
}

void coap_payload(struct coap_writer *w, const void *data, size_t len) {
    if (len > 0u) {
        put8(w, 0xFFu);
        put(w, data, len);
    }
}

/* Reads a nibble's value; false if it runs past the end or is 15. */
static bool ext_value(unsigned nib, const uint8_t *p, size_t end, size_t *pos, unsigned *v) {
    if (nib < 13u) {
        *v = nib;
        return true;
    }
    if (nib == 13u && *pos + 1u <= end) {
        *v = 13u + p[*pos];
        *pos += 1u;
        return true;
    }
    if (nib == 14u && *pos + 2u <= end) {
        *v = 269u + ((unsigned)p[*pos] << 8 | p[*pos + 1u]);
        *pos += 2u;
        return true;
    }
    return false;
}

bool coap_parse(const uint8_t *buf, size_t len, struct coap_msg *m) {
    if (len < 4u || (buf[0] >> 6) != 1u) {
        return false;
    }
    *m      = (struct coap_msg){0};
    m->type = (buf[0] >> 4) & 3u;
    m->tkl  = buf[0] & 0x0Fu;
    m->code = buf[1];
    m->mid  = (uint16_t)(buf[2] << 8 | buf[3]);
    if (m->tkl > 8u || 4u + m->tkl > len) {
        return false;
    }
    m->token   = buf + 4;
    size_t pos = 4u + m->tkl;
    m->opts    = buf + pos;
    /* Walk the options to find the payload marker. */
    while (pos < len && buf[pos] != 0xFFu) {
        unsigned d, l;
        uint8_t  b = buf[pos++];
        if (!ext_value(b >> 4, buf, len, &pos, &d) || !ext_value(b & 0x0Fu, buf, len, &pos, &l)
            || pos + l > len) {
            return false;
        }
        pos += l;
    }
    m->opts_len = (size_t)(buf + pos - m->opts);
    if (pos < len) {
        pos++; /* 0xFF */
        if (pos == len) {
            return false; /* marker without payload is a format error (RFC 7252 3) */
        }
        m->payload     = buf + pos;
        m->payload_len = len - pos;
    }
    return true;
}

bool coap_next_option(
    const struct coap_msg *m, size_t *pos, unsigned *num, const uint8_t **val, size_t *vlen) {
    if (*pos >= m->opts_len) {
        return false;
    }
    unsigned d, l;
    uint8_t  b = m->opts[(*pos)++];
    if (!ext_value(b >> 4, m->opts, m->opts_len, pos, &d)
        || !ext_value(b & 0x0Fu, m->opts, m->opts_len, pos, &l) || *pos + l > m->opts_len) {
        return false;
    }
    *num += d;
    *val  = m->opts + *pos;
    *vlen = l;
    *pos += l;
    return true;
}

void coap_path(const struct coap_msg *m, char *out, size_t cap) {
    size_t         pos = 0, n = 0, vlen;
    unsigned       num = 0;
    const uint8_t *val;
    out[0] = '\0';
    while (coap_next_option(m, &pos, &num, &val, &vlen)) {
        if (num != COAP_OPT_URI_PATH) {
            continue;
        }
        if (n > 0u && n + 1u < cap) {
            out[n++] = '/';
        }
        for (size_t i = 0; i < vlen && n + 1u < cap; i++) {
            char c   = (char)val[i];
            out[n++] = (c >= 0x20 && c < 0x7F) ? c : '?';
        }
        out[n] = '\0';
    }
}

bool coap_path_is(const struct coap_msg *m, const char *uri) {
    size_t         pos = 0, vlen;
    unsigned       num = 0;
    const uint8_t *val;
    const char    *s    = uri;
    bool           more = *s != '\0'; /* a segment of uri is still to match */
    while (coap_next_option(m, &pos, &num, &val, &vlen)) {
        if (num != COAP_OPT_URI_PATH) {
            continue;
        }
        const char *e = strchr(s, '/');
        size_t      n = e ? (size_t)(e - s) : strlen(s);
        if (!more || vlen != n || memcmp(val, s, n) != 0) {
            return false;
        }
        s += n;
        more = e != NULL;
        s += more ? 1u : 0u;
    }
    /* coap_parse() has checked every option, so the walk ends at the
     * payload marker or the end of the message. */
    return !more;
}

size_t coap_reply(const struct coap_msg *req, uint8_t code, uint8_t *buf, size_t cap) {
    return coap_reply_payload(req, code, NULL, 0, buf, cap);
}

size_t coap_reply_payload(const struct coap_msg *req,
                          uint8_t                code,
                          const uint8_t         *payload,
                          size_t                 plen,
                          uint8_t               *buf,
                          size_t                 cap) {
    struct coap_writer w;
    coap_begin(&w, buf, cap, COAP_ACK, code, req->mid, req->token, req->tkl);
    uint8_t cf = COAP_CF_OCTET_STREAM;
    coap_option(&w, COAP_OPT_CONTENT_FORMAT, &cf, 1);
    coap_payload(&w, payload, plen);
    return w.overflow ? 0u : w.len;
}

enum coap_block_rc
coap_block(const struct coap_msg *m, unsigned opt, uint32_t *num, bool *more, unsigned *szx) {
    size_t         pos = 0, vlen;
    unsigned       n   = 0;
    const uint8_t *val;
    while (coap_next_option(m, &pos, &n, &val, &vlen)) {
        if (n != opt) {
            continue;
        }
        if (vlen > 3u) {
            return COAP_BLOCK_BAD;
        }
        uint32_t v = 0;
        for (size_t i = 0; i < vlen; i++) {
            v = v << 8 | val[i];
        }
        if ((v & 7u) == 7u) {
            return COAP_BLOCK_BAD; /* SZX 7 is reserved (RFC 7959 2.2) */
        }
        *num  = v >> 4;
        *more = (v & 8u) != 0;
        *szx  = v & 7u;
        return COAP_BLOCK_OK;
    }
    return COAP_BLOCK_NONE;
}

bool coap_block1(const struct coap_msg *m, uint32_t *num, bool *more, unsigned *szx) {
    return coap_block(m, COAP_OPT_BLOCK1, num, more, szx) == COAP_BLOCK_OK;
}

size_t coap_block1_put(uint32_t num, bool more, unsigned szx, uint8_t out[3]) {
    uint32_t v = num << 4 | (more ? 8u : 0u) | (szx & 7u);
    size_t   n = v == 0u ? 0u : v < 0x100u ? 1u : v < 0x10000u ? 2u : 3u;
    for (size_t i = 0; i < n; i++) {
        out[i] = (uint8_t)(v >> (8u * (n - 1u - i)));
    }
    return n;
}

bool tlv_put(uint8_t *buf, size_t cap, size_t *len, uint16_t fid, const void *val, size_t vlen) {
    if (vlen > 255u || *len + 3u + vlen > cap) {
        return false;
    }
    uint8_t *p = buf + *len;
    p[0]       = (uint8_t)(fid >> 8);
    p[1]       = (uint8_t)fid;
    p[2]       = (uint8_t)vlen;
    memcpy(p + 3, val, vlen);
    *len += 3u + vlen;
    return true;
}

bool tlv_find(const uint8_t *buf, size_t len, uint16_t fid, const uint8_t **val, size_t *vlen) {
    size_t pos = 0;
    while (pos + 3u <= len) {
        uint16_t f = (uint16_t)(buf[pos] << 8 | buf[pos + 1u]);
        size_t   l = buf[pos + 2u];
        if (pos + 3u + l > len) {
            return false;
        }
        if (f == fid) {
            *val  = buf + pos + 3u;
            *vlen = l;
            return true;
        }
        pos += 3u + l;
    }
    return false;
}
