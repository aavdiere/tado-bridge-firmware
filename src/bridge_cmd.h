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
 *   GET d/rfkey       2.05 with TLV 0x0003, the network key: NOT answered
 *                     here (returning the key is an owner decision, #59),
 *                     only logged
 * Another method on d/identify or d/reboot gets 4.05 (RFC 7252 5.9.2.6):
 * what stock does then is not known [I]; d/info is 4.04 for every method,
 * as a resource that does not exist [I]. tanoclo stops resending on any ACK
 * with its Message ID (lib/coap-transport.js:237-265), so every answer
 * ends its resends; a request that gets none (d/rfkey) is resent 5 times. */

#include "coap.h"

#include <stdint.h>

enum bridge_cmd {
    BRIDGE_CMD_NONE,     /* none of these paths: not ours to answer here */
    BRIDGE_CMD_IDENTIFY, /* PUT d/identify: 2.04, the LEDs show it */
    BRIDGE_CMD_INFO,     /* d/info: 4.04 */
    BRIDGE_CMD_REBOOT,   /* POST d/reboot: 2.04, then the reboot */
    BRIDGE_CMD_METHOD,   /* d/identify or d/reboot with another method: 4.05 */
    BRIDGE_CMD_RFKEY,    /* d/rfkey: no answer (owner decision), logged */
};

/* Which of them m (a request for the bridge's own address) is, by its
 * Uri-Path, exactly "d" / "<name>", and method. */
enum bridge_cmd bridge_cmd_of(const struct coap_msg *m);

/* The answer's code; 0 for NONE and RFKEY, which get none. */
uint8_t bridge_cmd_code(enum bridge_cmd c);

#endif
