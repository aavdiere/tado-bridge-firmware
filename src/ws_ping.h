#ifndef WS_PING_H
#define WS_PING_H

/* The WebSocket keepalive (#15, #59 owner decision 5, 2026-12-08), split
 * from src/ws.c so that the host tests can check it
 * (tests/host/test_ws_ping.c). Hardware independent, no state of its own.
 *
 * As the stock bridge (P8.2 capture A, sections 5 and 8) [V]: an empty
 * PING 1.0 s after the upgrade's 101 (21:15:29.267 to 30.270; 1.09 s
 * after the reboot), then every 30.0 s on a phase fixed to the
 * connection, whether or not other frames were sent or received. Ours
 * keeps its liveness check [I]: a ping with no frame at all from the
 * server within WS_PONG_TIMEOUT_MS after it ends the connection (any frame
 * counts, not only the PONG). What stock does without a PONG was not
 * observed. tanoclo answers each PING at once (capture A, section 5), and
 * its uWebSockets server never pings itself (idleTimeout 0,
 * tanoclo/ws-server/server.js:404-408) [D]. */

#include <stdbool.h>
#include <stdint.h>

#define WS_PING_FIRST_MS   1000u
#define WS_PING_PERIOD_MS  30000u
#define WS_PONG_TIMEOUT_MS 10000u
_Static_assert(WS_PONG_TIMEOUT_MS < WS_PING_PERIOD_MS, "one ping outstanding at most");

struct ws_ping {
    uint32_t next_ms; /* the next ping is due at this ms clock */
    uint32_t sent_ms; /* the outstanding ping went then */
    bool     outstanding;
};

enum ws_ping_do {
    WS_PING_NOTHING,
    WS_PING_SEND, /* queue a PING now; ws_ping_sent() once it is queued */
    WS_PING_DEAD, /* no frame from the server within WS_PONG_TIMEOUT_MS of a ping */
};

/* The connection is open (the 101 came) at now_ms. */
void ws_ping_start(struct ws_ping *p, uint32_t now_ms);
/* Any frame came from the server. */
void ws_ping_rx(struct ws_ping *p);
/* What to do at now_ms (wrap-safe for spans below 2^31 ms). */
enum ws_ping_do ws_ping_due(const struct ws_ping *p, uint32_t now_ms);
/* A PING was queued at now_ms: outstanding from now, the next one on the
 * fixed phase (a slot already passed is skipped, not caught up). A ping
 * that could not be queued is not marked: ws_ping_due() says SEND again on
 * the next call, and the phase stays. */
void ws_ping_sent(struct ws_ping *p, uint32_t now_ms);

#endif
