#ifndef NET_RX_H
#define NET_RX_H

#include <stdbool.h>
#include <stdint.h>

/* Frames from the ENC28J60 to lwIP. Net task only.
 *
 * Each frame takes a whole buffer of lwIP's pool, however short it is, and the
 * server's data keeps its buffers until the session reads it. So a burst of
 * short messages from the server can hold them all. A frame then stays in the
 * chip, which has 6.5 KB for them, until the session has read. It is dropped
 * only if that frees nothing: the frame that the session waits for may be
 * behind it. TCP sends a dropped frame again, but only after 200 ms or more
 * (docs/design.md "When no receive buffer is free"). */

/* Passes of the net task, a tick or more apart, that a frame may wait. 0: none. */
#ifndef NET_RX_WAIT_PASSES
#define NET_RX_WAIT_PASSES 10
#endif

#define NET_RX_PER_PASS 16u

struct net_rx {
    uint8_t taken;              /* frames taken from the chip */
    uint8_t ok, crc, runt, own; /* own: our own frame came back */
    uint8_t bad;                /* crc and runt are among them */
    uint8_t dropped;            /* good ones, for want of a buffer */
    bool    waits;              /* one may be left in the chip: come back in a tick */
};

struct netif;

/* Reads up to NET_RX_PER_PASS frames and hands the good ones to `nif`. False if
 * the chip's receive buffer is inconsistent: it must be initialised again. */
bool net_rx(struct netif *nif, const uint8_t mac[6], struct net_rx *r);

#endif
