/* Radio link layer (#17): what the bridge does with a received frame and
 * with a message from the server, above the radio driver and below the
 * session. Holds the network key, the CSL coordinator's configuration, the
 * relay state and the two static queues between the radio task and the net
 * task. Hardware independent (no radio, no RTOS calls); the radio task
 * calls it, and the net task uses only the functions marked so (the
 * queues and the key copy).
 *
 * Network key and frame counter come from outside: link_set_key() is the
 * interface for the network and counter records (#37) and for pairing
 * (#19). Until it is called nothing is decrypted, acknowledged or sent. */
#ifndef LINK_H
#define LINK_H

#include "csl.h"
#include "mac.h"
#include "pair.h"
#include "txkind.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* own: our wire EUI-64, or NULL if the bridge has no identity. */
void link_init(const uint8_t own[MAC_EUI_LEN]);

/* Radio task. Sets the network's PAN (#43: from its record; every wake-up
 * frame and the pairing beacon carry it; mac_pan_usable() or nothing is
 * set), the network key, the first frame counter to use and the first
 * counter not reserved in flash, and restarts the coordinator (queued
 * downlinks are dropped). The caller owns the counter reservation scheme
 * (docs/design.md "Counter log", src/network.c): link_counter() is the next
 * counter that would be used, and nothing is sent at or above the limit
 * until link_set_counter_limit() moves it up. */
void     link_set_key(uint16_t      pan,
                      const uint8_t key[CCM_KEY_LEN],
                      uint32_t      first_counter,
                      uint32_t      counter_limit);
void     link_set_counter_limit(uint32_t counter_limit);
void     link_clear_key(void);
uint32_t link_counter(void);

/* Identity and key are there: frames can be taken, acknowledged and sent. */
bool           link_ready(void);
const uint8_t *link_own(void); /* NULL without identity */

/* Radio task: the device with this interface identifier of fe80::/64 is
 * one of our network (the device list loaded at boot, #61,
 * src/devlist.h): a member of the radio task's set from now on, as after
 * an uplink (src/members.h). After link_init(). */
void link_member_add(const uint8_t iid[8], uint32_t now_ms);

/* Radio task: is there room to take one more uplink, whatever its size? An
 * uplink that cannot be stored must not be acknowledged, so that the device
 * sends it again (freedo cc1101_bridge.ino:1235-1248). */
bool link_uplink_room(void);

enum link_rx {
    LINK_RX_BAD_CRC,
    LINK_RX_ACK_TAKEN,     /* the Enhanced ACK our transaction waited for */
    LINK_RX_ACK_OTHER,     /* an Enhanced ACK that closes nothing of ours */
    LINK_RX_FORWARDED,     /* uplink queued for the server */
    LINK_RX_HELD,          /* fragment of an incomplete datagram */
    LINK_RX_DUPLICATE,     /* MAC retransmission */
    LINK_RX_NOT_RELAYED,   /* decrypted, but not for the server (zone plane, ICMPv6) */
    LINK_RX_DROPPED,       /* decrypted, queue full (the frame was not acknowledged) */
    LINK_RX_NOT_FOR_US,    /* unicast Data for another address */
    LINK_RX_NO_KEY,        /* Data or broadcast, and no key set */
    LINK_RX_MIC_FAIL,      /* wrong key or damaged */
    LINK_RX_BROADCAST,     /* a device's broadcast (Router Solicitation, ...) */
    LINK_RX_BEACON_REQ,    /* a joining device, not answered (no window, busy, full, ...) */
    LINK_RX_BEACON_ANSWER, /* a joiner the window takes: an Enhanced Beacon is ready */
    LINK_RX_PAIRING,       /* a frame of the window's joiner under the pairing key */
    LINK_RX_PAIRED,        /* a joiner's 2.04 to d/pair: paired (not relayed) */
    LINK_RX_EXTUI,         /* a device's answer to our z/extui request (#65, not relayed) */
    LINK_RX_OTHER,         /* wake-up frame, beacon, unknown */
    LINK_RX_COUNT,
};

/* A result for a frame of our own network: CRC good and either opened under
 * the network key (CCM* MIC good: Data to our address, broadcast) or the
 * Enhanced ACK that closed our own transaction (sequence number, both
 * addresses and its FCS checked, src/mac.c mac_ack_answers()). Not: frames
 * of other networks or under the pairing key, beacon requests, other
 * devices' ACKs, failed MICs (#11, src/freqoff.h). */
