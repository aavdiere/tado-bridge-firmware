/* The devices of our network and the downlink check, both server modes.
 * See members.h. */
#include "members.h"

#include "server_mode.h"
#if SERVER_MODE_TADO
#include "cloud_guard.h"
#endif

#include <string.h>

static bool link_local(const uint8_t ipv6[16]) {
    static const uint8_t ll[8] = {0xFE, 0x80, 0, 0, 0, 0, 0, 0};
    return memcmp(ipv6, ll, sizeof ll) == 0;
}

void members_init(struct members *s) {
    memset(s, 0, sizeof *s);
}

static int find(const struct members *s, const uint8_t iid[8]) {
    for (unsigned i = 0; i < MEMBERS_MAX; i++) {
        if (s->used[i] && memcmp(s->iid[i], iid, 8) == 0) {
            return (int)i;
        }
    }
    return -1;
}

void members_heard(struct members *s, const uint8_t ipv6[16], uint32_t now_ms) {
    uint8_t left[8];
    (void)members_heard_left(s, ipv6, now_ms, left);
}

bool members_heard_left(struct members *s,
                        const uint8_t   ipv6[16],
                        uint32_t        now_ms,
                        uint8_t         left[8]) {
    bool gone = false;
    if (!link_local(ipv6)) {
        return false;
    }
    int i = find(s, ipv6 + 8);
    if (i < 0) {
        /* A free entry, else the one heard longest ago (ages, so that the
         * millisecond clock's wrap does not matter). */
        unsigned best = 0;
        uint32_t age  = 0;
        for (unsigned k = 0; k < MEMBERS_MAX; k++) {
            if (!s->used[k]) {
                best = k;
                break;
            }
            uint32_t a = now_ms - s->heard_ms[k];
            if (k == 0u || a > age) {
                best = k;
                age  = a;
            }
        }
        i = (int)best;
        if (s->used[best]) {
            gone = true;
            memcpy(left, s->iid[best], 8);
        }
        s->used[best] = true;
        memcpy(s->iid[best], ipv6 + 8, 8);
    }
    s->heard_ms[i] = now_ms;
    return gone;
}

bool members_has(const struct members *s, const uint8_t ipv6[16]) {
    return link_local(ipv6) && find(s, ipv6 + 8) >= 0;
}

enum members_down
members_downlink(const struct members *s, const uint8_t ipv6[16], const struct coap_msg *m) {
#if SERVER_MODE_TADO
    if (cloud_guard_fw_path(m)) {
        return MEMBERS_DOWN_FIRMWARE;
    }
#else
    (void)m;
#endif
    return members_has(s, ipv6) ? MEMBERS_DOWN_RELAY : MEMBERS_DOWN_NOT_OURS;
}
