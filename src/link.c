/* Radio link layer (#17), and pairing (#19, src/pair.h). See link.h. */
#include "link.h"

#include "airtime.h"
#include "csl.h"
#include "devlist.h"
#include "extui.h"
#include "icmp6.h"
#include "lowpan.h"
#include "members.h"
#include "msgq.h"
#include "pair.h"
#include "pair_found.h"
#include "relay.h"
#include "txgate.h"
#include "txkind.h"
#include "zone.h"

#include "mbedtls/platform_util.h"

#include <stdio.h>
#include <string.h>

/* Queues between the radio task and the net task, in static RAM
 * (docs/design.md "RAM measured (#16, #17)"). Each holds three of the
 * largest messages (28 + 1232 bytes) or about 40 typical ones. */
#define QUEUE_BYTES 4096u
_Static_assert(QUEUE_BYTES > 3u * (RELAY_MSG_MAX + 2u), "three full-size messages");

static uint8_t     up_store[QUEUE_BYTES], down_store[QUEUE_BYTES];
static struct msgq up_q, down_q;

static struct relay   relay;
static struct ccm_key net_key;
static uint16_t       net_pan = MAC_PAN_NONE; /* with net_key: the network record's (#43) */
static uint8_t        own[MAC_EUI_LEN];
static bool           have_own;

/* A downlink that found the job pool full waits at the head of its queue,
 * but not for ever: a device that never answers must not hold up the
 * messages for the others behind it. */
#define DOWN_WAIT_MS 30000u
static bool     down_waiting;
static uint32_t down_wait_ms;

static struct link_stats stats;

/* A copy of the key in use for the net task, which answers GET d/rfkey
 * with it (#59, owner decision 2, link_net_key()). Written only here, by
 * the radio task, whenever the key is set or cleared; read under a
 * sequence count (odd while a write is under way), byte by byte with
 * atomic accesses. The radio task runs above the net task (src/app.c), so a
 * read can be cut by a write but never a write by a read: a reader that
 * sees the count change tries again, a few times at most. The link's AES
 * key schedule holds the same key in RAM anyway (its first round key). */
static uint32_t pub_seq;
static uint8_t  pub_key[CCM_KEY_LEN];
static bool     pub_set;