bool link_rx_from_network(enum link_rx r);

/* Radio task: one received frame without the radio's CRC bytes, the radio's
 * CRC result, the time its last bit arrived (csl_port_now() clock) and a
 * millisecond clock. */
enum link_rx
link_on_frame(const uint8_t *frame, size_t len, bool crc_ok, uint64_t end_us, uint32_t now_ms);

/* Radio task, every pass: takes the server's messages from the downlink
 * queue and schedules Router Advertisements. rnd: a random number. */
void link_poll(uint32_t now_ms, uint32_t rnd);

struct link_stats {
    uint32_t rx[LINK_RX_COUNT];
    uint32_t down_queued, down_refused, down_full;
    uint32_t ra_queued, rs_seen;
    uint32_t ra_pairs_queued, beacons_sent, beacons_dropped, dpair_queued;
    /* Advertisement pairs queued before a d/pair because the joiner sent
     * no Router Solicitation (#88). */
    uint32_t ra_before_dpair;
    /* Not queued: an advertisement was still queued (row 46). Beacons not
     * sent: the hour's airtime over AIRTIME_ADMIT_HIGH_US with it. */
    uint32_t ra_collapsed, beacons_airtime;
    uint32_t zone_acks_queued, zone_acks_dropped; /* answers to zone pushes (#65) */
    /* Zone relay between members (#65 step 3): hops queued, then delivered
     * (Enhanced ACK) or failed (final report); copies of a hop in flight
     * not queued again; dropped (no hop slot or job); refused (any other
     * reason not to forward: not a member, too large, bad checksum, ...). */
    uint32_t zone_fwd_queued, zone_fwd_delivered, zone_fwd_failed;
    uint32_t zone_fwd_collapsed, zone_fwd_dropped, zone_fwd_refused;
    uint32_t
        zone_fwd_airtime; /* not forwarded: airtime over AIRTIME_ADMIT_HIGH_US (#65 review L4) */
    /* Empty ACKs to a device's CON answer to our z/extui request (#65
     * review L2): queued, or not (no job free). */
    uint32_t extui_acks_queued, extui_acks_dropped;
    /* ICMPv6 for our own addresses (#88): Neighbor Solicitations (of them
     * not valid, RFC 4861 7.1.1) and Echo Requests seen from devices of our
     * network or the window's joiner; answers queued, copies not queued
     * again, not queued (no slot or job), and how they ended. */
    uint32_t ns_own, ns_invalid, echo_own, na_queued, echo_queued;
    uint32_t icmp_copy, icmp_full, icmp_delivered, icmp_failed;
    uint32_t notes_lost; /* log notes dropped, the ring full (link_note_next()) */
    /* Unicast Router Advertisements to a soliciting member (#73): queued,
     * delivered, failed (a broadcast followed), taken (no solicitation of
     * its device within 60 s), not taken (it solicited again: a broadcast
     * followed); a member's solicitation answered by broadcast instead:
     * another device solicited within 10 s or one was still queued, no
     * anchor. */
    uint32_t ra_uni_queued, ra_uni_delivered, ra_uni_failed, ra_uni_verified, ra_uni_again;
    uint32_t ra_uni_crowd, ra_uni_no_anchor;
    bool     ra_uni_off; /* unicast advertisements off until reboot (RA_UNI_OFF_AFTER) */
};
const struct link_stats *link_stats(void);

/* Radio task, after link_on_frame() returned LINK_RX_NOT_RELAYED: the
 * datagram described for its log line, with what was done about it (a
 * zone push to our own context-0 address answered with an empty 2.04,
 * src/zone.h, #65). NULL if the frame left no such datagram. */
struct zone_note;
const struct zone_note *link_zone_note(void);

/* Radio task: every report of the coordinator (csl_port_report()). */
void link_on_report(const struct csl_report *r);

/* S2-2 (#69, src/txkind.h): the kind of a datagram id of ours, and the
 * minute's transmissions by kind, taken and cleared. */
enum txkind link_tx_kind(uint16_t id);
void        link_tx_minute(struct txkind_minute *out);

/* Radio task: the next line of the z/extui exchanges' log (#65 step 2,
 * src/extui.h), the text after "extui: "; false if none waits. Called
 * after link_poll() and after a frame's log line, never before an ACK or
 * a beacon. */
