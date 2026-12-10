/* The joiner report (#41). See pair_found.h. */
#include "pair_found.h"

#include "mbedtls/platform_util.h"

#include <string.h>

/* --- Queue ---------------------------------------------------------------------- */
/* head is written by the poster only, tail by the sender only; a slot is
 * written by the poster, before the release of head that hands it over,
 * and then only by the sender, which wipes it before the release of tail
 * that gives it back. The counters run freely: PAIR_FOUND_QUEUE divides
 * 2^32. */
static struct pair_found_report q[PAIR_FOUND_QUEUE];
static uint32_t                 head, tail, full;

enum pair_found_post pair_found_post(const uint8_t ipv6[16], const uint8_t *key) {
    uint32_t h = head;
    uint32_t t = __atomic_load_n(&tail, __ATOMIC_ACQUIRE);
    /* Slot t is the report being sent (or about to be): not compared. A
     * tail that has moved on meanwhile only means one slot less compared. */
    for (uint32_t i = t + 1u; i - t < h - t; i++) {
        if (memcmp(q[i % PAIR_FOUND_QUEUE].ipv6, ipv6, 16) == 0) {
            return PAIR_FOUND_ALREADY;
        }
    }
    if (h - t >= PAIR_FOUND_QUEUE) {
        __atomic_store_n(&full, full + 1u, __ATOMIC_RELAXED);
        return PAIR_FOUND_FULL;
    }
    struct pair_found_report *r = &q[h % PAIR_FOUND_QUEUE];
    memcpy(r->ipv6, ipv6, 16);
    r->has_key = key != NULL;
    if (key) {
        memcpy(r->key, key, PAIR_FOUND_KEY_LEN);
    } else {
        memset(r->key, 0, PAIR_FOUND_KEY_LEN);
    }
    __atomic_store_n(&head, h + 1u, __ATOMIC_RELEASE);
    return PAIR_FOUND_QUEUED;
}

bool pair_found_peek(struct pair_found_report *r) {
    uint32_t t = tail;
    if (__atomic_load_n(&head, __ATOMIC_ACQUIRE) == t) {
        return false;
    }
    *r = q[t % PAIR_FOUND_QUEUE];
    return true;
}

void pair_found_pop(void) {
    uint32_t t = tail;
    if (__atomic_load_n(&head, __ATOMIC_ACQUIRE) != t) {
        mbedtls_platform_zeroize(&q[t % PAIR_FOUND_QUEUE], sizeof q[0]);
        __atomic_store_n(&tail, t + 1u, __ATOMIC_RELEASE);
    }
}

uint32_t pair_found_full_count(void) {
    return __atomic_load_n(&full, __ATOMIC_RELAXED);
}

/* --- Order of the copies (net task only) --------------------------------------- */
static struct {
    struct pair_found_report r;
    uint32_t                 due_ms;
} sec[PAIR_FOUND_SECONDS];
static unsigned sec_first, sec_n;

enum pair_found_next pair_found_next(uint32_t now_ms) {
    if (__atomic_load_n(&head, __ATOMIC_ACQUIRE) != tail && sec_n < PAIR_FOUND_SECONDS) {
        return PAIR_FOUND_NEXT_FIRST;
    }
    if (sec_n != 0u && (int32_t)(now_ms - sec[sec_first].due_ms) >= 0) {
        return PAIR_FOUND_NEXT_SECOND;
    }
    return PAIR_FOUND_NEXT_NONE;
}

void pair_found_first_done(bool second, uint32_t due_ms) {
    uint32_t t = tail;
    if (__atomic_load_n(&head, __ATOMIC_ACQUIRE) == t) {
        return;
    }
    if (second && sec_n < PAIR_FOUND_SECONDS) {
        unsigned i    = (sec_first + sec_n) % PAIR_FOUND_SECONDS;
        sec[i].r      = q[t % PAIR_FOUND_QUEUE];
        sec[i].due_ms = due_ms;
        sec_n++;
    }
    pair_found_pop();
}

bool pair_found_second_peek(struct pair_found_report *r) {
    if (sec_n == 0u) {
        return false;
    }
    *r = sec[sec_first].r;
    return true;
}

void pair_found_second_done(void) {
    if (sec_n == 0u) {
        return;
    }
    mbedtls_platform_zeroize(&sec[sec_first], sizeof sec[0]);
    sec_first = (sec_first + 1u) % PAIR_FOUND_SECONDS;
    sec_n--;
}

bool pair_found_unsent(const uint8_t ipv6[16], bool first_sent) {
    uint32_t t = tail;
    uint32_t h = __atomic_load_n(&head, __ATOMIC_ACQUIRE);
    /* Slots from tail to head are the poster's no more: read safely. */
    for (uint32_t i = t + (first_sent ? 1u : 0u); i - t < h - t; i++) {
        if (memcmp(q[i % PAIR_FOUND_QUEUE].ipv6, ipv6, 16) == 0) {
            return true;
        }
    }
    return false;
}

