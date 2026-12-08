#ifndef SESSION_REQ_H
#define SESSION_REQ_H

/* The bytes of the bridge's own requests to the server (#15, #59): POST
 * auth/token, POST auth/key and GET time. Split from src/session.c, which
 * sends them and keeps the session's state, so that the host tests can
 * check them byte for byte (tests/host/test_session_req.c). Hardware
 * independent, no state.
 *
 * The login (docs/server-api.md "Stock bridge behaviour (P8.2 capture,
 * [V])"; owner decisions 1, 6 and 7 of 2026-12-08, #59):
 *   - With a credential in the identity record (version 3, src/store.h):
 *     as the stock bridge, only POST auth/token, payload TLV 0x0260 (the
 *     serial) then TLV 0x0007 (the credential, 16 bytes); then GET time.
 *   - Without one (version 1 or 2): POST auth/key, then POST auth/token,
 *     each with TLV 0x0260 only; then GET time (the login from before
 *     #59).
 *   - Every request carries option 12 (Content-Format) = 42 after its
 *     Uri-Path options, as stock's auth/token does, and, after auth/token,
 *     option 2048 with the session token (never on auth/token itself, as
 *     stock). Our 4-byte CoAP token stays; stock sends TKL 0 (decision 7). */

#include "store.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SESSION_REQ_TOKEN_LEN   4u /* our CoAP token, random per request */
#define SESSION_REQ_SESSION_LEN 8u /* option 2048: the token auth/token gave */

/* TLV field IDs (docs/server-api.md "Bridge sends"). */
#define SESSION_FID_SERIAL 0x0260u
#define SESSION_FID_CRED   0x0007u /* tanoclo stores it (lib/handlers.js:320-324) */

/* TLV 0x0260 with up to 16 characters, TLV 0x0007 with 16 bytes. */
#define SESSION_AUTH_PAYLOAD_MAX (3u + STORE_ID_SERIAL_MAX + 3u + STORE_ID_CRED_LEN)

/* The payload of POST auth/token or auth/key: TLV 0x0260 with id's serial,
 * then, if id->has_cred, TLV 0x0007 with id->cred. Its length; 0 (and out
 * zeroed) if !store_id_valid(id). The caller wipes out after use: it may
 * hold the credential. */
size_t session_auth_payload(const struct store_id *id, uint8_t out[SESSION_AUTH_PAYLOAD_MAX]);

/* One confirmable request into buf: Message ID mid, the token, a Uri-Path
 * option for each '/'-separated segment of uri, option 12 = 42, option
 * 2048 with the SESSION_REQ_SESSION_LEN bytes at session unless it is NULL,
 * then the payload if plen > 0. Its length, or 0 if it does not fit cap. */
size_t session_req_build(uint8_t       *buf,
                         size_t         cap,
                         uint8_t        code,
                         const char    *uri,
                         uint16_t       mid,
                         const uint8_t  token[SESSION_REQ_TOKEN_LEN],
                         const uint8_t *session,
                         const uint8_t *payload,
                         size_t         plen);

#endif