bool link_extui_log(char *out, size_t cap);

/* Radio task: the next note of what the link did on its own for a device
 * (#88: an ICMPv6 answer queued, not queued, or how it ended; #73 the
 * unicast Router Advertisement), a whole log line without CRLF; false if
 * none waits. Called where link_extui_log() is. No address in it. */
#define LINK_NOTE_MAX 128u
bool link_note_next(char *out, size_t cap);

/* Port, src/radio.c (and the host tests): airtime charged in the last hour
 * (src/airtime.h), asked before a z/extui request is queued, before a
 * zone relay hop is (#65 review L4) and before a beacon is built. */
uint32_t link_port_airtime_used_us(void);

/* --- Pairing (#19, src/pair.h) ------------------------------------------------- */
/* Radio task. Opens a pairing window to hand net_key, which must be the
 * key in use (link_set_key()), to any tado device (only NULL; #62) or to
 * the device whose wire EUI-64 is only (a channel-26 build's named
 * device), for window_ms (pair_open(): 1 ms to PAIR_WINDOW_MS). The
 * window's first Router Advertisement pair is due a second later. False if
 * the link has no identity or key, only is ours or not a node address, or
 * frames of the last window are still queued (link_pair_frames_queued()).
 * rnd: PAIR_RAND_LEN random bytes. The caller wipes its copies of net_key
 * and rnd afterwards. */
bool link_pair_open(const uint8_t *only,
                    const uint8_t  net_key[CCM_KEY_LEN],
                    const uint8_t  rnd[PAIR_RAND_LEN],
                    uint32_t       now_ms,
                    uint32_t       window_ms);
void link_pair_close(void);
bool link_pair_active(uint32_t now_ms);
/* Milliseconds until the open window closes by itself; 0 if closed. */
uint32_t link_pair_left_ms(uint32_t now_ms);
/* The window is open and an exchange with a joiner is going on: from a
 * beacon sent to it until its 2.04, a failure or no progress for
 * PAIR_EXCHANGE_IDLE_MS (src/pair.h). */
bool link_pair_engaged(uint32_t now_ms);

/* Frames of a pairing window are still queued with the coordinator: an
 * advertisement copy or a d/pair of a window that has closed. A new window
 * waits until they are gone, so that it never sends one of them under its
 * own pairing key, nor takes their reports for its own. Once the window is
 * closed they go within seconds: those under the pairing key fail for
 * want of it at their next attempt. */
bool link_pair_frames_queued(void);

/* After LINK_RX_BEACON_ANSWER: the Enhanced Beacon to send and the 16
 * header bytes of the request it answers, for the transmit gate; NULL if
 * none is ready. The radio task sends it 2.4-7.4 ms after the request
 * ended (pair.h, PAIR_BEACON_TX_AT_US), or not at all, then calls
 * link_beacon_done(); a beacon sent starts or continues the exchange with
 * its destination (pair_beacon_sent()). An exchange that starts, on a
 * beacon sent or on the joiner's first frame under the pairing key, drops
 * the joiner's CSL anchor (#42, exchange_started() in src/link.c). */
const uint8_t *link_beacon(size_t *len, const uint8_t **answered);
void           link_beacon_done(bool sent, uint32_t now_ms);

/* --- Net task ---------------------------------------------------------------- */
/* A frame from the server for a device (the whole WebSocket message). False
 * if the queue is full; the server repeats its commands (docs/server-api.md
 * "Who does what"). Wake the radio task afterwards. */
bool link_downlink_put(const uint8_t *msg, size_t len);

/* The oldest uplink (28-byte header and CoAP), 0 if none; it stays queued
 * until link_uplink_pop(). */
size_t link_uplink_peek(uint8_t *out, size_t cap);
void   link_uplink_pop(void);

/* A copy of the network key in use (link_set_key(); cleared by
 * link_clear_key()), for the answer to GET d/rfkey (#59, owner decision
 * 2). False, and out zeroed, if no key is set (or, never expected, a
 * write kept cutting the read). The caller wipes out after use and never
 * logs it. */
bool link_net_key(uint8_t out[CCM_KEY_LEN]);

/* IPv4 gateway and DNS server of the bridge, network byte order, for the
 * Router Advertisement (freedo tado/broadcast.go:216-232). */
void link_set_router(uint32_t gateway, uint32_t dns);

#endif