/* --- The request and its answer ---------------------------------------------- */
size_t pair_found_build(uint8_t                        *out,
                        size_t                          cap,
                        uint16_t                        mid,
                        const uint8_t                   token[PAIR_FOUND_TOKEN_LEN],
                        const uint8_t                  *session,
                        const char                     *serial,
                        const struct pair_found_report *r) {
    char   seg[PAIR_REMOTE_SEGMENT_MAX];
    size_t sl = pair_remote_segment(serial, seg);
    if (sl == 0u) {
        mbedtls_platform_zeroize(out, cap);
        return 0u;
    }
    uint8_t p[PAIR_FOUND_PAYLOAD_MAX];
    size_t  pl = 0;
    p[pl++]    = PAIR_FOUND_TAG_IPV6;
    p[pl++]    = 16u;
    memcpy(p + pl, r->ipv6, 16);
    pl += 16u;
    if (r->has_key) {
        p[pl++] = PAIR_FOUND_TAG_KEY;
        p[pl++] = PAIR_FOUND_KEY_LEN;
        memcpy(p + pl, r->key, PAIR_FOUND_KEY_LEN);
        pl += PAIR_FOUND_KEY_LEN;
    }
    struct coap_writer w;
    coap_begin(&w, out, cap, COAP_CON, COAP_POST, mid, token, PAIR_FOUND_TOKEN_LEN);
    coap_option(&w, COAP_OPT_URI_PATH, "d", 1);
    coap_option(&w, COAP_OPT_URI_PATH, "I", 1);
    coap_option(&w, COAP_OPT_URI_PATH, seg, sl);
    coap_option(&w, COAP_OPT_URI_PATH, "pair", 4);
    coap_option(&w, COAP_OPT_URI_PATH, "found", 5);
    /* Option 12 = 42 between Uri-Path and 2048, as stock (capture B, B1). */
    uint8_t cf = COAP_CF_OCTET_STREAM;
    coap_option(&w, COAP_OPT_CONTENT_FORMAT, &cf, 1);
    if (session) {
        coap_option(&w, COAP_OPT_SESSION, session, PAIR_FOUND_SESSION_LEN);
    }
    coap_payload(&w, p, pl);
    mbedtls_platform_zeroize(p, sizeof p);
    if (w.overflow) {
        mbedtls_platform_zeroize(out, cap);
        return 0u;
    }
    return w.len;
}

/* One-byte tag, one-byte length, value, as tanoclo writes it
 * (handlers.js:200-203): a value of 16 bytes under tag 0x06. */
static bool has_key(const uint8_t *p, size_t n) {
    size_t i = 0;
    while (n - i >= 2u && n - i - 2u >= p[i + 1u]) {
        if (p[i] == PAIR_FOUND_TAG_KEY && p[i + 1u] == 16u) {
            return true;
        }
        i += 2u + p[i + 1u];
    }
    return false;
}

enum pair_found_answer pair_found_answer(const struct coap_msg *m) {
    if (m->type == COAP_RST || (m->code >> 5) >= 4u) {
        return PAIR_FOUND_ANS_REFUSED;
    }
    if (m->code == 0u) {
        return PAIR_FOUND_ANS_EMPTY;
    }
    if ((m->code >> 5) == 2u && has_key(m->payload, m->payload_len)) {
        return PAIR_FOUND_ANS_KEY;
    }
    return (m->code >> 5) == 2u ? PAIR_FOUND_ANS_NO_KEY : PAIR_FOUND_ANS_REFUSED;
}

/* --- Retransmission --------------------------------------------------------------- */
void pair_found_tx_start(struct pair_found_tx *tx,
                         uint16_t              mid,
                         const uint8_t         token[PAIR_FOUND_TOKEN_LEN],
                         uint32_t              now_ms,
                         uint32_t              rnd) {
    tx->active = true;
    tx->mid    = mid;
    memcpy(tx->token, token, PAIR_FOUND_TOKEN_LEN);
    tx->sends    = 1u;
    tx->first_ms = now_ms;
    tx->last_ms  = now_ms;
    /* ACK_TIMEOUT to ACK_TIMEOUT * ACK_RANDOM_FACTOR (RFC 7252 4.2). */
    tx->timeout_ms = PAIR_FOUND_ACK_TIMEOUT_MS + rnd % (PAIR_FOUND_ACK_TIMEOUT_MS / 2u + 1u);
}

enum pair_found_due pair_found_tx_due(struct pair_found_tx *tx, uint32_t now_ms) {
    if (!tx->active || now_ms - tx->last_ms < tx->timeout_ms) {
        return PAIR_FOUND_WAIT;
    }
    if (tx->sends >= PAIR_FOUND_SENDS) {
        tx->active = false;
        return PAIR_FOUND_GIVE_UP;
    }
    tx->sends++;
    tx->last_ms = now_ms;
    tx->timeout_ms *= 2u;
    return PAIR_FOUND_RESEND;
}

bool pair_found_tx_match(const struct pair_found_tx *tx, const struct coap_msg *m) {
    if (!tx->active || m->mid != tx->mid) {
        return false;
    }
    if (m->type == COAP_RST || (m->type == COAP_ACK && m->code == 0u && m->tkl == 0u)) {
        return true; /* a Reset, or an empty ACK: neither carries a token */
    }
    return m->type == COAP_ACK && m->tkl == PAIR_FOUND_TOKEN_LEN
           && memcmp(m->token, tx->token, PAIR_FOUND_TOKEN_LEN) == 0;
}
