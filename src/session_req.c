/* The bridge's own requests (#15, #59). See session_req.h. */
#include "session_req.h"

#include "coap.h"

#include <string.h>

_Static_assert(SESSION_AUTH_PAYLOAD_MAX == 38u, "two TLVs of at most 16 bytes");

size_t session_auth_payload(const struct store_id *id, uint8_t out[SESSION_AUTH_PAYLOAD_MAX]) {
    size_t n = 0;
    memset(out, 0, SESSION_AUTH_PAYLOAD_MAX);
    if (!store_id_valid(id)
        || !tlv_put(
            out, SESSION_AUTH_PAYLOAD_MAX, &n, SESSION_FID_SERIAL, id->serial, strlen(id->serial))
        || (id->has_cred
            && !tlv_put(out,
                        SESSION_AUTH_PAYLOAD_MAX,
                        &n,
                        SESSION_FID_CRED,
                        id->cred,
                        STORE_ID_CRED_LEN))) {
        memset(out, 0, SESSION_AUTH_PAYLOAD_MAX);
        return 0;
    }
    return n;
}

size_t session_req_build(uint8_t       *buf,
                         size_t         cap,
                         uint8_t        code,
                         const char    *uri,
                         uint16_t       mid,
                         const uint8_t  token[SESSION_REQ_TOKEN_LEN],
                         const uint8_t *session,
                         const uint8_t *payload,
                         size_t         plen) {
    struct coap_writer w;
    coap_begin(&w, buf, cap, COAP_CON, code, mid, token, SESSION_REQ_TOKEN_LEN);
    for (const char *s = uri; *s;) {
        const char *e = strchr(s, '/');
        size_t      n = e ? (size_t)(e - s) : strlen(s);
        coap_option(&w, COAP_OPT_URI_PATH, s, n);
        s += n + (e ? 1u : 0u);
    }
    /* Option 12 = 42 on our own requests too (owner decision 7,
     * 2026-12-08): stock's auth/token carries it between the Uri-Path
     * options and the payload (P8.2 capture A) [V]. */
    uint8_t cf = COAP_CF_OCTET_STREAM;
    coap_option(&w, COAP_OPT_CONTENT_FORMAT, &cf, 1);
    /* After auth/token, the session token as option 2048. tanoclo only
     * compares it and logs a mismatch
     * (tanoclo/ws-server/lib/message-router/index.js:461-467); its docs say
     * it is checked on every payload (docs/server-api.md, conflict table) [I]. */
    if (session) {
        coap_option(&w, COAP_OPT_SESSION, session, SESSION_REQ_SESSION_LEN);
    }
    coap_payload(&w, payload, plen);
    return w.overflow ? 0u : w.len;
}
