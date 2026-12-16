/* Pairing (#19, #62): the window in which tado devices receive the
 * bridge's network key. Ported from freedo (Apache-2.0, see pair.c).
 * Hardware independent: no radio, no RTOS, no allocation; the link layer
 * (src/link.c) runs it in the radio task, and it is tested on the host
 * (tests/host/test_pair.c).
 *
 * The flow (docs/radio.md "Link security and pairing", freedo
 * docs/PROTOCOL.md:623-739):
 *   1. A joining device broadcasts Enhanced Beacon Requests under the
 *      pairing key, one every 8 s on each channel it scans.
 *   2. The bridge answers a joiner's request with an Enhanced Beacon,
 *      2.4-7.4 ms after the request ends, with no wake-up train
 *      (pair_check_request(), pair_build_beacon(); the timing is the radio
 *      task's, src/radio_pair.c).
 *   3. While an exchange goes on every Router Advertisement goes twice:
 *      under the network key with Frame Pending, then under the pairing
 *      key; a Router Solicitation of the joiner under the pairing key asks
 *      for such a pair (pair_take_ra_pair()). None goes when the window
 *      opens (#75; stock sends one then): if the joiner sends no
 *      solicitation, a pair goes before its d/pair (#88,
 *      pair_dpair_wants_ra()).
 *   4. d/pair goes to the joiner under the pairing key: CON POST, empty
 *      token, Content-Format 42, an 8-byte single-use option 2048, and one
 *      TLV, tag 0x12, length 16, the network key (pair_dpair_due()).
 *   5. The device answers 2.04 under the network key (pair_reply()). That
 *      exchange is over; the window stays open until its length
 *      (PAIR_WINDOW_MS at most) has passed, and any device, the same one
 *      again included, may pair in it.
 *
 * Who is answered (#62, owner decisions 2026-12-10, CLAUDE.md "Hard
 * rules", docs/any-device-plan.md "Stage 2"):
 *   - Any window (pair_open() with only NULL): any tado device (EUI-64
 *     ending c5 1b 00 on the wire), as stock does. One exchange at a time:
 *     the beacon that starts an exchange makes its destination the
 *     window's joiner (pair_beacon_sent()), and until that exchange ends
 *     (paired, failed, or PAIR_EXCHANGE_IDLE_MS without progress) another
 *     device's request is not answered (PAIR_REQ_BUSY, not decrypted); it
 *     asks again 8 s later. So any number of devices pair in one window,
 *     one after another.
 *   - A named window (only set: the channel-26 build, src/txgate.h rule 6):
 *     that one device only, as before #62; any other address is ignored
 *     before anything is decrypted (PAIR_REQ_NOT_TARGET).
 *   - A device that is neither listed nor has room in the device list
 *     (src/devlist.h, 64 devices) gets no beacon (PAIR_REQ_FULL; the
 *     caller says, pair_check_request()'s room).
 *   - Frames under the pairing key are tried only from the joiner of the
 *     window's current or last exchange (pair_is_joiner()); from any other
 *     address they are not decrypted.
 *
 * The exchange (pair_engaged()): from the first beacon sent to the joiner
 * (pair_beacon_sent()) or its first pairing-key frame, until its 2.04, a
 * failure (a d/pair answered with anything else, or the exchange's last
 * d/pair failed) or PAIR_EXCHANGE_IDLE_MS without progress. The pairing
 * LED is lit during an exchange and flashes otherwise while the window is
 * open (src/radio.c).
 *
 * Limits: the window is bounded in time (PAIR_WINDOW_MS at most), each
 * exchange in what it sends (PAIR_EX_BEACONS_MAX, PAIR_EX_RA_PAIRS_MAX,
 * PAIR_EX_DPAIR_MAX). Over a window, the driver's airtime budget (30 s per hour,
 * src/airtime.h) is the bound: until #62 the limits were per window (one
 * named device).
 *
 * The network key is held here only while the window is open and is wiped
 * when it closes, not when a device has paired. The channel (test channel
 * 16 only) is the transmit gate's business (src/txgate.h rule 5); every
 * frame of the window carries TXGATE_PAIRING. */
#ifndef PAIR_H
#define PAIR_H

