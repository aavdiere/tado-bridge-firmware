#include "net_rx.h"

#include "enc28j60.h"

#include "lwip/netif.h"
#include "lwip/pbuf.h"

#include <string.h>

/* A frame is in one piece, so whoever gets it can read it from p->payload. */
_Static_assert(PBUF_POOL_BUFSIZE >= ETH_PAD_SIZE + ENC_TX_MAX, "a frame fits one pool buffer");

bool net_rx(struct netif *nif, const uint8_t mac[6], struct net_rx *r) {
    static int waited; /* passes since there was a buffer */
    *r = (struct net_rx){0};
    while (r->taken < NET_RX_PER_PASS) {
        /* The buffer first: a frame that has been begun cannot be left. */
        struct pbuf *p = pbuf_alloc(PBUF_RAW, ETH_PAD_SIZE + ENC_TX_MAX, PBUF_POOL);
        if (p != NULL) {
            waited = 0;
        } else if (waited < NET_RX_WAIT_PASSES) {
            waited++;
            r->waits = true;
            return true;
        }

        uint32_t rsv = 0;
        uint16_t len = enc28j60_rx_begin(&rsv);
        if (len == 0u || len == ENC_RX_CORRUPT) {
            if (p != NULL) {
                pbuf_free(p);
            }
            return len == 0u;
        }
        r->taken++;

        bool good = (rsv & ENC_RSV_RX_OK) != 0u, runt = good && len + 4u < ENC_RX_MIN;
        if (!good || runt || p == NULL) {
            enc28j60_rx_end();
            if (good && !runt) {
                r->dropped++;
            } else {
                r->bad++;
                r->runt += runt; /* enc28j60.txt:1720-1725 */
                r->crc += !good && (rsv & ENC_RSV_CRC) != 0u;
            }
            if (p != NULL) {
                pbuf_free(p);
            }
            continue;
        }
        pbuf_realloc(p, (u16_t)(len + ETH_PAD_SIZE));
        uint8_t *frame = (uint8_t *)p->payload + ETH_PAD_SIZE;
        enc28j60_rx_read(frame, len);
        enc28j60_rx_end();

        if (memcmp(frame + 6, mac, 6) == 0) {
            pbuf_free(p);
            r->own++; /* our own frame looped back: HDLDIS not working */
            continue;
        }
        r->ok++;
        if (nif->input(p, nif) != ERR_OK) {
            pbuf_free(p);
        }
    }
    return true;
}