static void publish_key(const uint8_t *key) {
    uint32_t s = __atomic_load_n(&pub_seq, __ATOMIC_RELAXED);
    __atomic_store_n(&pub_seq, s + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    for (unsigned i = 0; i < CCM_KEY_LEN; i++) {
        __atomic_store_n(&pub_key[i], key ? key[i] : 0u, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&pub_set, key != NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&pub_seq, s + 2u, __ATOMIC_RELEASE);
}

bool link_net_key(uint8_t out[CCM_KEY_LEN]) {
    for (unsigned tries = 0; tries < 4u; tries++) {
        uint32_t s1  = __atomic_load_n(&pub_seq, __ATOMIC_ACQUIRE);
        bool     set = __atomic_load_n(&pub_set, __ATOMIC_RELAXED);
        for (unsigned i = 0; i < CCM_KEY_LEN; i++) {
            out[i] = __atomic_load_n(&pub_key[i], __ATOMIC_RELAXED);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n(&pub_seq, __ATOMIC_RELAXED);
        if (s1 == s2 && (s1 & 1u) == 0u) {
            if (set) {
                return true;
            }
            break;
        }
    }
    mbedtls_platform_zeroize(out, CCM_KEY_LEN);
    return false;
}

/* Scratch for one frame's plaintext and for one message from the server.
 * Radio task only; static because its stack is 2 KB. */
static uint8_t plain[MAC_FRAME_MAX];
static uint8_t down_msg[RELAY_MSG_MAX];

/* Router Advertisements: every 600-900 s (#74, C3 of
 * docs/polite-access-plan.md; stock and Contiki: 200-600 s, freedo
 * docs/PROTOCOL.md:1618-1620), and soon after a Router Solicitation. A
 * device stops reporting after about 20 minutes without one (:1620-1622):
 * 900 s leaves 300 s; a device that misses one solicits and gets one
 * (#73). The router lifetime stays 1800 s (src/lowpan.c). About 4 s of
 * airtime per hour less than at 200-600 s. Only while a device has been
 * heard in the last 30 minutes: with nobody listening the 1 s train is
 * wasted airtime [I]. */
#define RA_MIN_MS       600000u
#define RA_SPAN_MS      300000u
#define RA_SOLICITED_MS 1000u
#define RA_HOLDOFF_MS   10000u
#define RA_LISTENER_MS  1800000u
/* An advertisement outside pairing waits for airtime in the 24 s class
 * (src/airtime.h), behind the 27 s class of the downlinks; with the hour
 * held at 23-27 s it could wait until the devices stop reporting, about
 * 20 minutes without one (fw-reviewer M1 of 6c58bde, #67). So it is
 * admitted in the 27 s class (CSL_JOB_HIGH) when it answers a Router
 * Solicitation, or when RA_OVERDUE_MS have passed since the last one went
 * on the air (or none has since the link started); and one dropped for
 * airtime is queued again RA_SOLICITED_MS later, keeping its reason, so
 * the one after it can be admitted in the higher class once due. */
#define RA_OVERDUE_MS 960000u
/* Overdue only after the longest interval (#74): a periodic one on time
 * goes in the 24 s class; one held for airtime past RA_OVERDUE_MS is
 * dropped within CSL_AIRTIME_LIFETIME_US plus a look (104 s), queued again
 * RA_SOLICITED_MS later in the 27 s class, so it is queued in that class
 * by 960 + 105 s, under the 20 minutes after which the devices stop
 * reporting. */
_Static_assert(RA_OVERDUE_MS > RA_MIN_MS + RA_SPAN_MS, "overdue only past the longest interval");
_Static_assert(RA_OVERDUE_MS + CSL_AIRTIME_LIFETIME_US / 1000u + CSL_AIRTIME_RECHECK_US / 1000u
                       + 2u * RA_SOLICITED_MS
                   < 1200000u,
               "an overdue advertisement is queued in the 27 s class within 20 minutes");
static volatile uint32_t router_gw, router_dns; /* written by the net task */
static uint32_t          ra_due_ms, ra_last_ms, heard_ms, ra_went_ms;
static bool              ra_armed, ra_sent_once, heard, ra_went;
/* Unicast advertisements (#73, C2 of docs/polite-access-plan.md): a member
 * of our network that solicits, and whose anchor we hold, gets the
 * advertisement on a short train to it (RFC 4861 6.2.6) instead of the 1 s
 * broadcast train; a device without an anchor, one that is no member, a
 * solicitation from the unspecified address, a second device soliciting
 * within RA_UNI_CROWD_MS or while another's unicast one is queued or
 * watched get the broadcast, as before. Whether a tado
 * device takes a unicast advertisement is not known (stock always
 * broadcasts, freedo docs/PROTOCOL.md:1625-1637), so each one is checked:
 * delivered (its Enhanced ACK), then RA_UNI_VERIFY_MS without another
 * solicitation from that device counts as taken (VERIFIED in RTT); one
 * that comes sooner, or a failed one, gets the broadcast at once; after
 * RA_UNI_OFF_AFTER of those in a row without a taken one in between,
 * unicast advertisements stay off until the next boot. One at a time; the
 * slot also ends RA_UNI_PEND_MS after queueing, should no report come. */
#define RA_UNI_VERIFY_MS 60000u
#define RA_UNI_CROWD_MS  10000u
#define RA_UNI_OFF_AFTER 3u
#define RA_UNI_PEND_MS   ICMP_PEND_MS
static struct {
    bool     queued, watching;
    uint8_t  dst[MAC_EUI_LEN];
    uint16_t id;
    uint32_t queued_ms, delivered_ms;
    unsigned again_row;
} ra_uni;
/* The last device that solicited under the network key, and when. */
static uint8_t  rs_last_src[MAC_EUI_LEN];
static uint32_t rs_last_ms;
static bool     rs_last_set;
/* A pairing window's advertisement pair is queued: the exchange's d/pair
 * waits until it has gone (#88), so that the joiner has our link-layer
 * address before it answers d/pair. */
static bool dpair_waits_ra;

/* Datagram ids of the link's own frames, above the relay's (relay.h). The
 * link's answers, a zone push's empty 2.04 (#65) and the empty ACK to a
 * device's CON answer to our z/extui request (#65 review L2), take one of
 * their own each, in turn, so that a failed one takes no other queued with
 * it (csl_enqueue_data()). An id comes round again only after 110 more
 * answers, more than the job pool holds, so two of one device's queued
 * answers share an id only if the first waited while 110 others were
 * queued (#65 review nit 1: 14 ids until then, fewer than the pool). A
 * z/extui request (#65 step 2) takes its device's own id, two per slot of
 * src/extui.h. */
#define ID_RA           0xFFFFu
#define ID_DPAIR        0xFFFEu
#define ID_ANSWER_FIRST 0xFF90u
#define ID_ANSWER_LAST  0xFFFDu
#define ID_EXTUI_FIRST  EXTUI_ID_FIRST
#define ID_EXTUI_LAST   EXTUI_ID_LAST
/* Zone relay hops (#65 step 3): one id per slot of the hop table. */
#define ID_HOP_FIRST 0xFF80u
#define ID_HOP_LAST  (ID_HOP_FIRST + ZONE_HOPS - 1u)
_Static_assert(ID_DPAIR > RELAY_ID_LAST, "d/pair id not used by the relay");
_Static_assert(ID_ANSWER_FIRST > RELAY_ID_LAST && ID_ANSWER_LAST < ID_DPAIR,
               "answer ids are the link's");
_Static_assert(ID_ANSWER_LAST - ID_ANSWER_FIRST + 1u > CSL_JOB_POOL,
               "more answer ids than the job pool holds jobs");
_Static_assert(ID_EXTUI_FIRST > RELAY_ID_LAST && ID_EXTUI_LAST < ID_HOP_FIRST,
               "z/extui ids are the link's");
_Static_assert(ID_HOP_LAST < ID_ANSWER_FIRST, "relay hop ids are the link's");
_Static_assert(EXTUI_DEVICES == MEMBERS_MAX, "a z/extui slot for every member");

/* z/extui requests (#65 step 2, src/extui.h) leave this many jobs free for
 * the server's downlinks and the zone answers, and start only while the
 * hour's airtime is at most the coordinator's threshold for short trains
 * (AIRTIME_ADMIT_HIGH_US, 27 s, src/airtime.h). Half the budget (15 s)
 * until row 46 of docs/open-questions.md: the two-device bench uses about
 * 23.5 s per hour, so no request ever went and a moved device kept its
 * stale endpoints. The coordinator admits each of their frames on its own
 * (a read of a device without an anchor, a full 1 s train, only up to
 * AIRTIME_ADMIT_LOW_US); this gate only keeps an exchange from being
 * started when even a short train would wait. Two frames at most: the
 * write is 9 + 93 bytes, the read 9 + 27 (tests/host/test_extui.c). */
#define EXTUI_JOBS_SPARE  16u
#define EXTUI_FRAMES_MAX  2u
#define EXTUI_AIRTIME_MAX AIRTIME_ADMIT_HIGH_US
#define EXTUI_POLL_MS     100u
_Static_assert(EXTUI_JOBS_SPARE + EXTUI_FRAMES_MAX < CSL_JOB_POOL, "room for a z/extui request");
/* The zone relay (#65 step 3) starts a new hop only while the hour's
 * airtime is at most the same threshold, as the z/extui requests (#65
 * review L4; half the budget until row 46, for the same reason). */
#define ZONE_FWD_AIRTIME_MAX AIRTIME_ADMIT_HIGH_US
/* The millisecond clock of the last link_poll() or link_on_frame(), for the
 * coordinator's reports, which carry no time (link_on_report()). */
static uint32_t link_ms;
/* A pairing window was open since pairing jobs were last found gone. */
static bool pair_jobs_left;

/* The devices of our network, as the radio task knows them (#65): the same
 * evidence as the net task's set (src/members.h), fed here at the same
 * events: an uplink queued for the server, a joiner paired; and, since
 * #61, the device list loaded at boot (link_member_add()). A zone push is
 * answered only for a member. Each event also goes to the device list
 * (devlist_heard(), src/devlist.h), which keeps the devices over reboots.
 * Radio task only. */
static struct members members;

/* The last frame's datagram that was not relayed, for its log line
 * (link_zone_note()), and the next zone answer's datagram id. */
static struct zone_note zone_last;
static bool             zone_last_valid;
static uint16_t         answer_next_id = ID_ANSWER_FIRST;
/* Zone relay hops queued and not yet reported final (#65 step 3). */
static struct zone_hops hops;

/* Transmissions by kind this minute (S2-2, #69, src/txkind.h), from the
 * coordinator's reports. The kind of a datagram id: a server downlink's
 * from relay_req (bit id % 256 set: a request), which holds every id
 * queued since there are fewer jobs than 256 ids; an answer id's from
 * answer_kind (the kind it was queued as: a zone answer, an empty ACK to a
 * z/extui answer, an ICMPv6 answer); a Router Advertisement's from
 * ra_kind, the kind of the one set queued (no other is queued before it
 * has gone, router_advertisement()). ra_rs: a Router Solicitation came
 * since the last advertisement was queued. */
static struct txkind_minute tx_minute;
static uint8_t              relay_req[256u / 8u];
static uint8_t              answer_kind[ID_ANSWER_LAST - ID_ANSWER_FIRST + 1u];
/* --- Log notes (#88, #73), see link_note_next() --- */
/* What the link did on its own for a device (#88, #73), for the radio
 * task's log after the frame's line or after link_poll()
 * (link_note_next()): fixed records, formatted only when logged. A full
 * ring drops the newest and counts it. No address in the text. */
enum note_kind {
    NOTE_NA,         /* a: bit 0 our aaaa:: address, bit 1 under the pairing key */
    NOTE_ECHO,       /* a: as NOTE_NA */
    NOTE_ICMP_COPY,  /* a: the ICMPv6 type asked for */
    NOTE_ICMP_FULL,  /* a: as NOTE_ICMP_COPY */
    NOTE_ICMP_PEER,  /* a: as NOTE_ICMP_COPY */
    NOTE_NS_INVALID, /* - */
    NOTE_ICMP_DONE,  /* a: 1 delivered */
    NOTE_RA_FIRST,   /* the advertisement pair before the d/pair (#88) */
    NOTE_RA_UNI,     /* #73: a unicast advertisement queued as datagram id */
    NOTE_RA_UNI_END, /* a: 1 delivered (now watched), 0 failed (a broadcast follows) */
    NOTE_RA_UNI_OK,  /* no solicitation of its device within RA_UNI_VERIFY_MS */
    NOTE_RA_UNI_RE,  /* a: its device solicited again: a broadcast; a 2: unicast off */
    NOTE_KINDS,
};
struct link_note {
    uint8_t  kind, a;
    uint16_t id;
};
#define LINK_NOTES 8u
static struct link_note notes[LINK_NOTES];
static uint8_t          notes_head, notes_n;

/* ICMPv6 answers (#88) queued and not yet reported final, one per device
 * and type at most: a device that asks again while its answer waits (the
 * 2026-12-15 joiner sent its solicitation three times, 10 s apart) gets no
 * second copy, as freedo (tado/icmp.go answerICMPv6). ICMP_PEND bounds what
 * the devices can make us send at once. An entry also ends ICMP_PEND_MS
 * after it was queued, longer than a job can live (CSL_AIRTIME_LIFETIME_US
 * plus its look, 104 s, then CSL_ATTEMPTS trains CSL_RETRY_GAP_US apart),
 * so a report that never comes (a new key's csl_init() drops the queue
 * unreported) cannot hold a slot for ever. */
#define ICMP_PEND    4u
#define ICMP_PEND_MS 120000u
_Static_assert(ICMP_PEND_MS > CSL_AIRTIME_LIFETIME_US / 1000u + 11000u
                                  + CSL_ATTEMPTS * (CSL_RETRY_GAP_US / 1000u + 1100u),
               "an answer's slot outlives its job");
static struct {
    bool     used;
    uint8_t  type; /* the answer's */
    uint16_t id;
    uint32_t queued_ms;
    uint8_t  dst[MAC_EUI_LEN];
} icmp_pend[ICMP_PEND];

static uint8_t ra_kind = TXK_RA_PERIODIC;
static bool    ra_rs;
_Static_assert(CSL_JOB_POOL < 256u, "a server downlink's id bit is its own while it is queued");

static void bit_set(uint8_t *bits, unsigned i, bool on) {
    if (on) {
        bits[i / 8u] |= (uint8_t)(1u << (i % 8u));
    } else {
        bits[i / 8u] &= (uint8_t)~(1u << (i % 8u));
    }
}

static bool bit_get(const uint8_t *bits, unsigned i) {
    return (bits[i / 8u] >> (i % 8u)) & 1u;
}

/* The Enhanced Beacon prepared for the last Beacon Request answered (#19,
 * #62: any tado device's in a window), and that request's header. */
static uint8_t beacon[PAIR_BEACON_LEN], beacon_req[MAC_HDR_LEN];
static size_t  beacon_len;

void link_init(const uint8_t own_wire[MAC_EUI_LEN]) {
    msgq_init(&up_q, up_store, sizeof up_store);
    msgq_init(&down_q, down_store, sizeof down_store);
    have_own = own_wire != NULL;
    if (have_own) {
        memcpy(own, own_wire, MAC_EUI_LEN);
    }
    relay_init(&relay, own);
    members_init(&members);
    extui_init(own);
    zone_hops_init(&hops);
    zone_last_valid = false;
    pair_init();
    beacon_len = 0;
    tx_minute  = (struct txkind_minute){0};
    memset(answer_kind, TXK_ZONE_ANS, sizeof answer_kind);
    memset(icmp_pend, 0, sizeof icmp_pend);
    notes_n = 0;
    memset(&ra_uni, 0, sizeof ra_uni);
    rs_last_set = false;
    ra_kind     = TXK_RA_PERIODIC;
    ra_rs       = false;
    ra_went     = false;
    link_clear_key();
}

/* ipv6 is a member from now on; a member that left the full set for it
 * loses its z/extui state (#65 review nit 2), so the z/extui table never
 * holds more devices than the set. */
static void member_heard(const uint8_t ipv6[16], uint32_t now_ms) {
    uint8_t left[8];
    if (members_heard_left(&members, ipv6, now_ms, left)) {
        uint8_t wire[MAC_EUI_LEN];
        lowpan_wire_from_iid(left, wire);
        extui_forget(wire);
    }
}

void link_member_add(const uint8_t iid[8], uint32_t now_ms) {
    uint8_t ll[16] = {0xFE, 0x80};
    memcpy(ll + 8, iid, 8);
    member_heard(ll, now_ms);
}

static void csl_restart(uint32_t counter, uint32_t limit) {
    /* The pairing key's schedule is set only while a window is open; jobs
     * that need it fail as "no key" otherwise. */
    struct csl_config cfg = {
        .pan = net_pan, .key = {&net_key, pair_key()}, .counter = counter, .counter_limit = limit};
    memcpy(cfg.own, own, MAC_EUI_LEN);
    csl_init(&cfg);
}

void link_set_key(uint16_t      pan,
                  const uint8_t key[CCM_KEY_LEN],
                  uint32_t      first_counter,
                  uint32_t      counter_limit) {
    pair_close(); /* a window would hand out the key it was opened with */
    if (!mac_pan_usable(pan)) {
        link_clear_key();
        return;
    }
    net_pan = pan;
    ccm_set_key(&net_key, key);
    publish_key(key);
    csl_restart(first_counter, counter_limit);
    extui_init(own);       /* its queued requests went with the coordinator's queue */
    zone_hops_init(&hops); /* and the hops */
    memset(icmp_pend, 0, sizeof icmp_pend); /* and the ICMPv6 answers, unreported */
    ra_uni.queued   = false;                /* and a unicast advertisement */
    ra_uni.watching = false;
    ra_armed        = false;
    ra_went         = false; /* a new network has had none of ours */
}

void link_set_counter_limit(uint32_t counter_limit) {
    csl_set_counter_limit(counter_limit);
}

void link_clear_key(void) {
    pair_close(); /* a window hands out the key in use: no key, no window */
    ccm_clear_key(&net_key);
    publish_key(NULL);
    net_pan = MAC_PAN_NONE;
    csl_restart(0, 0);
    extui_init(own);
    zone_hops_init(&hops);
    memset(icmp_pend, 0, sizeof icmp_pend);
    ra_uni.queued   = false;
    ra_uni.watching = false;
    ra_armed        = false;
    ra_went         = false;
}

uint32_t link_counter(void) {
    return csl_counter();
}

bool link_ready(void) {
    return have_own && net_key.set;
}

const uint8_t *link_own(void) {
    return have_own ? own : NULL;
}

bool link_uplink_room(void) {
    return msgq_room(&up_q) >= RELAY_MSG_MAX;
}

const struct link_stats *link_stats(void) {
    return &stats;
}

/* --- Log notes ---------------------------------------------------------------- */

static void note(enum note_kind k, unsigned a, uint16_t id) {
    if (notes_n == LINK_NOTES) {
        stats.notes_lost++;
        return;
    }
    notes[(notes_head + notes_n) % LINK_NOTES] = (struct link_note){(uint8_t)k, (uint8_t)a, id};
    notes_n++;
}

static const char *icmp_name(unsigned type) {
    return type == ICMP6_NS ? "neighbor solicitation" : "echo request";
}

bool link_note_next(char *out, size_t cap) {
    if (notes_n == 0 || cap == 0) {
        return false;
    }
    struct link_note n = notes[notes_head];
    notes_head         = (uint8_t)((notes_head + 1u) % LINK_NOTES);
    notes_n--;
    const char *scope = (n.a & 1u) ? "aaaa::" : "fe80::";
    const char *key   = (n.a & 2u) ? ", pairing key" : "";
    switch ((enum note_kind)n.kind) {
        case NOTE_NA:
            snprintf(out,
                     cap,
                     "icmp: neighbor solicitation for our %s address%s: advertisement queued as "
                     "datagram %u",
                     scope,
                     key,
                     (unsigned)n.id);
            break;
        case NOTE_ECHO:
            snprintf(out,
                     cap,
                     "icmp: echo request to our %s address%s: reply queued as datagram %u",
                     scope,
                     key,
                     (unsigned)n.id);
            break;
        case NOTE_ICMP_COPY:
            snprintf(
                out, cap, "icmp: %s: an answer to it is still queued, not again", icmp_name(n.a));
            break;
        case NOTE_ICMP_FULL:
            snprintf(
                out, cap, "icmp: %s: NOT ANSWERED, no answer slot or job free", icmp_name(n.a));
            break;
        case NOTE_ICMP_PEER:
            snprintf(out, cap, "icmp: %s: not the named spare, no answer", icmp_name(n.a));
            break;
        case NOTE_NS_INVALID:
            snprintf(out,
                     cap,
                     "icmp: neighbor solicitation for our address not valid (hop limit, "
                     "destination or options): no answer");
            break;
        case NOTE_ICMP_DONE:
            snprintf(out,
                     cap,
                     "icmp: answer datagram %u %s",
                     (unsigned)n.id,
                     n.a ? "delivered" : "FAILED (no ack)");
            break;
        case NOTE_RA_FIRST:
            snprintf(out,
                     cap,
                     "pair: d/pair due, no Router Solicitation from the joiner: advertisement "
                     "pair queued first, d/pair after it");
            break;
        case NOTE_RA_UNI:
            snprintf(out,
                     cap,
                     "RA: a member with an anchor solicited: unicast advertisement queued as "
                     "datagram %u",
                     (unsigned)n.id);
            break;
        case NOTE_RA_UNI_END:
            snprintf(out,
                     cap,
                     n.a ? "RA: unicast %u delivered; watching its device for another solicitation "
                           "for 60 s"
                         : "RA: unicast %u FAILED (no ack): broadcast advertisement instead",
                     (unsigned)n.id);
            break;
        case NOTE_RA_UNI_OK:
            snprintf(out,
                     cap,
                     "RA: unicast %u VERIFIED: its device sent no solicitation within 60 s",
                     (unsigned)n.id);
            break;
        case NOTE_RA_UNI_RE:
            snprintf(out,
                     cap,
                     "RA: unicast %u NOT TAKEN: its device solicited again within 60 s; broadcast "
                     "instead%s",
                     (unsigned)n.id,
                     n.a == 2u ? "; unicast RA OFF until reboot" : "");
            break;
        default:
            snprintf(out, cap, "link: note %u", (unsigned)n.kind);
            break;
    }
    return true;
}

/* --- ICMPv6 answers (#88) ------------------------------------------------------ */
/* The answer id just queued is used: the next answer takes the next. */
static void answer_id_used(void) {
    answer_next_id = answer_next_id < ID_ANSWER_LAST ? (uint16_t)(answer_next_id + 1u)
                                                     : (uint16_t)ID_ANSWER_FIRST;
}

/* An ICMPv6 packet from src (to l2_dst, NULL for a broadcast) that opened
 * under key: a device of our network (the network key; it holds our key),
 * or the open window's joiner under the pairing key (src/pair.h,
 * pair_is_joiner(), checked by the caller). The CLAUDE.md rule (never
 * answer what is not addressed to us) holds: icmp6_answer() answers only a
 * solicitation for one of our own addresses, or an echo to one. The
 * answer is an ordinary downlink: queued with the coordinator, sent on the
 * device's next sample behind a wake-up train (a short one on an anchor,
 * admitted in the 27 s class then, src/csl.h), through the transmit gate.
 * Runs in frame_done(), after the frame's own Enhanced ACK: nothing here is
 * on that path. The window's joiner gets its answer in the 27 s class
 * (CSL_JOB_HIGH) during its exchange: its 2.04 to d/pair waits for it. */
static void icmp_in(const uint8_t  src[MAC_EUI_LEN],
                    const uint8_t *l2_dst,
                    const uint8_t *pkt,
                    size_t         len,
                    enum csl_key   key,
                    uint32_t       now_ms) {
    uint8_t         ans[LOWPAN_FRAME_MAX];
    enum icmp6_seen seen  = ICMP6_SEEN_NONE;
    uint8_t         type  = 0;
    size_t          n     = icmp6_answer(pkt, len, src, l2_dst, own, ans, sizeof ans, &seen, &type);
    unsigned        asked = seen == ICMP6_SEEN_NS_OWN ? ICMP6_NS : ICMP6_ECHO_REQ;
    switch (seen) {
        case ICMP6_SEEN_NS_OWN:
            stats.ns_own++;
            break;
        case ICMP6_SEEN_NS_INVALID:
            stats.ns_own++;
            stats.ns_invalid++;
            note(NOTE_NS_INVALID, 0, 0);
            return;
        case ICMP6_SEEN_ECHO_OWN:
            stats.echo_own++;
            break;
        default:
            return;
    }
    if (n == 0) {
        return; /* an echo across scopes, or too large for one frame */
    }
#if TXGATE_NET_ON_PROTECTED
    if (!txgate_unicast_allowed(src)) {
        note(NOTE_ICMP_PEER, asked, 0);
        return;
    }
#endif
    unsigned slot = ICMP_PEND;
    for (unsigned i = 0; i < ICMP_PEND; i++) {
        if (icmp_pend[i].used && (uint32_t)(now_ms - icmp_pend[i].queued_ms) >= ICMP_PEND_MS) {
            icmp_pend[i].used = false; /* its report never came */
        }
        if (icmp_pend[i].used && icmp_pend[i].type == type
            && memcmp(icmp_pend[i].dst, src, MAC_EUI_LEN) == 0) {
            stats.icmp_copy++;
            note(NOTE_ICMP_COPY, asked, 0);
            return;
        }
        if (!icmp_pend[i].used && slot == ICMP_PEND) {
            slot = i;
        }
    }
    unsigned flags = key == CSL_KEY_PAIRING ? CSL_JOB_PAIRING : 0u;
    if (pair_is_joiner(src) && pair_engaged(now_ms)) {
        flags |= CSL_JOB_HIGH;
    }
    uint16_t id = answer_next_id;
    if (slot == ICMP_PEND || !csl_enqueue_data(src, ans, n, id, flags, key)) {
        stats.icmp_full++;
        note(NOTE_ICMP_FULL, asked, 0);
        return;
    }
    icmp_pend[slot].used      = true;
    icmp_pend[slot].type      = type;
    icmp_pend[slot].id        = id;
    icmp_pend[slot].queued_ms = now_ms;
    memcpy(icmp_pend[slot].dst, src, MAC_EUI_LEN);
    answer_kind[id - ID_ANSWER_FIRST] = TXK_ICMP;
    answer_id_used();
    struct icmp6_in in;
    unsigned        a = key == CSL_KEY_PAIRING ? 2u : 0u;
    if (icmp6_parse(pkt, len, src, l2_dst, &in) && in.src_ctx0) {
        a |= 1u;
    }
    if (type == ICMP6_NA) {
        stats.na_queued++;
        note(NOTE_NA, a, id);
    } else {
        stats.echo_queued++;
        note(NOTE_ECHO, a, id);
    }
}

/* The coordinator's final report of datagram id to dst: an ICMPv6 answer's
 * slot is free again. */
static void icmp_done(uint16_t id, const uint8_t dst[MAC_EUI_LEN], bool delivered) {
    for (unsigned i = 0; i < ICMP_PEND; i++) {
        if (icmp_pend[i].used && icmp_pend[i].id == id
            && memcmp(icmp_pend[i].dst, dst, MAC_EUI_LEN) == 0) {
            icmp_pend[i].used = false;
            if (delivered) {
                stats.icmp_delivered++;
            } else {
                stats.icmp_failed++;
            }
            note(NOTE_ICMP_DONE, delivered, id);
        }
    }
}

/* --- Receive ---------------------------------------------------------------- */
/* An ICMPv6 Router Solicitation inside a compressed packet. */
static bool is_router_solicitation(const uint8_t *pkt, size_t len) {
    struct lowpan_iphc h;
    return lowpan_parse_iphc(pkt, len, &h) && !h.nh_compressed && h.next_header == LOWPAN_NH_ICMPV6
           && h.len < len && pkt[h.len] == 133u;
}

static void solicit(uint32_t now_ms) {
    stats.rs_seen++;
    ra_rs        = true;
    uint32_t due = now_ms + RA_SOLICITED_MS;
    if (ra_sent_once && (uint32_t)(now_ms - ra_last_ms) < RA_HOLDOFF_MS) {
        due = ra_last_ms + RA_HOLDOFF_MS;
    }
    if (!ra_armed || (int32_t)(due - ra_due_ms) < 0) {
        ra_due_ms = due;
        ra_armed  = true;
    }
}

/* A Router Solicitation (pkt, len bytes) of src under the network key, in
 * a broadcast (l2_dst NULL) or a Data frame to us (#73, above ra_uni).
 * Runs in frame_done(), after the frame's Enhanced ACK. */
static void member_solicits(const uint8_t  src[MAC_EUI_LEN],
                            const uint8_t *pkt,
                            size_t         len,
                            const uint8_t *l2_dst,
                            uint32_t       now_ms) {
    bool crowd = rs_last_set && memcmp(rs_last_src, src, MAC_EUI_LEN) != 0
                 && (uint32_t)(now_ms - rs_last_ms) < RA_UNI_CROWD_MS;
    memcpy(rs_last_src, src, MAC_EUI_LEN);
    rs_last_ms  = now_ms;
    rs_last_set = true;
    bool same   = memcmp(ra_uni.dst, src, MAC_EUI_LEN) == 0;
    if (ra_uni.queued && same) {
        stats.rs_seen++; /* its advertisement is on its way; a failed one brings the broadcast */
        return;
    }
    if (ra_uni.watching && same) {
        /* Solicited again within RA_UNI_VERIFY_MS of a delivered one: it
         * did not take it (or asked before it came). */
        ra_uni.watching = false;
        stats.ra_uni_again++;
        if (++ra_uni.again_row >= RA_UNI_OFF_AFTER) {
            stats.ra_uni_off = true;
        }
        note(NOTE_RA_UNI_RE, stats.ra_uni_off ? 2u : 1u, ra_uni.id);
        solicit(now_ms);
        return;
    }
    uint8_t ll[16];
    relay_ipv6_from_wire(src, ll);
    bool member = members_has(&members, ll), anchor = csl_anchor_known(src);
#if TXGATE_NET_ON_PROTECTED
    member = member && txgate_unicast_allowed(src);
#endif
    /* Another device's unicast still queued or watched: this one gets the
     * broadcast, so that the first one's check is not lost. */
    bool busy = ra_uni.queued || ra_uni.watching;
    if (stats.ra_uni_off || crowd || busy || !member || !anchor
        || !icmp6_rs_unicast_ok(pkt, len, src, l2_dst)) {
        if (!stats.ra_uni_off && member) {
            stats.ra_uni_crowd += crowd || busy;
            stats.ra_uni_no_anchor += !anchor;
        }
        solicit(now_ms);
        return;
    }
    uint8_t  ra[LOWPAN_RA_UNICAST_LEN];
    uint32_t gw = router_gw, dns = router_dns;
    uint16_t id = answer_next_id;
    if (lowpan_build_ra_to(ra, sizeof ra, own, src, (const uint8_t *)&gw, (const uint8_t *)&dns)
            != LOWPAN_RA_UNICAST_LEN
        || !csl_enqueue_data(src, ra, sizeof ra, id, CSL_JOB_HIGH, CSL_KEY_NETWORK)) {
        solicit(now_ms); /* no job free: the broadcast, as before */
        return;
    }
    stats.rs_seen++;
    stats.ra_uni_queued++;
    answer_kind[id - ID_ANSWER_FIRST] = TXK_RA_UNICAST;
    answer_id_used();
    ra_uni.queued    = true;
    ra_uni.watching  = false;
    ra_uni.id        = id;
    ra_uni.queued_ms = now_ms;
    memcpy(ra_uni.dst, src, MAC_EUI_LEN);
    note(NOTE_RA_UNI, 0, id);
}

/* The unicast advertisement's slot, from link_poll(): it ends if its
 * report never came, and a delivered one is VERIFIED once its device has
 * not solicited for RA_UNI_VERIFY_MS. */
static void ra_uni_poll(uint32_t now_ms) {
    if (ra_uni.queued && (uint32_t)(now_ms - ra_uni.queued_ms) >= RA_UNI_PEND_MS) {
        ra_uni.queued = false;
    }
    if (ra_uni.watching && (uint32_t)(now_ms - ra_uni.delivered_ms) >= RA_UNI_VERIFY_MS) {
        ra_uni.watching  = false;
        ra_uni.again_row = 0;
        stats.ra_uni_verified++;
        note(NOTE_RA_UNI_OK, 0, ra_uni.id);
    }
}

/* An exchange with a joiner has just started (#42): the window accepts it,
 * maybe again. A device that pairs again moves its CSL
 * sample grid (bench, 4 re-pairs: the anchor of its earlier membership was
 * 186-490 ms off, against a guard then of about 46 ms each side: 40 ms
 * plus 30 ppm of the anchor's age; 10 ms plus 30 ppm since S3-1,
 * src/csl_guard.h), and its
 * uplinks carry no phase; only an Enhanced ACK places a new anchor. So its
 * old anchor goes, and its first d/pair takes the full train, as for a new
 * device; the d/pair's Enhanced ACK places the new anchor. A device that
 * does not pair (no beacon sent to it, no frame of it under the pairing
 * key) starts no exchange and keeps its anchor. */
static void exchange_started(void) {
    uint8_t joiner[MAC_EUI_LEN];
    if (pair_joiner(joiner)) {
        csl_anchor_forget(joiner);
    }
}

/* A frame of the window's joiner under the pairing key (#19, #62): it has
 * taken our beacon. Its Router Solicitation asks for an advertisement
 * pair, while the exchange has one left; once they are used up it asks for
 * nothing: a lone advertisement under the network key is of no use to the
 * joiner and would only cost airtime. Nothing of it goes to the server.
 * Frames of any other device are not tried under the pairing key. */
static enum link_rx on_pairing(bool rs, uint32_t now_ms) {
    if (pair_note_joiner(now_ms)) {
        exchange_started();
    }
    if (rs && pair_ra_pair_wanted(now_ms)) {
        solicit(now_ms);
    }
    return LINK_RX_PAIRING;
}

/* A device's CON answer to our z/extui request (the separate response
 * after its empty ACK) gets our empty ACK (#65 review L2), else it sends
 * it again up to four times. To the device that sent it (a member: its
 * answer just counted as such), from the port it was sent to, to the port
 * it came from, under the network key through the coordinator, the
 * transmit gate and the airtime budget, like every downlink. Runs in
 * frame_done(), after this frame's own Enhanced ACK. A channel-26 build
 * sends no z/extui request, so it never gets here; it sends nothing
 * either. */
static void
extui_ack_send(const uint8_t src[MAC_EUI_LEN], const struct relay_uplink *up, uint16_t mid) {
#if TXGATE_NET_ON_PROTECTED
    (void)src;
    (void)up;
    (void)mid;
    stats.extui_acks_dropped++;
#else
    uint8_t ack[EXTUI_ACK_LEN];
    size_t  n = extui_build_ack(ack, sizeof ack, mid);
    if (n != 0
        && relay_send_ll(&relay, src, up->dport, up->port, ack, n, answer_next_id)
               == RELAY_DOWN_QUEUED) {
        answer_kind[answer_next_id - ID_ANSWER_FIRST] = TXK_EXTUI;
        answer_id_used();
        stats.extui_acks_queued++;
    } else {
        stats.extui_acks_dropped++;
    }
#endif
}

/* A context-0 datagram of a member for another member's own context-0
 * address (#65 step 3, src/zone.h "Relay"): forwarded to it over the air
 * as an ordinary downlink (network key, the coordinator's queue, its next
 * sample), once while a copy is in flight, and only while the hour's
 * airtime is at most ZONE_FWD_AIRTIME_MAX (#65 review L4). Runs where
 * zone_datagram() runs: after this frame's Enhanced ACK, nothing on its
 * path. */
static void zone_forward(const struct mac_data *d, const struct relay_uplink *up, bool src_member) {
    uint8_t target[MAC_EUI_LEN] = {0};
    bool    target_member       = false;
    if (zone_relay_target(&zone_last, target)) {
        uint8_t tll[16];
        relay_ipv6_from_wire(target, tll);
        target_member = members_has(&members, tll);
    }
    static uint8_t hop[LOWPAN_FRAME_MAX]; /* radio task only; off its stack */
    size_t         n = zone_relay_build(&zone_last,
                                        up->dgram,
                                        up->dgram_len,
                                        d->src,
                                        target,
                                        src_member,
                                        target_member,
                                        hop,
                                        sizeof hop);
    if (zone_last.verdict != ZONE_RELAY) {
        if (zone_last.verdict != ZONE_NOT_OWN) {
            stats.zone_fwd_refused++;
        }
        return;
    }
#if TXGATE_NET_ON_PROTECTED
    /* Channel-26 build: it keeps to its named spare and sends nothing new. */
    (void)n;
    zone_last.verdict = ZONE_RELAY_OFF;
    stats.zone_fwd_refused++;
#else
    unsigned slot = 0;
    switch (zone_hop_take(&hops, d->src, target, &zone_last, &slot)) {
        case ZONE_HOP_COPY:
            zone_last.verdict = ZONE_RELAY_DUP;
            stats.zone_fwd_collapsed++;
            return;
        case ZONE_HOP_FULL:
            zone_last.verdict = ZONE_RELAY_FULL;
            stats.zone_fwd_dropped++;
            return;
        case ZONE_HOP_NEW:
            break;
    }
    if (link_port_airtime_used_us() > ZONE_FWD_AIRTIME_MAX) {
        zone_hop_release(&hops, slot);
        zone_last.verdict = ZONE_RELAY_AIRTIME;
        stats.zone_fwd_airtime++;
        return;
    }
    uint16_t id = (uint16_t)(ID_HOP_FIRST + slot);
    if (!csl_enqueue_data(target, hop, n, id, 0, CSL_KEY_NETWORK)) {
        zone_hop_release(&hops, slot);
        zone_last.verdict = ZONE_RELAY_FULL;
        stats.zone_fwd_dropped++;
        return;
    }
    zone_last.verdict   = ZONE_RELAYED;
    zone_last.answer_id = id;
    stats.zone_fwd_queued++;
#endif
}

/* A datagram of a device that is not relayed (#65, src/zone.h): described
 * for the log line, and a zone push to our own context-0 address answered
 * with an empty 2.04. Runs in frame_done() (src/radio_rx.c), after the
 * Enhanced ACK of this frame went out from the CRC-OK interrupt: nothing
 * here is on that path or delays it. The answer is an ordinary downlink:
 * queued with the coordinator, which sends it on the device's next sample
 * behind a wake-up train, through the transmit gate like every frame. */
static void zone_datagram(const struct mac_data *d, const struct relay_uplink *up) {
    uint8_t ll[16];
    relay_ipv6_from_wire(d->src, ll);
    bool member = members_has(&members, ll);
    zone_inspect(up->dgram, up->dgram_len, d->src, own, member, &zone_last);
    zone_last_valid = true;
    if (zone_last.verdict == ZONE_NOT_OWN) {
        zone_forward(d, up, member);
        return;
    }
    if (zone_last.verdict != ZONE_ANSWER) {
        return;
    }
#if TXGATE_NET_ON_PROTECTED
    /* Channel-26 build: the named spare only, as relay_downlink(). */
    if (!txgate_unicast_allowed(d->src)) {
        zone_last.verdict = ZONE_NOT_PEER;
        return;
    }
#endif
    uint8_t pkt[ZONE_ACK_MAX];
    size_t  n = zone_build_ack(&zone_last, own, d->src, pkt, sizeof pkt);
    if (n == 0) {
        zone_last.verdict = ZONE_BUILD_FAILED;
        return;
    }
    uint16_t id = answer_next_id;
    if (!csl_enqueue_data(d->src, pkt, n, id, 0, CSL_KEY_NETWORK)) {
        zone_last.verdict = ZONE_QUEUE_FULL;
        stats.zone_acks_dropped++;
        return;
    }
    answer_kind[id - ID_ANSWER_FIRST] = TXK_ZONE_ANS;
    answer_id_used();
    zone_last.verdict   = ZONE_QUEUED;
    zone_last.answer_id = id;
    stats.zone_acks_queued++;
}

const struct zone_note *link_zone_note(void) {
    return zone_last_valid ? &zone_last : NULL;
}

static enum link_rx on_data(const uint8_t *frame, size_t len, uint32_t now_ms) {
    if (len < MAC_HDR_LEN || memcmp(frame + 3, own, MAC_EUI_LEN) != 0) {
        return LINK_RX_NOT_FOR_US;
    }
    if (!net_key.set) {
        return LINK_RX_NO_KEY;
    }
    struct mac_data d;
    if (mac_open_data(&net_key, frame, len, plain, sizeof plain, &d) != MAC_OPEN_OK) {
        uint8_t src[MAC_EUI_LEN];
        memcpy(src, frame + 11, 5);
        memcpy(src + 5, mac_eui_suffix, 3);
        if (pair_is_joiner(src)
            && mac_open_data(pair_key(), frame, len, plain, sizeof plain, &d) == MAC_OPEN_OK) {
            enum link_rx r = on_pairing(is_router_solicitation(d.dgram, d.dgram_len), now_ms);
            icmp_in(d.src, own, d.dgram, d.dgram_len, CSL_KEY_PAIRING, now_ms);
            return r;
        }
        return LINK_RX_MIC_FAIL;
    }
    heard    = true;
    heard_ms = now_ms;

    struct relay_uplink up;
    enum relay_up       ru = relay_uplink(&relay, &d, now_ms, &up);
    if (ru != RELAY_UP_FORWARD) {
        /* A member's frame of any kind: the first of this boot makes its
         * z/extui read due (#65 step 2). A device that is not a member
         * becomes one by its uplinks or its pairing, below. */
        uint8_t ll[16];
        relay_ipv6_from_wire(d.src, ll);
        if (members_has(&members, ll)) {
            extui_heard(d.src, false, now_ms);
        }
    }
    switch (ru) {
        case RELAY_UP_FORWARD: {
            /* A joiner's answer to d/pair is the window's, not the server's. */
            switch (pair_reply(d.src, up.coap, up.coap_len)) {
                case PAIR_REPLY_PAIRED: {
                    /* For the net task to report it to the server (#41): the
                     * address its uplinks carry, and the network key the
                     * window handed it, as stock reports it (#59). A full
                     * queue is counted there. */
                    uint8_t k[CCM_KEY_LEN];
                    bool    hk = pair_net_key(k);
                    (void)pair_found_post(up.ipv6, hk ? k : NULL);
                    mbedtls_platform_zeroize(k, sizeof k);
                    member_heard(up.ipv6, now_ms);
                    devlist_heard(up.ipv6, true); /* written at once (#61) */
                    extui_heard(d.src, true, now_ms);
                    return LINK_RX_PAIRED;
                }
                case PAIR_REPLY_OTHER:
                    zone_datagram(&d, &up);
                    return LINK_RX_NOT_RELAYED;
                case PAIR_REPLY_NONE:
                    break;
            }
            /* The answer to our own z/extui request (#65 step 2) is ours,
             * not the server's. Like an uplink, it is evidence of a member.
             * A CON answer gets our empty ACK (#65 review L2). */
            struct extui_ack xack;
            if (extui_answer(d.src, up.coap, up.coap_len, now_ms, &xack)) {
                member_heard(up.ipv6, now_ms);
                devlist_heard(up.ipv6, false);
                if (xack.due) {
                    extui_ack_send(d.src, &up, xack.mid);
                }
                return LINK_RX_EXTUI;
            }
            uint8_t hdr[RELAY_HDR_LEN];
            relay_frame_header(hdr, up.ipv6, up.port, up.coap_len);
            if (!msgq_put(&up_q, hdr, sizeof hdr, up.coap, up.coap_len)) {
                return LINK_RX_DROPPED;
            }
            /* Its ports, for the server's answer (#65 review L3: only a
             * datagram the server got). */
            relay_uplink_relayed(&up);
            member_heard(up.ipv6, now_ms);
            devlist_heard(up.ipv6, false); /* written within DEVLIST_GAP_MS (#61) */
            extui_heard(d.src, false, now_ms);
            return LINK_RX_FORWARDED;
        }
        case RELAY_UP_HELD:
            return LINK_RX_HELD;
        case RELAY_UP_DUPLICATE:
            return LINK_RX_DUPLICATE;
        case RELAY_UP_NOT_UDP:
            if (is_router_solicitation(up.dgram, up.dgram_len)) {
                member_solicits(d.src, up.dgram, up.dgram_len, own, now_ms);
            }
            icmp_in(d.src, own, up.dgram, up.dgram_len, CSL_KEY_NETWORK, now_ms);
            zone_datagram(&d, &up);
            return LINK_RX_NOT_RELAYED;
        case RELAY_UP_NOT_OURS:
            zone_datagram(&d, &up);
            return LINK_RX_NOT_RELAYED;
        default:
            return LINK_RX_NOT_RELAYED;
    }
}

static enum link_rx on_broadcast(const uint8_t *frame, size_t len, uint32_t now_ms) {
    if (!net_key.set) {
        return LINK_RX_NO_KEY;
    }
    size_t n = 0;
    if (mac_open(&net_key, frame, len, plain, sizeof plain, &n) != MAC_OPEN_OK || n < 2u) {
        /* 49 e8 seq | ff ff | src(8) | ...: the source is in the clear. */
        if (len >= MAC_HDR_LEN && pair_is_joiner(frame + 5)
            && mac_open(pair_key(), frame, len, plain, sizeof plain, &n) == MAC_OPEN_OK
            && n >= 2u) {
            enum link_rx r = on_pairing(is_router_solicitation(plain + 2, n - 2u), now_ms);
            icmp_in(frame + 5, NULL, plain + 2, n - 2u, CSL_KEY_PAIRING, now_ms);
            return r;
        }
        return LINK_RX_MIC_FAIL;
    }
    heard    = true;
    heard_ms = now_ms;
    if (is_router_solicitation(plain + 2, n - 2u)) {
        member_solicits(frame + 5, plain + 2, n - 2u, NULL, now_ms); /* src in the clear */
    }
    if (len >= MAC_HDR_LEN) {
        icmp_in(frame + 5, NULL, plain + 2, n - 2u, CSL_KEY_NETWORK, now_ms); /* src in the clear */
    }
    return LINK_RX_BROADCAST;
}

/* A Beacon Request: answered only inside a pairing window, for a device
 * the window takes now (src/pair.h: any tado device, one exchange at a
 * time; a channel-26 build's named device only) that the device list holds
 * or has room for (#62: a 65th device gets no beacon, so it never takes
 * the network key; devlist_room(), src/devlist.h), with the bridge's next
 * seq and frame counter (freedo docs/PROTOCOL.md:651-656). The beacon is
 * built here, before the radio task's wait, so nothing but the
 * transmission itself is left for the deadline; the room check is a scan
 * of at most 64 entries of 8 bytes [I]. No beacon once the hour's airtime
 * with it would pass AIRTIME_ADMIT_HIGH_US, the pairing threshold (row 46):
 * an exchange it starts would only wait for its advertisement pair and
 * d/pair. The check reads the limiter (src/airtime.c: advances at most 61
 * one-minute buckets, a few microseconds) before the spin to
 * PAIR_BEACON_TX_AT_US, so the beacon's moment does not move. */
static enum link_rx on_beacon_request(const uint8_t *frame, size_t len, uint32_t now_ms) {
    beacon_len   = 0;
    uint8_t  seq = 0;
    uint32_t ctr = 0;
    uint8_t  ip[16];
    bool     room = true;
    if (len >= MAC_HDR_LEN) {
        relay_ipv6_from_wire(frame + 7, ip);
        room = devlist_room(ip);
    }
    if (!net_key.set || pair_check_request(frame, len, room, now_ms) != PAIR_REQ_OK) {
        return LINK_RX_BEACON_REQ;
    }
    if (link_port_airtime_used_us() + AIRTIME_FRAME_US(PAIR_BEACON_LEN) > AIRTIME_ADMIT_HIGH_US) {
        stats.beacons_airtime++;
        return LINK_RX_BEACON_REQ;
    }
    if (!csl_take_seq_counter(&seq, &ctr)) {
        return LINK_RX_BEACON_REQ;
    }
    beacon_len = pair_build_beacon(beacon, net_pan, seq, frame + 7, own, ctr);
    if (beacon_len == 0) {
        return LINK_RX_BEACON_REQ;
    }
    memcpy(beacon_req, frame, MAC_HDR_LEN);
    return LINK_RX_BEACON_ANSWER;
}

const uint8_t *link_beacon(size_t *len, const uint8_t **answered) {
    *len      = beacon_len;
    *answered = beacon_req;
    return beacon_len ? beacon : NULL;
}

void link_beacon_done(bool sent, uint32_t now_ms) {
    if (beacon_len) {
        if (sent) {
            stats.beacons_sent++;
            if (pair_beacon_sent(beacon + 5, now_ms)) { /* its destination */
                exchange_started();
            }
        } else {
            stats.beacons_dropped++;
        }
    }
    beacon_len = 0;
}

bool link_rx_from_network(enum link_rx r) {
    switch (r) {
        case LINK_RX_ACK_TAKEN: /* closes our transaction: mac_ack_answers() */
        case LINK_RX_FORWARDED: /* the rest: mac_open_data() or mac_open() OK */
        case LINK_RX_HELD:      /* under the network key */
        case LINK_RX_DUPLICATE:
        case LINK_RX_NOT_RELAYED:
        case LINK_RX_DROPPED:
        case LINK_RX_PAIRED:
        case LINK_RX_EXTUI:
        case LINK_RX_BROADCAST:
            return true;
        default:
            return false;
    }
}

enum link_rx
link_on_frame(const uint8_t *frame, size_t len, bool crc_ok, uint64_t end_us, uint32_t now_ms) {
    enum link_rx r  = LINK_RX_OTHER;
    zone_last_valid = false;
    link_ms         = now_ms;
    /* The coordinator sees every frame while it waits for an Enhanced ACK:
     * a bad CRC there may be the ACK, damaged. */
    bool taken = csl_on_frame(frame, len, crc_ok, end_us);
    if (!crc_ok) {
        r = LINK_RX_BAD_CRC;
    } else if (taken) {
        r = LINK_RX_ACK_TAKEN;
    } else if (have_own) {
        switch (mac_classify(frame, len)) {
            case MAC_DATA:
            case MAC_DATA_PENDING:
                r = on_data(frame, len, now_ms);
                break;
            case MAC_BROADCAST:
                r = on_broadcast(frame, len, now_ms);
                break;
            case MAC_ENH_ACK:
                r = LINK_RX_ACK_OTHER;
                break;
            case MAC_BEACON_REQUEST:
                r = on_beacon_request(frame, len, now_ms);
                break;
            default:
                break;
        }
    }
    stats.rx[r]++;
    return r;
}

/* --- Downlink and Router Advertisements --------------------------------------- */
void link_set_router(uint32_t gateway, uint32_t dns) {
    router_gw  = gateway;
    router_dns = dns;
}

/* An advertisement is queued (counted, its kind for the reports). */
static void ra_queued(uint32_t now_ms, enum txkind kind) {
    stats.ra_queued++;
    ra_kind      = (uint8_t)kind;
    ra_rs        = false;
    ra_last_ms   = now_ms;
    ra_sent_once = true;
}

/* A pairing window's advertisement pair (#19): the copy under the network
 * key with Frame Pending, then the same under the pairing key, so that the
 * joiner can read one (freedo docs/PROTOCOL.md:667-672); both or neither.
 * An advertisement outside pairing still waiting (for airtime) does not
 * hold the pair back: the pair's first copy, under the network key,
 * serves the members as well (#67, review of 6c58bde); one already on the
 * air finishes, and the pair waits for it. False if it was not queued. */
static bool ra_pair_queue(uint32_t now_ms) {
    if (csl_broadcasts_queued() != 0) {
        (void)csl_drop_plain_broadcasts();
    }
    if (csl_broadcasts_queued() != 0 || !csl_room_for_broadcasts(2)) {
        return false; /* the one before is still queued */
    }
    uint8_t  pkt[LOWPAN_RA_LEN];
    uint32_t gw = router_gw, dns = router_dns;
    /* The pool has room for both, so neither enqueue fails. */
    bool ok = lowpan_build_ra(pkt, sizeof pkt, own, (const uint8_t *)&gw, (const uint8_t *)&dns)
                  == LOWPAN_RA_LEN
              && pair_take_ra_pair(now_ms)
              && csl_enqueue_broadcast(
                  pkt, sizeof pkt, ID_RA, CSL_JOB_PAIRING | CSL_JOB_PENDING, CSL_KEY_NETWORK)
              && csl_enqueue_broadcast(pkt, sizeof pkt, ID_RA, CSL_JOB_PAIRING, CSL_KEY_PAIRING);
    if (!ok) {
        return false;
    }
    stats.ra_pairs_queued++;
    ra_queued(now_ms, TXK_RA_PAIR);
    dpair_waits_ra = true;
    return true;
}

static void router_advertisement(uint32_t now_ms, uint32_t rnd) {
    if (!ra_armed) {
        /* First one soon after the key is set, then every 600-900 s. */
        ra_due_ms = now_ms + RA_SOLICITED_MS;
        ra_armed  = true;
    }
    if ((int32_t)(now_ms - ra_due_ms) < 0) {
        return;
    }
    ra_due_ms = now_ms + RA_MIN_MS + rnd % RA_SPAN_MS;
    /* In a pairing window, every advertisement during an exchange (while
     * it has a pair left) goes as a pair, or waits until one fits: never as
     * a lone copy that the joiner cannot read, so an exchange sends at most
     * PAIR_EX_RA_PAIRS_MAX pairs and nothing else in their place. Between
     * exchanges, and when the window opens (#75), the periodic ones go as
     * outside a window (pair_ra_pair_wanted()). */
    bool pairing = pair_ra_pair_wanted(now_ms);
    if (!pairing && (!heard || (uint32_t)(now_ms - heard_ms) > RA_LISTENER_MS)) {
        return; /* nobody to hear it; a pair is for the joiner */
    }
    if (pairing) {
        if (!ra_pair_queue(now_ms)) {
            ra_due_ms = now_ms + RA_SOLICITED_MS; /* try again */
        }
        return;
    }
    if (csl_broadcasts_queued() != 0) {
        /* An advertisement still queued (it may wait minutes for airtime,
         * src/csl.h "Airtime admission") serves this one too: not a second
         * one behind it (row 46). */
        stats.ra_collapsed++;
        return;
    }
    uint8_t  pkt[LOWPAN_RA_LEN];
    uint32_t gw = router_gw, dns = router_dns;
    bool     high = ra_rs || !ra_went || (uint32_t)(now_ms - ra_went_ms) >= RA_OVERDUE_MS;
    if (lowpan_build_ra(pkt, sizeof pkt, own, (const uint8_t *)&gw, (const uint8_t *)&dns)
            == LOWPAN_RA_LEN
        && csl_enqueue_broadcast(
            pkt, sizeof pkt, ID_RA, high ? CSL_JOB_HIGH : 0u, CSL_KEY_NETWORK)) {
        ra_queued(now_ms, ra_rs ? TXK_RA_SOLICITED : TXK_RA_PERIODIC);
    } else {
        ra_due_ms = now_ms + RA_SOLICITED_MS; /* the one before is still queued: try again */
    }
}

/* d/pair, when the window says it is due: a link-local UDP datagram from
 * port 5683 to 5683 (freedo tado/build_resources.go:476-478) under the
 * pairing key to the exchange's joiner, ahead of nothing (the joiner has
 * no other downlinks yet), after the exchange's advertisement pair has
 * gone (#88; the one its Router Solicitation asked for, or one sent first
 * here when it sent none). */
static void pair_downlink(uint32_t now_ms, uint32_t rnd) {
    uint8_t target[MAC_EUI_LEN];
    if (dpair_waits_ra || csl_free_jobs() == 0 || !pair_joiner(target)) {
        return; /* the exchange's advertisement pair goes first (#88) */
    }
    if (pair_dpair_wants_ra(now_ms)) {
        /* The joiner sent no Router Solicitation (#88, the 2026-12-15 real
         * device): the pair first, so that it learns our link-layer
         * address; d/pair on a later pass, once the pair has gone. One that
         * cannot be queued now does not hold d/pair back. */
        if (ra_pair_queue(now_ms)) {
            /* It serves a solicitation that was due too: the next is the
             * periodic one, not a second pair in this exchange. */
            ra_due_ms = now_ms + RA_MIN_MS + rnd % RA_SPAN_MS;
            stats.ra_before_dpair++;
            note(NOTE_RA_FIRST, 0, 0);
        } else {
            pair_dpair_skip_ra();
        }
        return;
    }
    uint8_t coap[PAIR_COAP_LEN];
    size_t  n = pair_dpair_due(coap, sizeof coap, now_ms);
    if (n == 0) {
        return;
    }
    /* The device list holds every device handed the key, before it gets
     * it (#62 review L3, devlist_take()); if it has filled since the
     * joiner's beacon, the d/pair is not sent: a failed one. */
    uint8_t ip[16];
    relay_ipv6_from_wire(target, ip);
    uint8_t dg[LOWPAN_FRAME_MAX];
    size_t  dl = devlist_take(ip)
                     ? lowpan_build_udp_ll(
                           dg, sizeof dg, own, target, RELAY_PORT_COAP, RELAY_PORT_COAP, coap, n)
                     : 0u;
    bool    ok =
        dl != 0 && csl_enqueue_data(target, dg, dl, ID_DPAIR, CSL_JOB_PAIRING, CSL_KEY_PAIRING);
    mbedtls_platform_zeroize(coap, sizeof coap); /* both hold the network key */
    mbedtls_platform_zeroize(dg, sizeof dg);
    if (ok) {
        stats.dpair_queued++;
        pair_dpair_sent();
    } else {
        pair_dpair_done(target, false); /* failed, never counted as sent */
    }
}

/* The next z/extui request (#65 step 2, src/extui.h), at most every
 * EXTUI_POLL_MS: only to a member, outside a pairing exchange, with jobs to
 * spare and airtime well within the budget. Not in a channel-26 build:
 * that build keeps to its named spare and sends nothing new (src/txgate.h
 * rule 6). */
static void extui_poll(uint32_t now_ms, uint32_t rnd) {
#if TXGATE_NET_ON_PROTECTED
    (void)now_ms;
    (void)rnd;
#else
    static uint32_t extui_polled_ms;
    static bool     extui_polled;
    if (extui_polled && (uint32_t)(now_ms - extui_polled_ms) < EXTUI_POLL_MS) {
        return;
    }
    extui_polled    = true;
    extui_polled_ms = now_ms;
    bool may = !pair_engaged(now_ms) && csl_free_jobs() >= EXTUI_JOBS_SPARE + EXTUI_FRAMES_MAX;
    static struct extui_req req; /* radio task only; off its stack */
    if (!extui_due(now_ms, rnd, may && link_port_airtime_used_us() <= EXTUI_AIRTIME_MAX, &req)) {
        return;
    }
    uint8_t ll[16];
    relay_ipv6_from_wire(req.dst, ll);
    if (!members_has(&members, ll)) {
        extui_queued(&req, EXTUI_Q_NOT_MEMBER, now_ms);
        return;
    }
    enum relay_down rc = relay_send_ll(&relay,
                                       req.dst,
                                       RELAY_PORT_BRIDGE,
                                       RELAY_PORT_COAP,
                                       req.coap,
                                       req.len,
                                       EXTUI_ID(req.slot, req.write));
    extui_queued(&req, rc == RELAY_DOWN_QUEUED ? EXTUI_Q_OK : EXTUI_Q_FAILED, now_ms);
#endif
}

bool link_extui_log(char *out, size_t cap) {
    return extui_log_next(out, cap);
}

/* A server downlink that is a CoAP request (code 0.01-0.31), as
 * relay_downlink() tells them apart. */
static bool server_request(const uint8_t *msg, size_t len) {
    struct relay_frame f;
    if (!relay_frame_parse(msg, len, &f) || f.coap_len < 2u) {
        return false;
    }
    uint8_t code = f.coap[1];
    return (code >> 5) == 0 && code != 0;
}

void link_poll(uint32_t now_ms, uint32_t rnd) {
    link_ms = now_ms;
    size_t n;
    while ((n = msgq_peek(&down_q, down_msg, sizeof down_msg)) != 0) {
        if (!link_ready()) {
            stats.down_refused++;
        } else {
            uint16_t id = relay.next_id; /* the id relay_downlink() takes if it queues */
            switch (relay_downlink(&relay, down_msg, n)) {
                case RELAY_DOWN_QUEUED:
                    stats.down_queued++;
                    bit_set(relay_req, id % 256u, server_request(down_msg, n));
                    break;
                case RELAY_DOWN_QUEUE_FULL:
                    /* Keep it for a later pass, when jobs have finished. Its
                     * turn comes before any later message, so the order of
                     * the server's messages holds. */
                    if (!down_waiting) {
                        down_waiting = true;
                        down_wait_ms = now_ms;
                    }
                    if ((uint32_t)(now_ms - down_wait_ms) < DOWN_WAIT_MS) {
                        goto advertise;
                    }
                    stats.down_full++;
                    break;
                default:
                    stats.down_refused++;
                    break;
            }
        }
        down_waiting = false;
        msgq_pop(&down_q);
    }
advertise:
    /* The window has closed (its time is up, or link_pair_close()): its
     * d/pair and advertisement copies still queued go too, so none goes on
     * the air after it and none holds back the next window's
     * link_pair_open() (#67 L3, review of 6c58bde). One on the air
     * finishes; its retry goes at the next pass. */
    if (pair_active(now_ms)) {
        pair_jobs_left = true;
    } else if (pair_jobs_left) {
        (void)csl_drop_pairing();
        pair_jobs_left = csl_pairing_jobs() != 0;
    }
    if (link_ready()) {
        /* Before an advertisement can be queued in this pass: one queued
         * after the pair has gone must not hold d/pair back. */
        if (dpair_waits_ra && csl_broadcasts_queued() == 0) {
            dpair_waits_ra = false;
        }
        ra_uni_poll(now_ms);
        router_advertisement(now_ms, rnd);
        pair_downlink(now_ms, rnd);
        extui_poll(now_ms, rnd);
    }
}

enum txkind link_tx_kind(uint16_t id) {
    if (id <= RELAY_ID_LAST) {
        return bit_get(relay_req, id % 256u) ? TXK_SRV_REQ : TXK_SRV_ANS;
    }
    if (id >= ID_HOP_FIRST && id <= ID_HOP_LAST) {
        return TXK_ZONE_RELAY;
    }
    if (id >= ID_EXTUI_FIRST && id <= ID_EXTUI_LAST) {
        return TXK_EXTUI;
    }
    if (id >= ID_ANSWER_FIRST && id <= ID_ANSWER_LAST) {
        return (enum txkind)answer_kind[id - ID_ANSWER_FIRST];
    }
    if (id == ID_DPAIR) {
        return TXK_DPAIR;
    }
    if (id == ID_RA) {
        return (enum txkind)ra_kind;
    }
    return TXK_OTHER;
}

void link_tx_minute(struct txkind_minute *out) {
    *out      = tx_minute;
    tx_minute = (struct txkind_minute){0};
}

void link_on_report(const struct csl_report *r) {
    txkind_add(&tx_minute, link_tx_kind(r->id), r->attempt, r->air_us);
    if (r->id == ID_RA && r->outcome == CSL_DELIVERED) {
        ra_went    = true; /* on the air (a broadcast is "delivered" when sent) */
        ra_went_ms = link_ms;
    } else if (r->id == ID_RA && r->outcome == CSL_NO_AIRTIME && ra_kind != TXK_RA_PAIR) {
        /* Not sent for airtime: the next one soon, for the same reason (M1). */
        ra_rs     = ra_rs || ra_kind == TXK_RA_SOLICITED;
        ra_due_ms = link_ms + RA_SOLICITED_MS;
        ra_armed  = true;
    }
    /* The window's datagram in flight, whichever exchange it belongs to
     * (pair_dpair_done() checks its destination). */
    if (r->id == ID_DPAIR && r->final) {
        pair_dpair_done(r->dst, r->outcome == CSL_DELIVERED);
    }
    extui_report(r->id, r->dst, r->final, r->outcome == CSL_DELIVERED, link_ms); /* its ids only */
    if (r->final && r->id >= ID_ANSWER_FIRST && r->id <= ID_ANSWER_LAST) {
        icmp_done(r->id, r->dst, r->outcome == CSL_DELIVERED); /* its ids only */
        if (ra_uni.queued && r->id == ra_uni.id && memcmp(r->dst, ra_uni.dst, MAC_EUI_LEN) == 0) {
            ra_uni.queued = false;
            if (r->outcome == CSL_DELIVERED) {
                ra_uni.watching     = true;
                ra_uni.delivered_ms = link_ms;
                stats.ra_uni_delivered++;
                note(NOTE_RA_UNI_END, 1u, r->id);
            } else {
                stats.ra_uni_failed++;
                note(NOTE_RA_UNI_END, 0u, r->id);
                solicit(link_ms); /* the broadcast, as before #73 */
            }
        }
    }
    if (r->id >= ID_HOP_FIRST && r->id <= ID_HOP_LAST && r->final) {
        zone_hop_release(&hops, r->id - ID_HOP_FIRST);
        if (r->outcome == CSL_DELIVERED) {
            stats.zone_fwd_delivered++;
        } else {
            stats.zone_fwd_failed++;
        }
    }
}

bool link_pair_open(const uint8_t *only,
                    const uint8_t  key[CCM_KEY_LEN],
                    const uint8_t  rnd[PAIR_RAND_LEN],
                    uint32_t       now_ms,
                    uint32_t       window_ms) {
    if (!link_ready() || (only && memcmp(only, own, MAC_EUI_LEN) == 0) || link_pair_frames_queued()
        || !pair_open(only, key, rnd, now_ms, window_ms)) {
        return false;
    }
    /* No advertisement pair now (#75, C6 of docs/polite-access-plan.md):
     * stock sends one before any frame of the joiner (freedo
     * docs/PROTOCOL.md:872-873), 2 s of airtime whether or not a device
     * joins. The joiner's solicitation asks for one, or its d/pair sends
     * one first (#88). */
    return true;
}

void link_pair_close(void) {
    pair_close();
    (void)csl_drop_pairing(); /* #67 L3: nothing of the window goes after it */
}

bool link_pair_active(uint32_t now_ms) {
    return pair_active(now_ms);
}

uint32_t link_pair_left_ms(uint32_t now_ms) {
    return pair_left_ms(now_ms);
}

bool link_pair_engaged(uint32_t now_ms) {
    return pair_engaged(now_ms);
}

bool link_pair_frames_queued(void) {
    return csl_pairing_jobs() != 0;
}

bool link_downlink_put(const uint8_t *msg, size_t len) {
    return msgq_put(&down_q, msg, len, NULL, 0);
}

size_t link_uplink_peek(uint8_t *out, size_t cap) {
    return msgq_peek(&up_q, out, cap);
}

void link_uplink_pop(void) {
    msgq_pop(&up_q);
}