#include "ccm.h"
#include "mac.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Owner decision 2026-12-10 (#62; replaces the 10 minutes of the owner
 * spec 2026-11-17): the window lasts 120 s, then closes by itself; a
 * pairing does not close it. It is also the longest window: a window the
 * server opens (#40, src/pair_remote.h; tanoclo, the tado app) lasts the
 * duration it asks for, at most this. freedo caps a bridge window at 10
 * minutes; the valve's own commissioning window lasts two (freedo
 * tado/pair_window.go:31-33), so the device has to be put into pairing
 * mode while the bridge's window is open. An exchange fits in it: a
 * typical one takes a few seconds (beacon, Router Solicitation, d/pair
 * PAIR_DPAIR_DELAY_MS later, 2.04); one with the PAIR_DPAIR_FALLBACK_MS
 * d/pair and all PAIR_EX_DPAIR_MAX transactions of about 7 s each about
 * 40 s; PAIR_EXCHANGE_IDLE_MS ends one without progress [I]. */
#define PAIR_WINDOW_MS 120000u

/* An exchange with the joiner ends after this long without progress (a
 * beacon sent to it, a pairing-key frame of it, a d/pair queued or in
 * flight). Longest expected gap [I]: d/pair 12 s after the beacon if the
 * joiner sends nothing else (PAIR_DPAIR_FALLBACK_MS), or 3 s after its
 * Router Solicitation; the d/pair transaction (3 attempts of a 1 s train,
 * CSL_RETRY_GAP_US 2 s apart, about 7 s) does not count, its time stands
 * still while it is in flight; the joiner's 2.04 follows a delivered
 * d/pair within a few seconds. */
#define PAIR_EXCHANGE_IDLE_MS 30000u

#define PAIR_REQUEST_LEN 27u /* freedo tado/beacon.go:16-30 */
#define PAIR_BEACON_LEN  32u

/* Per exchange (#62; per window before, when a window had one device). A
 * joiner repeats its request every 8 s on each channel it scans (freedo
 * docs/PROTOCOL.md:662-663), and a beacon it takes ends its scan: one
 * beacon is the rule, 4 cover a few lost ones, and a device that takes
 * none stops counting as progress after them, so the exchange ends idle
 * and the next device gets its turn. A typical pairing uses one beacon,
 * one advertisement pair and one d/pair [I]. Airtime (charged as the
 * driver does, docs/radio-runtime.md "Airtime"): a pair about 2.04 s (two
 * 1 s trains), a d/pair attempt without an anchor about 1.02 s; typical
 * pairing about 3.1 s, worst exchange 4 x 7 ms + 2 x 2.04 s + 3 x 3 x
 * 1.02 s = about 13.3 s, against the 30 s per hour budget. */
#define PAIR_EX_BEACONS_MAX  4u
#define PAIR_EX_RA_PAIRS_MAX 2u
#define PAIR_EX_DPAIR_MAX    3u
/* The d/pair datagrams of a window whose answers are still recognised:
 * the last this many (MID, destination, exchange). An answer comes within
 * seconds of its datagram, and a datagram takes at least a train, so 8 is
 * far more than the time between them allows to pass [I]. */
#define PAIR_DPAIR_LOG 8u

/* d/pair goes this long after the joiner's first pairing-key frame that
 * is not a Beacon Request (its Router Solicitation, 1.5-2.8 s after the
 * beacon, freedo docs/PROTOCOL.md:664-665), so that the advertisement pair
 * it asked for goes first, as on the commercial bridge; or this long after
 * the first beacon if nothing else comes [I]. */
#define PAIR_DPAIR_DELAY_MS    3000u
#define PAIR_DPAIR_FALLBACK_MS 12000u

#define PAIR_SESSION_LEN \
    8u /* option 2048, new for each request (freedo tado/build_resources.go:457-459) */
/* Random bytes pair_open() takes: the first MID (2), then a seed of 16
 * bytes from which each d/pair datagram's session value is derived: the
 * first 8 bytes of SHA-256("tado-bridge d/pair session" | seed | n u32 LE),
 * n the datagram's number in the window (#62: a window sends any number;
 * until then 3 random values were taken at the opening). */
