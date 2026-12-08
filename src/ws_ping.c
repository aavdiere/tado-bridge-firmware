/* The WebSocket keepalive (#15, #59). See ws_ping.h. */
#include "ws_ping.h"

static bool reached(uint32_t now_ms, uint32_t at_ms) {
    return (int32_t)(now_ms - at_ms) >= 0;
}

void ws_ping_start(struct ws_ping *p, uint32_t now_ms) {
    p->next_ms     = now_ms + WS_PING_FIRST_MS;
    p->sent_ms     = now_ms;
    p->outstanding = false;
}

void ws_ping_rx(struct ws_ping *p) {
    p->outstanding = false;
}

enum ws_ping_do ws_ping_due(const struct ws_ping *p, uint32_t now_ms) {
    if (p->outstanding) {
        /* No second ping before a frame came: only a late first send
         * (a full send queue) lets a slot pass while one is out. */
        return reached(now_ms, p->sent_ms + WS_PONG_TIMEOUT_MS) ? WS_PING_DEAD : WS_PING_NOTHING;
    }
    return reached(now_ms, p->next_ms) ? WS_PING_SEND : WS_PING_NOTHING;
}

void ws_ping_sent(struct ws_ping *p, uint32_t now_ms) {
    p->outstanding = true;
    p->sent_ms     = now_ms;
    do {
        p->next_ms += WS_PING_PERIOD_MS;
    } while (reached(now_ms, p->next_ms));
}
