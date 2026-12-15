#ifndef TXKIND_H
#define TXKIND_H

/* What the transmitter sent each minute, by kind, with its airtime (S2-2,
 * #69, docs/polite-access-plan.md "Stage S2"). Every attempt of the
 * coordinator that put at least one frame on the air counts once under its
 * kind, with the charge of all its frames (wake-up frames and the frame,
 * src/csl.h struct csl_report air_us); an attempt after the first counts
 * again under "retries" (so retries are inside the kinds, not added to
 * them). The Enhanced Beacons and our Enhanced ACKs are sent outside the
 * coordinator: the radio task passes their counts in. The airtime is the
 * charge as the driver makes it (src/airtime.h AIRTIME_FRAME_US), so the
 * minute's total matches what the hour's budget sees.
 *
 * Kinds, from the datagram id (src/link.c link_tx_kind()):
 *   srv req    the server's requests to a device (CoAP code 0.01-0.31)
 *   srv ans    the server's answers to a device (anything else: an empty
 *              ACK, a 2.xx)
 *   zone ans   the bridge's empty 2.04 to a zone push (#65)
 *   zone relay a zone datagram forwarded to another member (#65 step 3)
 *   extui      the bridge's z/extui requests and its empty ACKs to their
 *              CON answers (#65 step 2)
 *   d/pair     the network key to a joiner (#19)
 *   icmp       the bridge's Neighbor Advertisements and Echo Replies (#88)
 *   RA periodic, solicited (an RS came since the last), pair (a pairing
 *              window's two copies, each counted), unicast (to one member
 *              that solicited, on its anchor, #73)
 *
 * Hardware independent; radio task only. Tests: tests/host/test_txkind.c. */

#include <stdint.h>

enum txkind {
    TXK_SRV_REQ,
    TXK_SRV_ANS,
    TXK_ZONE_ANS,
    TXK_ZONE_RELAY,
    TXK_EXTUI,
    TXK_DPAIR,
    TXK_ICMP,
    TXK_RA_PERIODIC,
    TXK_RA_SOLICITED,
    TXK_RA_PAIR,
    TXK_RA_UNICAST,
    TXK_OTHER,
    TXK_COUNT
};

struct txkind_minute {
    uint16_t n[TXK_COUNT];
    uint32_t air_us[TXK_COUNT];
    uint16_t retry_n;
    uint32_t retry_air_us;
};

/* One attempt of the coordinator (attempt 1..). Nothing is counted for an
 * attempt that sent nothing (air_us 0). */
void txkind_add(struct txkind_minute *m, enum txkind k, unsigned attempt, uint32_t air_us);

/* Longest text of a line (without CRLF), as src/anchor_err.h. */
#define TXKIND_LINE_MAX 188u

/* The minute's two lines into l1 and l2 (TXKIND_LINE_MAX + 1 bytes each),
 * with the beacons and acks sent outside the coordinator. Counts and
 * milliseconds: "<count> <ms>". */
void txkind_lines(const struct txkind_minute *m,
                  uint32_t                    beacons,
                  uint32_t                    beacon_air_us,
                  uint32_t                    acks,
                  uint32_t                    ack_air_us,
                  char                       *l1,
                  char                       *l2);

#endif