#define PAIR_SEED_LEN 16u
#define PAIR_RAND_LEN (2u + PAIR_SEED_LEN)
/* The d/pair CoAP message with tag 0x12 (freedo tado/build_resources_test.go:196-203). */
#define PAIR_COAP_LEN 43u

/* Beacon answer timing, measured from the end of the request (the falling
 * GDO0 edge). The commercial beacon starts 2.4-7.4 ms after the request
 * ends (freedo docs/PROTOCOL.md:657-658), after a 3.968 ms listen (freedo
 * firmware/cc1101_bridge/cc1101_bridge.ino:228-230). The radio task calls
 * the driver at PAIR_BEACON_TX_AT_US; the driver needs about 0.15 ms to the
 * STX strobe and the chip 75 us from IDLE to TX (docs/datasheets/
 * cc110l.txt:2542), so the preamble starts about 3.9 ms after the request
 * ends [I]. A call later than PAIR_BEACON_TX_LATEST_US would start the
 * preamble after about 6.75 ms; it is not made, and the device asks again
 * 8 s later. */
#define PAIR_BEACON_TX_AT_US     3700u
#define PAIR_BEACON_TX_LATEST_US 6500u
/* The beacon goes only if the coordinator's next listen before transmit
 * starts at least this long after the decision to send (csl_quiet_for()),
 * so that the beacon never shortens that listen: from the decision about
 * 0.15 ms to STX, 75 us to the air, and 32 + 11 bytes at 160 us (7.0 ms
 * charged by the airtime budget), so the beacon is over within about
 * 7.3 ms, and the log line after it follows [I]. */
#define PAIR_BEACON_QUIET_US     15000u
#define PAIR_BEACON_START_MIN_US 2400u
#define PAIR_BEACON_START_MAX_US 7400u
/* Polite spectrum access builds only (src/radio_pair.c beacon_answer()):
 * the dense listen before the beacon samples the RSSI from this long after
 * the request's end, at most every PAIR_BEACON_SAMPLE_US plus a read, up to
 * PAIR_BEACON_TX_AT_US. Here so that the host test (tests/host/test_cca.c)
 * models the spin with the firmware's values. */
#define PAIR_BEACON_CCA_SETTLE_US 500u
#define PAIR_BEACON_SAMPLE_US     40u

/* "tado pairing key" (tanoclo/docs/rf_protocol.md:162-163, docs/pairing.md:79;
 * freedo tado/build_resources.go:20): public, shared by every tado device. */
extern const uint8_t pair_static_key[CCM_KEY_LEN];

/* Closed, nothing remembered. */
void pair_init(void);

/* Opens a window to hand over net_key, for window_ms (capped at
 * PAIR_WINDOW_MS; the pair button asks for PAIR_WINDOW_MS, the server's
 * remote trigger for its duration, #40): for any tado device if only is
 * NULL, else for the device whose wire EUI-64 is only (a channel-26
 * build's named device). rnd: PAIR_RAND_LEN random bytes. Replaces any
 * earlier window. False (and closed) if only is not a node address (tado
 * suffix c5 1b 00), window_ms is 0, or the key cannot be set. */
bool pair_open(const uint8_t *only,
               const uint8_t  net_key[CCM_KEY_LEN],
               const uint8_t  rnd[PAIR_RAND_LEN],
               uint32_t       now_ms,
               uint32_t       window_ms);

/* Closes the window: the pairing key schedule and the copy of the network
 * key are wiped. The joiner and the d/pair log are remembered
 * until the next pair_open(), so a late answer is still recognised. */
void pair_close(void);

/* The window is open; closes it once its length (pair_open()) has passed,
 * and ends an exchange that had no progress for PAIR_EXCHANGE_IDLE_MS. */
bool pair_active(uint32_t now_ms);

/* Milliseconds until the open window closes by itself; 0 if it is closed
 * (pair_active() runs first). */
uint32_t pair_left_ms(uint32_t now_ms);

/* The window is open and an exchange with a joiner is going on. */
bool pair_engaged(uint32_t now_ms);

/* The pairing key schedule: set only while the window is open. */
const struct ccm_key *pair_key(void);

