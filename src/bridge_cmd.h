#ifndef BRIDGE_CMD_H
#define BRIDGE_CMD_H

/* The server's control requests for the bridge itself (#59): d/identify,
 * d/info, d/reboot and d/rfkey, answered as the stock bridge answers them.
 * Hardware independent: which request it is and the code of the answer
 * (tests/host/test_coap.c); src/session.c sends the answer (coap_reply(),
 * a piggybacked ACK echoing the token, option 12 = 42) and acts on it.
 *
 * What tanoclo sends, CON to the bridge's own address
 * (tanoclo/ws-server/lib/commands/device.js:263-288, and :475-488 for
 * d/rfkey; options 7 = ffff and 12 = 2a, no payload) [D], and what the stock
 * bridge answers (P8.2 capture A, #54 section 7: every answer a piggybacked
 * ACK with the token echoed and option 12 = 2a, within 10 ms) [V]:
 *   PUT d/identify    2.04; nothing sent upstream after it
 *   GET d/info        4.04 (not a resource on the stock bridge; tanoclo's
 *                     mesh probe sends it to devices, not to the bridge,
 *                     ws-server/lib/mesh-recovery.js:47-66)
 *   POST d/reboot     2.04, then a reboot 5-12 s later (section 8)
 *   GET d/rfkey       2.05 with one TLV 0x0003 of 16 bytes, the network
 *                     key (sections 7 (c) and 9, also to the tado cloud)
 * d/rfkey is answered as stock, to any server (owner decision 2,
 * 2026-12-08), by bridge_cmd_rfkey_reply(); with no active network (none
 * created yet, or a record this image does not use) it is 4.04 with no
 * payload: what stock answers then was not observed, and 4.04 hands out
 * nothing and ends the server's resends [I].
 * Another method on d/identify, d/reboot or d/rfkey gets 4.05 (RFC 7252
 * 5.9.2.6): what stock does then is not known [I]; d/info is 4.04 for every
 * method, as a resource that does not exist [I]. tanoclo stops resending on
 * any ACK with its Message ID (lib/coap-transport.js:237-265), so every
 * answer ends its resends. */

#include "coap.h"

#include <stddef.h>
#include <stdint.h>

enum bridge_cmd {
    BRIDGE_CMD_NONE,     /* none of these paths: not ours to answer here */
    BRIDGE_CMD_IDENTIFY, /* PUT d/identify: 2.04, the LEDs show it */
    BRIDGE_CMD_INFO,     /* d/info: 4.04 */
    BRIDGE_CMD_REBOOT,   /* POST d/reboot: 2.04, then the reboot */
    BRIDGE_CMD_METHOD,   /* d/identify, d/reboot or d/rfkey with another method: 4.05 */
    BRIDGE_CMD_RFKEY,    /* GET d/rfkey: 2.05 with the network key, or 4.04 without one */
};

/* Which of them m (a request for the bridge's own address) is, by its
 * Uri-Path, exactly "d" / "<name>", and method. */
enum bridge_cmd bridge_cmd_of(const struct coap_msg *m);

/* The answer's code; 0 for NONE, which gets none. RFKEY: 2.05, the code
 * with a key (bridge_cmd_rfkey_reply() gives 4.04 without one). */
uint8_t bridge_cmd_code(enum bridge_cmd c);

/* TLV 0x0003 (tanoclo reads it as the RF key, lib/handlers/device-handlers.js:314). */
#define BRIDGE_CMD_FID_RFKEY 0x0003u
#define BRIDGE_CMD_KEY_LEN   16u
/* coap_reply() plus the marker and one TLV of 16 bytes. */
#define BRIDGE_CMD_RFKEY_REPLY_MAX (COAP_REPLY_MAX + 1u + 3u + BRIDGE_CMD_KEY_LEN)

/* The answer to GET d/rfkey (req): with key, a piggybacked 2.05, the token
 * echoed, option 12 = 42 and the payload 00 03 10 <key>, as stock; with key
 * NULL (no active network), 4.04 with option 12 = 42 and no payload. Its
 * length, or 0 if it does not fit cap (buf is then zeroed). The caller
 * wipes buf after sending: it holds the network key. */
size_t
bridge_cmd_rfkey_reply(const struct coap_msg *req, const uint8_t *key, uint8_t *buf, size_t cap);

#endif
