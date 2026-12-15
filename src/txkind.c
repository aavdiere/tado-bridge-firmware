/* Transmissions by kind per minute (S2-2, #69): src/txkind.h. */
#include "txkind.h"

#include <stdio.h>

static void add16(uint16_t *c) {
    if (*c < UINT16_MAX) {
        (*c)++;
    }
}

static void add32(uint32_t *c, uint32_t v) {
    *c = v > UINT32_MAX - *c ? UINT32_MAX : *c + v;
}

void txkind_add(struct txkind_minute *m, enum txkind k, unsigned attempt, uint32_t air_us) {
    if (air_us == 0u) {
        return;
    }
    if ((unsigned)k >= TXK_COUNT) {
        k = TXK_OTHER;
    }
    add16(&m->n[k]);
    add32(&m->air_us[k], air_us);
    if (attempt > 1u) {
        add16(&m->retry_n);
        add32(&m->retry_air_us, air_us);
    }
}

/* Milliseconds, rounded. */
static unsigned long ms(uint32_t us) {
    return (unsigned long)(us / 1000u + (us % 1000u >= 500u));
}

void txkind_lines(const struct txkind_minute *m,
                  uint32_t                    beacons,
                  uint32_t                    beacon_air_us,
                  uint32_t                    acks,
                  uint32_t                    ack_air_us,
                  char                       *l1,
                  char                       *l2) {
    uint32_t total = 0;
    for (unsigned k = 0; k < TXK_COUNT; k++) {
        add32(&total, m->air_us[k]);
    }
    add32(&total, beacon_air_us);
    add32(&total, ack_air_us);
    snprintf(l1,
             TXKIND_LINE_MAX + 1u,
             "tx: 60 s by kind (count ms): srv req %u %lu, srv ans %u %lu, zone ans %u %lu, zone "
             "relay %u %lu, extui %u %lu, d/pair %u %lu, icmp %u %lu",
             (unsigned)m->n[TXK_SRV_REQ],
             ms(m->air_us[TXK_SRV_REQ]),
             (unsigned)m->n[TXK_SRV_ANS],
             ms(m->air_us[TXK_SRV_ANS]),
             (unsigned)m->n[TXK_ZONE_ANS],
             ms(m->air_us[TXK_ZONE_ANS]),
             (unsigned)m->n[TXK_ZONE_RELAY],
             ms(m->air_us[TXK_ZONE_RELAY]),
             (unsigned)m->n[TXK_EXTUI],
             ms(m->air_us[TXK_EXTUI]),
             (unsigned)m->n[TXK_DPAIR],
             ms(m->air_us[TXK_DPAIR]),
             (unsigned)m->n[TXK_ICMP],
             ms(m->air_us[TXK_ICMP]));
    snprintf(
        l2,
        TXKIND_LINE_MAX + 1u,
        "tx: 60 s by kind: RA per %u %lu, sol %u %lu, pair %u %lu, uni %u %lu, beacon %lu %lu, "
        "ack %lu %lu, other %u %lu; retries %u %lu; total %lu ms",
        (unsigned)m->n[TXK_RA_PERIODIC],
        ms(m->air_us[TXK_RA_PERIODIC]),
        (unsigned)m->n[TXK_RA_SOLICITED],
        ms(m->air_us[TXK_RA_SOLICITED]),
        (unsigned)m->n[TXK_RA_PAIR],
        ms(m->air_us[TXK_RA_PAIR]),
        (unsigned)m->n[TXK_RA_UNICAST],
        ms(m->air_us[TXK_RA_UNICAST]),
        (unsigned long)beacons,
        ms(beacon_air_us),
        (unsigned long)acks,
        ms(ack_air_us),
        (unsigned)m->n[TXK_OTHER],
        ms(m->air_us[TXK_OTHER]),
        (unsigned)m->retry_n,
        ms(m->retry_air_us),
        ms(total));
}