/* The network key the open window hands out, for the joiner report's TLV
 * 06 (#59, src/pair_found.h). False, and out untouched, if the window is
 * closed (its copy is wiped then). The caller wipes out after use. */
bool pair_net_key(uint8_t out[CCM_KEY_LEN]);

/* The window is open and wire is the joiner of its current or last
 * exchange (a named window's device from the opening on): its frames are
 * tried under the pairing key. */
bool pair_is_joiner(const uint8_t wire[MAC_EUI_LEN]);

/* The joiner of the current or last exchange (or the named device) of the
 * current or last window: false if there was none. */
bool pair_joiner(uint8_t wire[MAC_EUI_LEN]);

/* --- Enhanced Beacon -------------------------------------------------------- */
enum pair_req {
    PAIR_REQ_OK,             /* answer it */
    PAIR_REQ_CLOSED,         /* no window */
    PAIR_REQ_MALFORMED,      /* not a 27-byte Beacon Request to ff ff / ff ff from a tado node */
    PAIR_REQ_NOT_TARGET,     /* named window, another device: ignored, not decrypted */
    PAIR_REQ_BUSY,           /* an exchange with another device goes on: not decrypted */
    PAIR_REQ_LIMIT,          /* PAIR_EX_BEACONS_MAX sent in this exchange */
    PAIR_REQ_MIC,            /* does not verify under the pairing key */
    PAIR_REQ_NOT_BEACON_REQ, /* verifies, but the MAC command is not 0x07 */
    PAIR_REQ_FULL,           /* a new device, and the device list is full */
    PAIR_REQ_COUNT,
};

/* A received Enhanced Beacon Request (without the radio's CRC):
 * 0b e8 seq | ff ff | ff ff | src(8) | 04 | sealed [counter(4) 07] | MIC.
 * room: the device list holds src or has room for it (devlist_room(),
 * src/devlist.h); without it the request is PAIR_REQ_FULL. */
enum pair_req pair_check_request(const uint8_t *req, size_t len, bool room, uint32_t now_ms);

/* The beacon to dst that answered its request is on the air. With no
 * exchange going on, an exchange with dst starts (dst is the window's
 * joiner from now on); during the exchange with dst it goes on (counted
 * against PAIR_EX_BEACONS_MAX). d/pair becomes due PAIR_DPAIR_FALLBACK_MS
 * later if the joiner sends nothing else first. A beacon that was not sent
 * starts nothing. True if this call started an exchange: the link layer
 * drops the joiner's CSL anchor (#42, src/link.c). */
bool pair_beacon_sent(const uint8_t dst[MAC_EUI_LEN], uint32_t now_ms);

/* The Enhanced Beacon that answers dst from own under the pairing key:
 * 18 ec seq | pan(2 LE) | dst(8) | own(8) | 04 | counter(4 LE) | FCS | MIC
 * (freedo tado/beacon.go:70-98, where the PAN is always cd ab). pan is the
 * network's (#43). Returns PAIR_BEACON_LEN, or 0 if the window is closed
 * or pan is not mac_pan_usable(). */
size_t pair_build_beacon(uint8_t       out[PAIR_BEACON_LEN],
                         uint16_t      pan,
                         uint8_t       seq,
                         const uint8_t dst[MAC_EUI_LEN],
                         const uint8_t own[MAC_EUI_LEN],
                         uint32_t      counter);

/* --- The joiner's other frames ---------------------------------------------- */
/* The joiner (pair_is_joiner()) sent a frame under the pairing key that is
 * not a Beacon Request (its Router Solicitation, or a Data frame): it has
 * taken our beacon. An exchange with it starts (or goes on); d/pair
 * becomes due PAIR_DPAIR_DELAY_MS later. True if this call started an
 * exchange, as pair_beacon_sent(). */
bool pair_note_joiner(uint32_t now_ms);

/* The next Router Advertisement should go as a pair: during an exchange
 * while it has one of its PAIR_EX_RA_PAIRS_MAX left (#75: not as the
 * window's first; until then one went a second after the opening).
 * Between exchanges the periodic advertisements go as outside a window,
 * so that a window spends no pairs while nobody joins. */
bool pair_ra_pair_wanted(uint32_t now_ms);

/* Counts one Router Advertisement pair of the exchange: false if
 * pair_ra_pair_wanted() is false. */
bool pair_take_ra_pair(uint32_t now_ms);
/* d/pair is due (pair_dpair_due() would build it) and this exchange has
 * sent neither an advertisement pair nor a d/pair: the joiner sent no
 * Router Solicitation under the pairing key, as the 2026-12-15 real device
 * that was not factory-reset (#88: it still had the stock bridge as its
 * router). The link layer sends the pair first (pair_take_ra_pair()), so
 * that the joiner learns our link-layer address from it and need not ask
 * with a Neighbor Solicitation to send its 2.04, then d/pair after the
 * pair has gone; or, if the pair cannot be queued, says so with
 * pair_dpair_skip_ra() and d/pair goes without it. */
bool pair_dpair_wants_ra(uint32_t now_ms);
void pair_dpair_skip_ra(void);

/* --- d/pair ------------------------------------------------------------------- */
/* The d/pair message: 40 02 mid | b1 'd' | 04 'pair' | 11 2a |
 * e8 06 e7 session(8) | ff 12 10 key(16) (freedo tado/build_resources.go:
 * 462-485). Returns PAIR_COAP_LEN, or 0 if cap is too small. */
size_t pair_build_coap(uint8_t      *out,
                       size_t        cap,
                       uint16_t      mid,
                       const uint8_t session[PAIR_SESSION_LEN],
                       const uint8_t key[CCM_KEY_LEN]);

/* When a d/pair datagram for the joiner (pair_joiner()) is due (only
 * during an exchange): builds it into coap (cap at least PAIR_COAP_LEN)
 * and returns its length; 0 otherwise. Only one is in flight at a time;
 * the caller reports how it ended with pair_dpair_done(). The caller wipes
 * coap after queuing it: it holds the network key. */
size_t pair_dpair_due(uint8_t *coap, size_t cap, uint32_t now_ms);

/* The d/pair datagram pair_dpair_due() built is queued for the joiner
 * (counted as sent, #62 review nit: not before the device list took the
 * joiner, src/link.c pair_downlink()). One that is not queued is reported
 * with pair_dpair_done(.., false) only, and counts as failed. */
void pair_dpair_sent(void);

/* The coordinator is done with the d/pair datagram to dst: its Enhanced
 * ACK came (delivered) or every attempt failed. Ignored unless a d/pair to
 * dst is in flight. Another datagram may follow on the joiner's next
 * pairing-key frame, up to PAIR_EX_DPAIR_MAX per exchange; when the last
 * of them failed, the exchange has failed. A datagram of an exchange that
 * is over by now only stops being in flight. */
void pair_dpair_done(const uint8_t dst[MAC_EUI_LEN], bool delivered);

/* A CoAP message from src under the network key: an answer to one of the
 * last PAIR_DPAIR_LOG d/pair datagrams of the current or last window if
 * it is an ACK with that datagram's MID from that datagram's destination. */
enum pair_reply {
    PAIR_REPLY_NONE,   /* not an answer to our d/pair: relay it as usual */
    PAIR_REPLY_PAIRED, /* 2.04: src paired; its exchange is over (the window is not) */
    PAIR_REPLY_OTHER,  /* another answer to our d/pair (not relayed): its exchange failed */
};
enum pair_reply pair_reply(const uint8_t src[MAC_EUI_LEN], const uint8_t *coap, size_t len);

/* --- Counters ----------------------------------------------------------------- */
struct pair_stats {
    uint32_t windows, paired; /* paired: exchanges that ended in a 2.04, all devices */
    /* Beacon Requests by verdict. PAIR_REQ_OK: accepted by the window; the
     * beacon may still not go (airtime, the counter, the moment), so the
     * minute log counts the requests answered from the link's beacons sent
     * (#67 L2). */
    uint32_t req[PAIR_REQ_COUNT];
    uint32_t joiner_frames, ra_pairs, dpair_sent, dpair_delivered, dpair_failed;
    /* Exchanges started, and those that ended failed or without progress
     * (one paired counts in paired). */
    uint32_t exchanges, ex_failed, ex_idle;
};
const struct pair_stats *pair_stats(void);

#endif
