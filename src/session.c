/* Server session (#15). Protocol: docs/server-api.md; design:
 * docs/design.md "TLS and WebSocket (#15)". What tanoclo expects, from its
 * code (tanoclo/ws-server/...):
 * - Every message is a 28-byte frame plus CoAP (lib/ws-bridge.js:11-15).
 * - The login (#59, src/session_req.h): with a credential in the identity
 *   record, as the stock bridge, POST auth/token alone with TLV 0x0260 (the
 *   serial) and TLV 0x0007 (the credential); without one, POST auth/key and
 *   then POST auth/token, each with TLV 0x0260 only. tanoclo's auth/token
 *   does not depend on an auth/key before it (handlers.js:214-330), and it
 *   stores 0x0007 (handlers.js:320-321); the stock bridge logs in to tanoclo
 *   and to the cloud this way (docs/server-api.md "Stock bridge behaviour")
 *   [V]. Then GET time (owner decision 6, 2026-12-08; stock does not).
 * - POST auth/key and POST auth/token carry the full serial as TLV 0x0260
 *   (lib/handlers.js:118-128, 214-226). The serial must be a row in the
 *   `devices` table (getDeviceByFullSerial, lib/db-devices.js:58-70), or the
 *   server does not answer at all (handlers.js:129-133, 228-232). auth/token
 *   then needs the serial or its home in `websocket_whitelist`, unless that
 *   table is empty (lib/db-auth.js:45-52), else 4.01 (handlers.js:246-251).
 * - Replies are piggybacked ACKs with code 2.05 (handlers.js:154, 309).
 * - GET time: 2.05 with 0D + u32le Unix seconds (lib/coap.js:503-508).
 * The bridge answers the server's own requests for it: PUT d/config,
 * b/fw (#24), POST d/I/<serial>/pair (#40, src/pair_remote.h) and
 * d/identify, d/info, d/reboot, d/rfkey as stock (#59, src/bridge_cmd.h). Once
 * ready, it reports each device it paired with POST found (#41,
 * src/pair_found.h), and sends its own uplinks as stock, GET d/<IB>/config
 * among them (#59, src/report.h, src/config_get.h). The config's TLVs are
 * only logged: nothing here or below acts on them (owner decision
 * 2026-12-09; never a channel from 0x016a).
 *
 * Tado mode (SERVER_MODE=tado, P8.1 stage 2, #46; src/server_mode.h): the
 * same session with tado's cloud, plus what tanoclo or its proxy did for
 * the bridge (src/cloud_guard.h): firmware messages get no action in either
 * direction and b/fw is not built in, so only OpenOCD or a tanoclo-mode
 * image updates the bridge; the login needs the identity record's
 * credential. The texts that name tanoclo say what the cloud's answer
 * means instead.
 *
 * Both modes: downlinks go only to devices of our network (src/members.h;
 * owner decision 2, 2026-12-10, for tado mode, and owner decision
 * 2026-12-10 "relay filter" for tanoclo mode). */
#include "session.h"

#include "board.h"
#include "bridge_cmd.h"
#include "build_id.h"
#include "coap.h"
#include "config_get.h"
#include "devlist.h"
#include "etag.h"
#include "fault_led.h"
#include "fwupd_task.h"
#include "identity.h"
#include "link.h"
#include "log.h"
#include "members.h"
#include "pair_found.h"
#include "pair_remote.h"
#include "radio.h"
#include "relay.h"
#include "report.h"
#include "rng.h"
#include "server_cfg.h"
#include "server_mode.h"
#include "session_req.h"
#include "tls.h"
#include "uplink_hold.h"
#include "watchdog.h"
#include "ws.h"
#if SERVER_MODE_TADO
#include "cloud_guard.h"
#endif

#include "FreeRTOS.h"
#include "task.h"

#include "mbedtls/platform_util.h"

#include <stdio.h>
#include <string.h>

#define SERVER_PATH "/hw/v2" /* tanoclo/ws-server/server.js:404 */

#define BACKOFF_MIN_MS 2000u
#define BACKOFF_MAX_MS 60000u
#define STABLE_MS      60000u /* ready this long: the next failure starts at BACKOFF_MIN_MS again */
#define REQUEST_TIMEOUT_MS 10000u
#define LED_BLINK_MS       250u
/* PUT d/identify: the cloud LED blinks (LED_BLINK_MS) this long. The stock
 * bridge's pattern was not observed (P8.2 capture A, #54 section 7) [I]. */
#define IDENTIFY_MS 5000u
/* POST d/reboot: the restart is asked for this long after the 2.04, so the
 * answer is out first. The stock bridge restarted 5-12 s after its 2.04
 * (P8.2 capture A, #54 section 8) [V]. */
#define REBOOT_DELAY_MS 5000u
_Static_assert(IDENTIFY_MS == 5000u && REBOOT_DELAY_MS == 5000u, "on_cmd()'s log lines say 5 s");

/* 28-byte frame (docs/server-api.md "Frame"). */
#define FRAME_HDR     28u
#define DIR_DOWNLINK  0x0002u
#define COAP_UDP_PORT 5683u
#define COAP_MAX      256u /* the bridge's own requests are small */
_Static_assert(FRAME_HDR == RELAY_HDR_LEN, "one frame header for own and relayed messages");
_Static_assert(PAIR_REMOTE_SERIAL_MAX == STORE_ID_SERIAL_MAX,
               "every serial of an identity record gives a path segment");

/* TLV field IDs (docs/server-api.md "Bridge sends"; the request's own in
 * src/session_req.h). */
#define FID_SERIAL   SESSION_FID_SERIAL
#define FID_KEY      0x0261u
#define FID_TOKEN    0x025Eu
#define FID_LIFETIME 0x025Fu
#define TIME_TAG     0x0Du /* protobuf field 1, fixed32 (tanoclo/ws-server/lib/coap.js:505) */

enum phase { P_OFF, P_WAIT, P_CONNECT, P_AUTH_KEY, P_AUTH_TOKEN, P_TIME, P_READY };
static const char *const phase_name[] = {
    "off", "wait", "connect", "auth/key", "auth/token", "time", "ready"};

static enum phase phase;
static bool       have_identity;
/* The identity record holds the auth/token credential (#59): the stock
 * login. Set once, with have_identity. */
static bool       stock_login;
static uint8_t    bridge_ipv6[16];
static TickType_t t_phase, t_attempt, retry_at;
static uint32_t   backoff_ms = BACKOFF_MIN_MS;
static uint32_t   attempts, connects;
static bool       led_blink;
static TickType_t next_blink;
static bool       identifying;
static TickType_t identify_t0;

/* POST d/reboot taken (#59): the restart is asked for REBOOT_DELAY_MS after
 * the first copy's answer; a resent copy only gets the answer again. */
static struct {
    bool       due, asked;
    TickType_t t0;
} reboot;

static uint16_t mid;
static uint16_t pending_mid;
static uint8_t  pending_token[SESSION_REQ_TOKEN_LEN];
static bool     pending;

static uint8_t session_token[SESSION_REQ_SESSION_LEN];
static bool    have_token;

/* Relay counters, and the buffer for one uplink from the radio task
 * (src/link.h). Net task only. */
static uint32_t up_relayed, up_dropped, down_relayed, down_dropped;
static uint8_t  up_msg[RELAY_MSG_MAX];

/* The devices of our network seen in this boot, and the downlinks refused
 * for a device not of it in the last minute (src/members.h). Net task
 * only. */
_Static_assert(MEMBERS_MAX == RELAY_PEERS, "as many members as the relay's devices");
static struct members members;
static uint32_t       down_not_ours;

#if SERVER_MODE_TADO
/* What the cloud guard refused in the last minute (src/cloud_guard.h). Net
 * task only. */
static uint32_t down_fw, up_fw, own_fw;
#endif

/* Texts that differ by mode: what a refused or unanswered login, and a
 * refused or unanswered joiner report, mean. */
#if SERVER_MODE_TADO
#define TXT_UNAUTH                                                                           \
    "auth/token refused with 4.01 (tado's cloud: the serial and credential of the identity " \
    "record were not accepted)"
#define TXT_NO_LOGIN_REPLY "; tado's cloud does not answer a login it does not accept"
#define TXT_FOUND_REFUSED  "REFUSED by tado's cloud"
#define TXT_FOUND_GIVE_UP  "; the cloud never answered it"
#else
#define TXT_UNAUTH \
    "auth/token refused with 4.01 (tanoclo: serial or home not in websocket_whitelist)"
#define TXT_NO_LOGIN_REPLY "; is the serial a device in tanoclo's database?"
#define TXT_FOUND_REFUSED  "REFUSED: register the device in tanoclo by hand"
#define TXT_FOUND_GIVE_UP  "; register the device in tanoclo by hand"
#endif

static bool       time_valid;
static uint32_t   time_unix;
static TickType_t time_tick;

#if !SERVER_MODE_TADO
/* The POST b/fw request whose block the update task has (#24): it is
 * answered once the block is in flash. Net task only. Not in tado mode
 * (#46): there b/fw is a firmware path the cloud guard refuses, and nothing
 * hands the update task a block (src/fwupd_task.h fwupd_task_submit()). */
static struct {
    bool     pending;
    uint16_t mid;
    uint8_t  token[8], tkl;
    uint32_t num;
    bool     more;
    unsigned szx;
} fw;
#endif

/* The server's pair request (#40) the radio task has: answered when its
 * outcome is back (pair_poll()), or with 5.03 if the radio task has not
 * taken it after PAIR_WAIT_MS (its loop does not run; the same limit as
 * RADIO_UPDATE_OP_WAIT_MS, src/radio_flash.c says why it is enough). Kept across
 * a session's end: the radio task acts on it anyway, and the answer goes
 * on the next session's copy (pr_seen). Net task only. */
#define PAIR_WAIT_MS 10000u
static struct {
    bool                   pending;
    struct pair_remote_key key;
    TickType_t             t0;
} pr;
static struct pair_remote_seen pr_seen;

/* The joiner report in flight (#41, src/pair_found.h): the request's bytes
 * for its resends (they hold the network key: wiped once the exchange is
 * over). Only while the session is ready; the report itself stays in the
 * queue until its first copy is answered, then among the second copies
 * until that one is answered (or either is given up), so a session's end
 * only means the copy in flight goes again, with a new Message ID, on the
 * next one. Net task only. */
static struct pair_found_tx found_tx;
static uint8_t              found_msg[PAIR_FOUND_COAP_MAX];
static size_t               found_len;
static uint32_t             found_full_seen;
/* The report is built (found_msg, found_mid, found_tok) but its first send
 * found the send queue full: it goes on the next pass, and the uplinks
 * wait behind it (session_poll()). */
static bool     found_held;
static bool     found_key; /* the built report carries the network key */
static uint16_t found_mid;
static uint8_t  found_tok[PAIR_FOUND_TOKEN_LEN];
/* The copy built (found_held) or in flight: 0 none, 1 the first copy of
 * the queue's oldest report, 2 the oldest second copy (pair_found_next()).
 * The second goes PAIR_FOUND_AGAIN_MS after the first one's send, as stock
 * (#59, owner decision 3): found_again_ms, set at that send. */
static unsigned found_copy;
static uint32_t found_again_ms;

/* The bridge's own reports, PUT act, neighbors, err, fw/state, sen and
 * GET config (#59, src/report.h). Net task only. */
static struct report rep;
/* The fw/state fields are taken from the update task's status this often. */
#define REPORT_FW_EVERY_MS 1000u

/* The serial from the identity record (#21, src/identity.h). Only called
 * once identity_init() has found one. */
static const char *serial(void) {
    const struct store_id *id = identity();
    return id ? id->serial : "";
}

/* Fresh tick, signed difference: see elapsed() in src/ws.c. */
static bool elapsed(TickType_t since, uint32_t ms) {
    return (int32_t)(xTaskGetTickCount() - since) > (int32_t)pdMS_TO_TICKS(ms);
}

static uint32_t now_ms(void) {
    return (uint32_t)xTaskGetTickCount() * portTICK_PERIOD_MS;
}

static void set_phase(enum phase p) {
    if (phase == P_READY && p != P_READY) {
        /* The session ends: an update transfer ends with it (nothing is
         * marked; the uploader starts again at block 0), and a block in
         * work gets no answer. The own report in flight is dropped; what
         * was due stays due. */
        fwupd_task_abort();
#if !SERVER_MODE_TADO
        fw.pending = false;
#endif
        report_session(&rep, false, now_ms());
    } else if (p == P_READY && phase != P_READY) {
        /* Logged in: the neighbors run and an err report start, and
         * fw/state until one was acknowledged since the boot (#59). */
        report_session(&rep, true, now_ms());
    }
    phase   = p;
    t_phase = xTaskGetTickCount();
}

bool session_ready(void) {
    return phase == P_READY;
}

/* Link-local address from the EUI-64, universal/local bit inverted (RFC
 * 4291 2.5.1, appendix A). The address stock uses for its own messages is
 * unknown (docs/open-questions.md row 10) [I]; tanoclo keeps whatever the
 * bridge sends as its address (handlers.js:269, 289-291). */
static bool identity_init(void) {
    const struct store_id *id = identity();
    if (!id) {
        return false;
    }
    memset(bridge_ipv6, 0, sizeof bridge_ipv6);
    bridge_ipv6[0] = 0xFE;
    bridge_ipv6[1] = 0x80;
    memcpy(bridge_ipv6 + 8, id->eui64, 8);
    bridge_ipv6[8] ^= 0x02u;
    return true;
}

/* --- Frames and requests ------------------------------------------------------ */
static bool send_coap(const uint8_t *coap, size_t n) {
    uint8_t f[FRAME_HDR + COAP_MAX];
    if (n > COAP_MAX) {
        return false;
    }
    /* The same header as the devices' relayed messages: field_a/b/c
     * 3 / 2 / 5 as stock (src/relay.h). */
    relay_frame_header(f, bridge_ipv6, COAP_UDP_PORT, n);
    memcpy(f + FRAME_HDR, coap, n);
    bool ok = ws_send(f, FRAME_HDR + n);
    mbedtls_platform_zeroize(f, sizeof f); /* an auth/token holds the credential (#59) */
    return ok;
}

/* One confirmable request at a time; the reply is matched by message ID
 * and token. uri: Uri-Path segments separated by '/'. The bytes:
 * session_req_build() (option 12 = 42; option 2048 once auth/token has
 * given the session token). */
static bool request(uint8_t code, const char *uri, const uint8_t *payload, size_t plen) {
    uint8_t buf[COAP_MAX];
    pending_mid = mid++;
    rng_bytes(pending_token, sizeof pending_token);
    size_t n  = session_req_build(buf,
                                  sizeof buf,
                                  code,
                                  uri,
                                  pending_mid,
                                  pending_token,
                                  have_token ? session_token : NULL,
                                  payload,
                                  plen);
    bool   ok = n != 0u && send_coap(buf, n);
    mbedtls_platform_zeroize(buf, sizeof buf); /* an auth/token holds the credential */
    if (!ok) {
        LOG("session: %s not sent (buffer full)", uri);
        return false;
    }
    pending = true;
    return true;
}

/* POST auth/token or auth/key: TLV 0x0260 and, for the stock login, TLV
 * 0x0007 (session_auth_payload(); the identity record decides). auth/key
 * is only sent without a credential, so it never carries one. */
static bool request_auth(const char *uri) {
    const struct store_id *id = identity();
    uint8_t                p[SESSION_AUTH_PAYLOAD_MAX];
    size_t                 n  = id ? session_auth_payload(id, p) : 0u;
    bool                   ok = n != 0u && request(COAP_POST, uri, p, n);
    mbedtls_platform_zeroize(p, sizeof p);
    return ok;
}

/* --- Time ----------------------------------------------------------------------- */
/* Days since 1970-01-01 to a civil date (proleptic Gregorian), H. Hinnant's
 * civil_from_days. */
static void civil(uint32_t days, unsigned *y, unsigned *m, unsigned *d) {
    uint32_t z   = days + 719468u;
    uint32_t era = z / 146097u;
    uint32_t doe = z - era * 146097u;
    uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    uint32_t mp  = (5u * doy + 2u) / 153u;
    *d           = doy - (153u * mp + 2u) / 5u + 1u;
    *m           = mp < 10u ? mp + 3u : mp - 9u;
    *y           = yoe + era * 400u + (*m <= 2u ? 1u : 0u);
}

static bool take_time(const uint8_t *p, size_t n, const char *how) {
    if (n != 5u || p[0] != TIME_TAG) {
        return false;
    }
    uint32_t t = (uint32_t)p[1] | (uint32_t)p[2] << 8 | (uint32_t)p[3] << 16 | (uint32_t)p[4] << 24;
    uint32_t before;
    bool     had = session_unix_time(&before);
    time_unix    = t;
    time_tick    = xTaskGetTickCount();
    time_valid   = true;
    unsigned y, mo, d;
    civil(t / 86400u, &y, &mo, &d);
    uint32_t s         = t % 86400u;
    char     drift[40] = "";
    if (had) {
        snprintf(drift, sizeof drift, ", local clock was %+ld s off", (long)before - (long)t);
    }
    LOG("time: %04u-%02u-%02u %02lu:%02lu:%02lu UTC (unix %lu) from %s%s",
        y,
        mo,
        d,
        (unsigned long)(s / 3600u),
        (unsigned long)(s / 60u % 60u),
        (unsigned long)(s % 60u),
        (unsigned long)t,
        how,
        drift);
    return true;
}

bool session_unix_time(uint32_t *now) {
    if (!time_valid) {
        return false;
    }
    *now = time_unix + (uint32_t)(xTaskGetTickCount() - time_tick) / configTICK_RATE_HZ;
    return true;
}

/* --- Connection lifecycle ----------------------------------------------------- */
static void schedule_retry(const char *why) {
    TickType_t now = xTaskGetTickCount();
    if (phase == P_READY && elapsed(t_phase, STABLE_MS)) {
        backoff_ms = BACKOFF_MIN_MS;
    }
    /* 75-125 % of the backoff, so many bridges do not retry in step. */
    uint32_t delay = backoff_ms * 3u / 4u + rng_u32() % (backoff_ms / 2u + 1u);
    LOG("session: %s (in %s); retrying in %lu ms", why, phase_name[phase], (unsigned long)delay);
    retry_at   = now + pdMS_TO_TICKS(delay);
    backoff_ms = backoff_ms * 2u > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : backoff_ms * 2u;
    pending    = false;
    have_token = false;
    set_phase(P_WAIT);
}

static void give_up(const char *why) {
    ws_close(1000); /* ws_poll() finishes the close while the session waits */
    schedule_retry(why);
}

static void on_reply(const struct coap_msg *m) {
    const uint8_t *v;
    size_t         vl;
    char           b[80];
    uint32_t       ms = (uint32_t)(xTaskGetTickCount() - t_phase);
    pending           = false;

    switch (phase) {
        case P_AUTH_KEY:
            if (m->code != COAP_CONTENT) {
                snprintf(b, sizeof b, "auth/key answered %u.%02u", m->code >> 5, m->code & 31u);
                give_up(b);
                return;
            }
            /* 0x0261: 16 bytes, random, AES-128-ECB under the device's
             * factory_key if tanoclo has one (handlers.js:135-147). What stock
             * does with it is open (docs/open-questions.md row 11); not used. */
            LOG("session: auth/key accepted in %lu ms (serial echo %s, 0x0261 %s)",
                (unsigned long)ms,
                tlv_find(m->payload, m->payload_len, FID_SERIAL, &v, &vl) && vl == strlen(serial())
                        && memcmp(v, serial(), vl) == 0
                    ? "ok"
                    : "differs",
                tlv_find(m->payload, m->payload_len, FID_KEY, &v, &vl) && vl == 16u ? "16 bytes"
                                                                                    : "missing");
            set_phase(P_AUTH_TOKEN);
            if (!request_auth("auth/token")) {
                give_up("auth/token not sent");
            }
            return;

        case P_AUTH_TOKEN: {
            if (m->code == COAP_UNAUTH) {
                /* Not whitelisted (tanoclo), or the login refused: wait the
                 * longest backoff. */
                backoff_ms = BACKOFF_MAX_MS;
                give_up(TXT_UNAUTH);
                return;
            }
            const uint8_t *lt;
            size_t         ltl;
            if (m->code != COAP_CONTENT || !tlv_find(m->payload, m->payload_len, FID_TOKEN, &v, &vl)
                || vl != sizeof session_token
                || !tlv_find(m->payload, m->payload_len, FID_LIFETIME, &lt, &ltl) || ltl != 2u) {
                snprintf(b,
                         sizeof b,
                         "auth/token answered %u.%02u without token and lifetime",
                         m->code >> 5,
                         m->code & 31u);
                give_up(b);
                return;
            }
            memcpy(session_token, v, sizeof session_token);
            have_token = true;
            /* The lifetime (1440 min from tanoclo, handlers.js:235) is logged but
             * not acted on: tanoclo does not expire tokens [I]. */
            LOG("session: auth/token accepted in %lu ms (%s): 8-byte session token, lifetime %u "
                "min",
                (unsigned long)ms,
                stock_login ? "stock login, credential sent" : "after auth/key",
                (unsigned)(lt[0] << 8 | lt[1]));
            set_phase(P_TIME);
            if (!request(COAP_GET, "time", NULL, 0)) {
                give_up("time request not sent");
            }
            return;
        }

        case P_TIME:
            if (m->code != COAP_CONTENT || !take_time(m->payload, m->payload_len, "GET time")) {
                snprintf(b,
                         sizeof b,
                         "time answered %u.%02u, %u bytes",
                         m->code >> 5,
                         m->code & 31u,
                         (unsigned)m->payload_len);
                give_up(b);
                return;
            }
            LOG("session: ready: authenticated as %s, time set, %lu ms after the connect started "
                "(attempt %lu, connection %lu)",
                serial(),
                (unsigned long)(xTaskGetTickCount() - t_attempt),
                (unsigned long)attempts,
                (unsigned long)connects);
            attempts = 0;
            set_phase(P_READY);
            return;

        default:
            return;
    }
}

/* CON PUT d/config to the bridge: the server's device registration push
 * after a device paired, TLV 0x0001 serial, 0x0036 type, 0x003a firmware,
 * 0x4000 zone, 0x4020 role (tanoclo/ws-server/lib/commands/device.js:773-827,
 * called from lib/handlers/device-handlers.js:151). The server resends it at
 * 6, 13, 26, 50 and 90 s until an ACK with its Message ID comes back from the
 * bridge's address; it matches on the Message ID alone and reads neither
 * code nor token (lib/coap-transport.js:34, 195-235, 237-265;
 * lib/message-router/index.js:197, 542-549). The answer is what tanoclo
 * itself gives a PUT, a piggybacked 2.04 with the request's token
 * (lib/handlers/coap-helpers.js:24-49, lib/coap.js:341-351), with option
 * 12 = 42 as the stock bridge puts on every answer (coap_reply()). What
 * stock does with the push, and what it answers, is not known [I]; nothing
 * is stored, the bridge keeps no device table of its own. Stateless, so a
 * resent copy (same Message ID) gets the same answer (RFC 7252 4.5). */
static void on_config(const struct coap_msg *m) {
    uint8_t        ack[COAP_REPLY_MAX];
    size_t         n    = coap_reply(m, COAP_CHANGED, ack, sizeof ack);
    bool           sent = n != 0u && send_coap(ack, n);
    const uint8_t *v;
    size_t         vl;
    char           dev[13] = "?";
    if (tlv_find(m->payload, m->payload_len, 0x0001u, &v, &vl)) {
        size_t i = 0;
        for (; i < vl && i < sizeof dev - 1u && v[i] != 0u; i++) {
            dev[i] = (v[i] >= 0x20u && v[i] < 0x7Fu) ? (char)v[i] : '?';
        }
        dev[i] = '\0';
    }
    LOG("session: PUT d/config for device %s (mid %04x, %u bytes payload, not stored): 2.04 %s",
        dev,
        (unsigned)m->mid,
        (unsigned)m->payload_len,
        sent ? "sent" : "not sent (send queue full; the server resends)");
}

/* --- Firmware update, b/fw (#24, docs/design.md "Delivery") ------------------ */
#if !SERVER_MODE_TADO
/* A piggybacked answer (RFC 7252 5.2.1) to a b/fw request: code, the
 * request's Block1 echoed on 2.31 and 2.04 (RFC 7959 2.3), and text as a
 * diagnostic payload except on 2.31, which carries none (RFC 7959 2.9.1).
 * No Content-Format, unlike coap_reply(): b/fw is ours, not stock's, and
 * its payload is text, which option 12 = 42 (octet-stream) would mislabel;
 * a diagnostic payload carries none (RFC 7252 5.5.2). */
static bool fw_answer(
    uint16_t mid, const uint8_t *token, size_t tkl, uint8_t code, bool block1, const char *text) {
    uint8_t            buf[COAP_MAX];
    struct coap_writer w;
    coap_begin(&w, buf, sizeof buf, COAP_ACK, code, mid, token, tkl);
    if (block1) {
        uint8_t b[3];
        size_t  n = coap_block1_put(fw.num, fw.more, fw.szx, b);
        coap_option(&w, COAP_OPT_BLOCK1, b, n);
    }
    if (code != COAP_CONTINUE && text && *text) {
        size_t n = strlen(text);
        coap_payload(&w, text, n < sizeof buf - w.len - 1u ? n : sizeof buf - w.len - 1u);
    }
    return !w.overflow && send_coap(buf, w.len);
}

static const uint8_t fw_code[] = {
    [FWUPD_CONTINUE]   = COAP_CONTINUE,
    [FWUPD_DONE]       = COAP_CHANGED,
    [FWUPD_BAD]        = COAP_BAD_REQUEST,
    [FWUPD_REFUSED]    = COAP_FORBIDDEN,
    [FWUPD_INCOMPLETE] = COAP_INCOMPLETE,
    [FWUPD_TOO_LARGE]  = COAP_TOO_LARGE,
    [FWUPD_FAILED]     = COAP_INTERNAL,
};

/* The update task's result for the block it has: answer the request. */
static void fw_poll(void) {
    enum fwupd_rc rc;
    char          why[96];
    if (!fwupd_task_result(&rc, why, sizeof why)) {
        return;
    }
    if (fw.pending && phase == P_READY) {
        bool ok = fw_answer(
            fw.mid, fw.token, fw.tkl, fw_code[rc], rc == FWUPD_CONTINUE || rc == FWUPD_DONE, why);
        if (!ok) {
            LOG("update: answer to block %lu not sent (send queue full); the uploader resends",
                (unsigned long)fw.num);
        }
    }
    fw.pending = false;
}

/* CON POST b/fw: one Block1 block of an image, handed to the update task
 * (src/fwupd_task.h); answered when it is in flash (the flow control the
 * uploader waits for). CON GET b/fw: the update status as text. */
static void on_fw(const struct coap_msg *m) {
    if (m->code == COAP_GET) {
        char text[200];
        (void)fwupd_status_text(text, sizeof text);
        if (!fw_answer(m->mid, m->token, m->tkl, COAP_CONTENT, false, text)) {
            LOG("update: status not sent (send queue full)");
        }
        return;
    }
    if (m->code != COAP_POST) {
        (void)fw_answer(m->mid, m->token, m->tkl, COAP_CODE(4, 5), false, "POST or GET");
        return;
    }
    if (fw.pending && m->mid == fw.mid) {
        return; /* resent while its block is written: answered when done */
    }
    uint32_t num;
    bool     more;
    unsigned szx;
    if (!coap_block1(m, &num, &more, &szx) || szx != FWUPD_SZX) {
        (void)fw_answer(
            m->mid, m->token, m->tkl, COAP_BAD_REQUEST, false, "Block1 with SZX 6 (1024) needed");
        return;
    }
    if (m->payload_len > FWUPD_BLOCK) {
        (void)fw_answer(m->mid, m->token, m->tkl, COAP_TOO_LARGE, false, "block over 1024 bytes");
        return;
    }
    if (fwupd_task_busy()) {
        (void)fw_answer(
            m->mid, m->token, m->tkl, COAP_UNAVAILABLE, false, "busy with the block before");
        return;
    }
    fw.mid  = m->mid;
    fw.tkl  = m->tkl;
    fw.num  = num;
    fw.more = more;
    fw.szx  = szx;
    memcpy(fw.token, m->token, m->tkl);
    fw.pending = fwupd_task_submit(num, more, m->payload, m->payload_len, phase == P_READY);
    if (!fw.pending) {
        (void)fw_answer(m->mid, m->token, m->tkl, COAP_UNAVAILABLE, false, "update task busy");
    }
}
#endif

/* --- Remote pairing trigger, POST d/I/<serial>/pair (#40) -------------------- */
/* Answered as the stock bridge answers it (P8.2 capture B, #55): a
 * piggybacked ACK with the request's Message ID and token, option 12 = 42
 * (coap_reply()), no payload; 2.05 when the window is open or closed as
 * asked, 4.xx or 5.xx otherwise (src/pair_remote.h). tanoclo stops
 * resending on any ACK with its Message ID and reads neither code nor
 * payload (lib/coap-transport.js:237-265). */
static bool pair_answer(uint16_t mid, const uint8_t *token, size_t tkl, enum pair_remote_rc rc) {
    uint8_t         buf[COAP_REPLY_MAX];
    struct coap_msg req = {.mid = mid, .token = token, .tkl = (uint8_t)tkl};
    size_t          n   = coap_reply(&req, pair_remote_code(rc), buf, sizeof buf);
    return n != 0u && send_coap(buf, n);
}

/* The one log line of a request. dur: the duration it asked for, or
 * UINT32_MAX if it was not read; how: "" or what kind of copy it was. */
static void pair_log(uint16_t            mid,
                     uint32_t            dur,
                     const char         *how,
                     enum pair_remote_rc rc,
                     uint32_t            secs,
                     const char         *path,
                     bool                sent) {
    char    what[160], d[24] = "";
    uint8_t c = pair_remote_code(rc);
    switch (rc) {
        case PAIR_REMOTE_OPENED:
            snprintf(what,
                     sizeof what,
                     "window opened for %lu s on channel %u, for %s",
                     (unsigned long)secs,
                     RADIO_CHANNEL,
                     radio_pair_scope());
            break;
        case PAIR_REMOTE_WAS_OPEN:
            snprintf(what,
                     sizeof what,
                     "window already open, %lu s left: left as it is",
                     (unsigned long)secs);
            break;
        case PAIR_REMOTE_CLOSED:
        case PAIR_REMOTE_WAS_CLOSED:
            snprintf(what, sizeof what, "%s", pair_remote_text(rc));
            break;
        default:
            snprintf(what, sizeof what, "refused: %s", pair_remote_text(rc));
            break;
    }
    if (dur != UINT32_MAX) {
        snprintf(d, sizeof d, ", dur %lu s", (unsigned long)dur);
    }
    LOG("session: POST pair%s (mid %04x%s%s%s): %s: %u.%02u %s",
        how,
        (unsigned)mid,
        d,
        path ? ", /" : "",
        path ? path : "",
        what,
        (unsigned)(c >> 5),
        (unsigned)(c & 31u),
        sent ? "sent" : "not sent (the server resends)");
}

static void on_pair(const struct coap_msg *m) {
    enum pair_remote_rc    rc;
    uint32_t               secs = 0;
    bool                   open;
    uint32_t               dur;
    struct pair_remote_key k;
    rc = pair_remote_check(m, serial(), RADIO_TX_ALLOWED != 0, &open, &dur);
    if (rc == PAIR_REMOTE_FORWARD) {
        pair_remote_key_of(m, dur, &k);
        enum pair_remote_sort how =
            pair_remote_sort(&pr_seen, pr.pending ? &pr.key : NULL, &k, now_ms(), &rc, &secs);
        if (how == PAIR_REMOTE_COPY_IN_WORK) {
            LOG("session: POST pair resent (mid %04x) while the radio task has it: answered when "
                "done",
                (unsigned)m->mid);
            return;
        }
        if (how == PAIR_REMOTE_COPY_DONE) {
            /* A copy of a request the radio task acted on: its answer
             * again, nothing done again (RFC 7252 4.5). */
            pair_log(m->mid,
                     UINT32_MAX,
                     " resent, nothing done again",
                     rc,
                     secs,
                     NULL,
                     pair_answer(m->mid, m->token, m->tkl, rc));
            return;
        }
        if (how == PAIR_REMOTE_NEW
            && pair_remote_post(open, open ? pair_remote_window_ms(dur) : 0u)) {
            radio_request_remote_pairing();
            pr.pending = true;
            pr.key     = k;
            pr.t0      = xTaskGetTickCount();
            return; /* answered by pair_poll() */
        }
        /* Another request is in work (or, never expected, the slot is not
         * empty without one): no ACK, so the server sends it again after
         * its retry interval (src/pair_remote.h, pair_remote_sort()). */
        LOG("session: POST pair (mid %04x, dur %lu s) while another is in work: no ACK, the "
            "server resends it",
            (unsigned)m->mid,
            (unsigned long)dur);
        return;
    }
    char path[48] = "";
    if (rc == PAIR_REMOTE_NOT_OURS) {
        coap_path(m, path, sizeof path);
    }
    pair_log(m->mid,
             rc == PAIR_REMOTE_NOT_OURS || rc == PAIR_REMOTE_METHOD || rc == PAIR_REMOTE_MALFORMED
                 ? UINT32_MAX
                 : dur,
             "",
             rc,
             0,
             rc == PAIR_REMOTE_NOT_OURS ? path : NULL,
             pair_answer(m->mid, m->token, m->tkl, rc));
}

/* The radio task's outcome for the request it has: remember it, answer. */
static void pair_poll(void) {
    enum pair_remote_rc rc;
    uint32_t            secs = 0;
    if (!pr.pending) {
        return;
    }
    if (pair_remote_result(&rc, &secs)) {
        pair_remote_seen_add(&pr_seen, &pr.key, rc, secs, now_ms());
    } else if (elapsed(pr.t0, PAIR_WAIT_MS) && pair_remote_withdraw()) {
        rc = PAIR_REMOTE_NO_RADIO; /* never acted on: not remembered */
    } else {
        return; /* in work (once taken it always ends, within about a second) */
    }
    pr.pending = false;
    bool sent  = phase == P_READY && pair_answer(pr.key.mid, pr.key.token, pr.key.tkl, rc);
    pair_log(pr.key.mid, pr.key.dur_s, "", rc, secs, NULL, sent);
}

/* --- Joiner report, POST found (#41, src/pair_found.h) ----------------------- */
/* The exchange of one copy is over: its bytes, which hold the key, go. */
static void found_wipe(void) {
    mbedtls_platform_zeroize(found_msg, sizeof found_msg);
    found_len = 0;
}

/* The copy built or in flight is over (answered, or given up): second, a
 * first copy was answered and its report's second copy follows; otherwise
 * that report is done. */
static void found_end(bool second) {
    found_wipe();
    if (found_copy == 1u) {
        pair_found_first_done(second, found_again_ms);
    } else if (found_copy == 2u) {
        pair_found_second_done();
    }
    found_copy = 0;
}

/* The answer to the copy in flight. A refusal ends the report; any other
 * answer to the first copy leaves the second due PAIR_FOUND_AGAIN_MS after
 * the first one's send (stock sends it after a 2.03, capture B, B1) [V];
 * the second copy's answer ends it (tanoclo answers every one,
 * handlers.js:207-211). The factory key tanoclo may send is not used and
 * not logged. */
static void on_found_answer(const struct coap_msg *m) {
    static const char *const what[] = {
        [PAIR_FOUND_ANS_KEY]     = "taken; the server has a factory key for the device (16 bytes, "
                                   "not used, not logged)",
        [PAIR_FOUND_ANS_NO_KEY]  = "taken",
        [PAIR_FOUND_ANS_EMPTY]   = "empty ACK: taken",
        [PAIR_FOUND_ANS_REFUSED] = TXT_FOUND_REFUSED,
    };
    enum pair_found_answer a     = pair_found_answer(m);
    unsigned               copy  = found_copy;
    bool                   again = copy == 1u && a != PAIR_FOUND_ANS_REFUSED;
    found_tx.active              = false;
    found_end(again); /* a second copy is built again, new Message ID and token */
    LOG("session: POST found (mid %04x, copy %u of 2): %s %u.%02u after %lu ms (send %u): %s%s",
        (unsigned)m->mid,
        copy,
        m->type == COAP_RST ? "Reset," : "answer",
        (unsigned)(m->code >> 5),
        (unsigned)(m->code & 31u),
        (unsigned long)(now_ms() - found_tx.first_ms),
        (unsigned)found_tx.sends,
        what[a],
        again ? "; the second copy 10 s after the first one's send, as stock" : "");
}

/* Starts the next copy once the session is ready, resends it on RFC 7252
 * timeouts, gives the report up after PAIR_FOUND_SENDS sends of a copy.
 * One copy at a time, every report's first copy before any second copy
 * (pair_found_next(), #62 review L1), also before a second copy in
 * flight (#62 review L-a; that one is then done, #62 delta review L1:
 * never a third copy). Returns true while a copy waits for its first
 * send (the send queue was full, so no uplink would go either):
 * session_poll() then holds the uplinks back, so that the joiner's first
 * auth request never reaches the server before its report (#41 review
 * L1); relay_uplinks() holds a joiner's own uplinks while its report's
 * first copy has not gone yet (pair_found_unsent(), src/uplink_hold.h). */
static bool found_poll(void) {
    uint32_t full = pair_found_full_count();
    if (full != found_full_seen) {
        LOG("session: POST found: %lu joiner report(s) dropped, queue of %u full",
            (unsigned long)(full - found_full_seen),
            PAIR_FOUND_QUEUE);
        found_full_seen = full;
    }
    if (phase != P_READY) {
        if (found_tx.active) {
            LOG("session: POST found (mid %04x): the session ended before an answer; sent again "
                "once the next one is ready",
                (unsigned)found_tx.mid);
        }
        if (found_held || found_tx.active) {
            /* That copy goes again, with the next session's token: its
             * report stays where it is. */
            found_held      = false;
            found_tx.active = false;
            found_copy      = 0;
            found_wipe();
        }
        return false;
    }
    /* A newer report's first copy goes ahead of an older second copy
     * built or in flight (#62 review L-a): that one waits up to 93 s for
     * an answer, and the newer joiner's uplinks wait for its first copy
     * (relay_uplinks()). A second copy in flight has been sent: over the
     * WebSocket's TCP stream it reached the server unless the session
     * ended (then it goes again in the next one, above). It is done, its
     * answer no longer awaited (one would no longer match and is
     * ignored): sent again with a new Message ID, it would be the
     * device's third POST found, which stock never sends (#62 delta
     * review L1; its RFC 7252 resends keep the Message ID, so the server
     * can take them as duplicates). A second copy built but not yet sent (the send queue was
     * full) stays the oldest of the second copies, due already, and goes
     * once the first copies are out. The first copies are bounded by the
     * pairings, so a second copy is not set aside forever. */
    if (found_copy == 2u && (found_tx.active || found_held)
        && pair_found_next(now_ms()) == PAIR_FOUND_NEXT_FIRST) {
        if (found_tx.active) {
            LOG("session: POST found (mid %04x, copy 2 of 2): sent %u time(s), %lu ms ago; its "
                "answer no longer awaited, a newer joiner's first copy goes now",
                (unsigned)found_tx.mid,
                (unsigned)found_tx.sends,
                (unsigned long)(now_ms() - found_tx.first_ms));
            found_tx.active = false;
            found_end(false);
        } else {
            LOG("session: POST found (mid %04x, copy 2 of 2): not sent yet, set aside for a newer "
                "joiner's first copy; sent after it",
                (unsigned)found_mid);
            found_held = false;
            found_copy = 0;
            found_wipe();
        }
    }
    if (!found_tx.active) {
        if (!found_held) {
            struct pair_found_report r;
            enum pair_found_next     nx = pair_found_next(now_ms());
            if (nx == PAIR_FOUND_NEXT_NONE
                || !(nx == PAIR_FOUND_NEXT_FIRST ? pair_found_peek(&r)
                                                 : pair_found_second_peek(&r))) {
                return false;
            }
            found_copy = nx == PAIR_FOUND_NEXT_FIRST ? 1u : 2u;
            found_mid  = mid++;
            rng_bytes(found_tok, sizeof found_tok);
            found_len = pair_found_build(found_msg,
                                         sizeof found_msg,
                                         found_mid,
                                         found_tok,
                                         have_token ? session_token : NULL,
                                         serial(),
                                         &r);
            found_key = r.has_key;
            if (found_copy == 1u) {
                report_heard(&rep, r.ipv6, now_ms()); /* a neighbour from now on (#59) */
                /* It paired with us: a device of our network
                 * (src/members.h). */
                members_heard(&members, r.ipv6, now_ms());
            }
            mbedtls_platform_zeroize(&r, sizeof r);
            if (found_len == 0u) {
                /* Never: PAIR_FOUND_COAP_MAX holds it, and the identity
                 * record's serial always gives a path segment. */
                found_end(false);
                return false;
            }
        }
        if (!send_coap(found_msg, found_len)) {
            if (!found_held) {
                LOG("session: POST found (mid %04x): send queue full: the report and the uplinks "
                    "wait, tried again on every pass",
                    (unsigned)found_mid);
            }
            found_held = true;
            return true;
        }
        found_held = false;
        uint32_t t = now_ms();
        if (found_copy == 1u) {
            found_again_ms = t + PAIR_FOUND_AGAIN_MS; /* from this send, as stock */
        }
        pair_found_tx_start(&found_tx, found_mid, found_tok, t, rng_u32());
        LOG("session: POST found (mid %04x, copy %u of 2): the joiner's address and %s: sent",
            (unsigned)found_mid,
            found_copy,
            found_key ? "the network key (not logged)"
                      : "no network key (the window closed before the device's 2.04)");
        return false;
    }
    uint32_t waited = found_tx.timeout_ms;
    switch (pair_found_tx_due(&found_tx, now_ms())) {
        case PAIR_FOUND_RESEND: {
            bool sent = send_coap(found_msg, found_len);
            LOG("session: POST found (mid %04x): no answer in %lu ms: send %u of %u %s",
                (unsigned)found_tx.mid,
                (unsigned long)waited,
                (unsigned)found_tx.sends,
                PAIR_FOUND_SENDS,
                sent ? "sent" : "not sent (send queue full)");
            break;
        }
        case PAIR_FOUND_GIVE_UP:
            LOG("session: POST found (mid %04x, copy %u of 2): no answer after %u sends in %lu s: "
                "dropped%s",
                (unsigned)found_tx.mid,
                found_copy,
                PAIR_FOUND_SENDS,
                (unsigned long)((now_ms() - found_tx.first_ms) / 1000u),
                found_copy == 1u ? TXT_FOUND_GIVE_UP : "");
            found_end(false);
            break;
        default:
            break;
    }
    return false;
}

/* --- Control requests, d/identify, d/info, d/reboot, d/rfkey (#59) ----------- */
/* Answered as the stock bridge answers them (src/bridge_cmd.h): a
 * piggybacked ACK, the token echoed, option 12 = 42 (coap_reply()). All
 * stateless but the reboot, so a resent copy gets the same answer and
 * nothing more (RFC 7252 4.5). The method check of on_cmd() covers
 * d/rfkey too: a method other than GET gets 4.05 there. */
/* GET d/rfkey (#59, owner decision 2, 2026-12-08): the network key in use,
 * as stock, to whichever server asks (tanoclo's nightly RF Key Broadcast,
 * the tado cloud); 4.04 without an active network (src/bridge_cmd.h). The
 * key is never logged, and every copy here is wiped. */
static void on_rfkey(const struct coap_msg *m) {
    uint8_t key[BRIDGE_CMD_KEY_LEN];
    uint8_t ack[BRIDGE_CMD_RFKEY_REPLY_MAX];
    _Static_assert(BRIDGE_CMD_KEY_LEN == CCM_KEY_LEN, "the link's key is the one handed out");
    bool   have = link_net_key(key);
    size_t n    = bridge_cmd_rfkey_reply(m, have ? key : NULL, ack, sizeof ack);
    bool   sent = n != 0u && send_coap(ack, n);
    mbedtls_platform_zeroize(key, sizeof key);
    mbedtls_platform_zeroize(ack, sizeof ack);
    LOG("session: /d/rfkey code %u.%02u (mid %04x): %s %s",
        (unsigned)(m->code >> 5),
        (unsigned)(m->code & 31u),
        (unsigned)m->mid,
        have ? "2.05, the network key (not logged)" : "4.04, no network key in use",
        sent ? "sent" : "not sent (send queue full; the server resends)");
}

static void on_cmd(const struct coap_msg *m, enum bridge_cmd c) {
    char path[24];
    coap_path(m, path, sizeof path);
    if (c == BRIDGE_CMD_RFKEY) {
        on_rfkey(m);
        return;
    }
    uint8_t     ack[COAP_REPLY_MAX];
    uint8_t     code = bridge_cmd_code(c);
    size_t      n    = coap_reply(m, code, ack, sizeof ack);
    bool        sent = n != 0u && send_coap(ack, n);
    const char *what = "";
    switch (c) {
        case BRIDGE_CMD_IDENTIFY:
            identifying = true;
            identify_t0 = xTaskGetTickCount();
            what        = ": the cloud LED blinks for 5 s";
            break;
        case BRIDGE_CMD_INFO:
            what = ": not a resource (as stock)";
            break;
        case BRIDGE_CMD_REBOOT:
            /* Only once the 2.04 is on its way: without it the server
             * resends, and a copy that came after the restart would
             * restart the bridge again. */
            if (!sent) {
                what = ": not restarting before the answer is out";
            } else if (!reboot.due) {
                reboot.due = true;
                reboot.t0  = xTaskGetTickCount();
                what       = ": restarting in 5 s";
            } else {
                what = ": resent, the restart is already due";
            }
            break;
        default:
            what = ": method not allowed";
            break;
    }
    LOG("session: /%s code %u.%02u (mid %04x)%s: %u.%02u %s",
        path,
        (unsigned)(m->code >> 5),
        (unsigned)(m->code & 31u),
        (unsigned)m->mid,
        what,
        (unsigned)(code >> 5),
        (unsigned)(code & 31u),
        sent ? "sent" : "not sent (send queue full; the server resends)");
}

/* The restart REBOOT_DELAY_MS after the answer to POST d/reboot, by the
 * update's restart path (src/fwupd_task.h): at the radio task's next quiet
 * moment, after 200 ms for the debugger to read the last RTT lines
 * (src/radio_flash.c, update_op_run()). Nothing else is written: the
 * network record, counter log and identity stay as at any restart. Asked
 * for once; also if the session has ended meanwhile. */
static void reboot_poll(void) {
    if (!reboot.due || reboot.asked || !elapsed(reboot.t0, REBOOT_DELAY_MS)) {
        return;
    }
    reboot.asked = true;
    LOG("session: d/reboot: restarting now");
    fwupd_task_restart();
}

/* --- Own reports, PUT act, neighbors, err, fw/state, sen, GET config (#59) --- */
/* "PUT neighbors", ..., "GET config", for the log. */
static const char *report_name(enum report_kind k) {
    return k == REPORT_NEIGHBORS ? "PUT neighbors"
           : k == REPORT_ACT     ? "PUT act"
           : k == REPORT_FW      ? "PUT fw/state"
           : k == REPORT_SEN     ? "PUT sen"
           : k == REPORT_CONFIG  ? "GET config"
                                 : "PUT err";
}

/* What the report said, for its log line (no address, no serial). Versions
 * as tanoclo shows them, v >> 6 . v & 63. */
static void report_what(const struct report_out *o, char *b, size_t cap) {
    const struct report_fw *f = &o->fw;
    switch (o->kind) {
        case REPORT_NEIGHBORS:
            snprintf(b, cap, "%u device(s), %lu block(s)", o->nbrs, (unsigned long)o->blocks);
            break;
        case REPORT_ACT:
            snprintf(b, cap, "pairing %s", o->value ? "on" : "off");
            break;
        case REPORT_FW:
            snprintf(b,
                     cap,
                     "run %u.%u/%u cand %u.%u/%u prev %u.%u/%u build %.7s reset %u%s",
                     (unsigned)(f->run_ver >> 6),
                     (unsigned)(f->run_ver & 63u),
                     (unsigned)f->run_st,
                     (unsigned)(f->cand_ver >> 6),
                     (unsigned)(f->cand_ver & 63u),
                     (unsigned)f->cand_st,
                     (unsigned)(f->prev_ver >> 6),
                     (unsigned)(f->prev_ver & 63u),
                     (unsigned)f->prev_st,
                     f->build,
                     (unsigned)f->reset,
                     o->fw_first ? " first" : "");
            break;
        case REPORT_SEN:
            snprintf(b, cap, "0x0160 %lu", (unsigned long)o->value);
            break;
        case REPORT_CONFIG:
            /* Only the ETag's length, as the ETag record's log
             * (docs/design.md "Implementation: config ETag record (#59)"). */
            snprintf(b,
                     cap,
                     "ETag %u B sent, block %lu, %lu block(s) %u B taken",
                     (unsigned)o->etag_sent,
                     (unsigned long)o->block,
                     (unsigned long)o->blocks,
                     (unsigned)o->cfg_len);
            break;
        default:
            snprintf(b, cap, "flags %08lx", (unsigned long)o->value);
            break;
    }
}

static uint32_t report_rnd(void) {
    return rng_u32();
}

/* The stored config ETag for GET config (src/etag.h): not before the radio
 * task has loaded it at boot. */
_Static_assert(CONFIG_GET_ETAG_MAX == STORE_ETAG_MAX, "the ETag record holds any ETag");
static bool report_etag(uint8_t tag[CONFIG_GET_ETAG_MAX], uint8_t *len) {
    struct store_etag e;
    if (!etag_get(&e)) {
        return false;
    }
    *len = e.len;
    memcpy(tag, e.tag, CONFIG_GET_ETAG_MAX);
    return true;
}

static void report_poll_tx(void) {
    static uint32_t fw_at;
    static bool     fw_once;
    uint32_t        t = now_ms();
    if (!fw_once || t - fw_at >= REPORT_FW_EVERY_MS) {
        /* fwupd_info() copies the update task's status in a short critical
         * section (src/fwupd_task.c): once a second, not every pass. */
        struct fwupd_info in;
        struct report_fw  f;
        fw_once = true;
        fw_at   = t;
        fwupd_info(&in);
        report_fw_from(&f, &in, build_id, watchdog_stock_reset_code(watchdog_reset_csr()));
        report_fw(&rep, &f);
    }
    struct report_ctx c = {
        .serial  = serial(),
        .own     = bridge_ipv6,
        .session = have_token ? session_token : NULL,
        .mid     = &mid,
        .rnd     = report_rnd,
        .etag    = report_etag,
    };
    struct report_out o;
    char              what[96];
    switch (report_poll(&rep, &c, now_ms(), &o)) {
        case REPORT_SEND:
            /* A send the queue refuses is covered by the resends. */
            (void)send_coap(rep.msg, rep.msg_len);
            break;
        case REPORT_RESEND: {
            bool sent = send_coap(rep.msg, rep.msg_len);
            LOG("session: %s (mid %04x): no answer %lu ms after the first send: send %u of %u "
                "%s",
                report_name(o.kind),
                (unsigned)o.mid,
                (unsigned long)o.ms,
                o.sends,
                PAIR_FOUND_SENDS,
                sent ? "sent" : "not sent (send queue full)");
            break;
        }
        case REPORT_GIVE_UP: {
            char again[40] = "";
            if (o.kind == REPORT_CONFIG) {
                snprintf(
                    again, sizeof again, "; ETag kept, again in %lu s", (unsigned long)o.retry_s);
            }
            report_what(&o, what, sizeof what);
            LOG("session: %s (mid %04x, %s): no answer after %u sends in %lu s: dropped%s",
                report_name(o.kind),
                (unsigned)o.mid,
                what,
                o.sends,
                (unsigned long)(o.ms / 1000u),
                again);
            break;
        }
        default:
            break;
    }
}

/* GET config is over (#59): the ETag stored or cleared as stock
 * (src/etag.h; the radio task writes it to the flash later), one line, and
 * the config's TLVs, one line each. LOG ONLY: the TLVs reach nothing but
 * the log (src/config_get.h), never the radio or its channel. */
static void on_config_answer(const struct report_out *o) {
    char etag[32] = "ETag kept";
    if (o->etag_do == REPORT_ETAG_SET) {
        bool ok = etag_set(o->etag, o->etag_len);
        snprintf(etag,
                 sizeof etag,
                 "ETag of %u B %s",
                 (unsigned)o->etag_len,
                 ok ? "stored" : "NOT stored");
    } else if (o->etag_do == REPORT_ETAG_CLEAR) {
        snprintf(etag, sizeof etag, "%s", etag_clear() ? "ETag cleared" : "ETag NOT cleared");
    }
    char what[96];
    report_what(o, what, sizeof what);
    const char *res       = o->cfg == CONFIG_GET_VALID     ? "config unchanged"
                            : o->cfg == CONFIG_GET_CONTENT ? "config taken, log only"
                            : o->cfg == CONFIG_GET_CLEAR   ? "REFUSED"
                            : o->cfg == CONFIG_GET_IGNORED ? "REFUSED, ignored as stock"
                                                           : "FAILED: ";
    char        again[24] = "";
    if (o->retry_s != 0u) {
        snprintf(again, sizeof again, "; again in %lu s", (unsigned long)o->retry_s);
    }
    LOG("session: GET config (mid %04x, %s): %u.%02u after %lu ms (send %u): %s%s; %s%s",
        (unsigned)o->mid,
        what,
        (unsigned)(o->code >> 5),
        (unsigned)(o->code & 31u),
        (unsigned long)o->ms,
        o->sends,
        res,
        o->cfg == CONFIG_GET_BAD ? o->why : "",
        etag,
        again);
    if (o->cfg != CONFIG_GET_CONTENT) {
        return;
    }
    size_t pos = 0;
    char   tlv_text[80];
    while (config_get_tlv_line(&rep.cfg, &pos, tlv_text, sizeof tlv_text)) {
        LOG("session: config TLV %s", tlv_text);
    }
}

/* The answer to the report in flight: one line when the report is over. */
static void on_report_answer(const struct report_out *o) {
    if (!o->done) {
        return; /* 2.31, or a Block2 block with more: the next block follows */
    }
    if (o->kind == REPORT_CONFIG) {
        on_config_answer(o);
        return;
    }
    char what[96];
    report_what(o, what, sizeof what);
    LOG("session: %s (mid %04x, %s): %u.%02u after %lu ms (send %u)%s",
        report_name(o->kind),
        (unsigned)o->mid,
        what,
        (unsigned)(o->code >> 5),
        (unsigned)(o->code & 31u),
        (unsigned long)o->ms,
        o->sends,
        (o->code >> 5) >= 4u ? ": REFUSED" : "");
}

/* Every binary message from the server (ws.c handler). field_a/b/c are not
 * read: tanoclo sends 4 / 2 / 5 (src/relay.h), and its send-raw tools send
 * zeros (tools/update/upload.py). The stock bridge drops a downlink with
 * zeros (P8.2 capture A, #54, section 7) [V]; we take both, so that those
 * tools keep working. */
static void on_message(const uint8_t *d, size_t n) {
    if (n < FRAME_HDR || d[2] != 16u) {
        LOG("session: %u-byte message is not a bridge frame", (unsigned)n);
        return;
    }
    size_t          clen = (size_t)(d[26] << 8 | d[27]);
    struct coap_msg m;
    if (clen > n - FRAME_HDR || !coap_parse(d + FRAME_HDR, clen, &m)) {
        LOG("session: frame with bad CoAP (%u of %u bytes)",
            (unsigned)clen,
            (unsigned)(n - FRAME_HDR));
        return;
    }
    bool    to_us = memcmp(d + 3, bridge_ipv6, 16) == 0;
    uint8_t wire[MAC_EUI_LEN];
    if (!to_us && (d[0] << 8 | d[1]) == DIR_DOWNLINK && relay_wire_from_ipv6(d + 3, wire)) {
        /* For a device (a link-local tado address that is not ours): to the
         * radio task, which sends it at the device's next sample (#17,
         * src/link.h). The CoAP bytes go unchanged. Before everything the
         * bridge reads for itself below, so that no message for a device is
         * taken as the bridge's own reply or time. */
        /* Only devices of our network, in both modes; in tado mode also
         * firmware for no device (src/members.h). Refused here, before the
         * radio task's queue: nothing is sent, no wake-up train. */
        enum members_down v = members_downlink(&members, d + 3, &m);
        if (v != MEMBERS_DOWN_RELAY) {
            char path[40];
            coap_path(&m, path, sizeof path);
#if SERVER_MODE_TADO
            if (v == MEMBERS_DOWN_FIRMWARE) {
                down_fw++;
                LOG("session: downlink for a device (mid %04x, /%s): firmware, refused in tado "
                    "mode: not relayed, nothing sent",
                    (unsigned)m.mid,
                    path);
                return;
            }
#endif
            down_not_ours++;
            LOG("session: downlink for a device (mid %04x, /%s): not a device of our network "
                "(not in the device list, nothing heard from it in this boot): not relayed, "
                "nothing sent",
                (unsigned)m.mid,
                path);
            return;
        }
        bool queued = link_downlink_put(d, FRAME_HDR + clen);
        radio_notify_link();
        down_relayed += queued;
        down_dropped += !queued;
        if (!queued) {
            LOG("session: downlink for a device dropped, radio queue full (mid %04x)",
                (unsigned)m.mid);
        }
        return;
    }
    if (to_us && pair_found_tx_match(&found_tx, &m)) {
        on_found_answer(&m);
        return;
    }
    struct report_out ro;
    if (to_us && report_answer(&rep, &m, now_ms(), &ro)) {
        on_report_answer(&ro);
        return;
    }
    if (pending && m.type == COAP_ACK && m.mid == pending_mid && m.tkl == sizeof pending_token
        && memcmp(m.token, pending_token, sizeof pending_token) == 0) {
        on_reply(&m);
        return;
    }
    /* Time broadcast: NON 2.05 without URI every 4 h (tanoclo/ws-server/server.js:220-246). */
    if (m.type == COAP_NON && m.code == COAP_CONTENT
        && take_time(m.payload, m.payload_len, "broadcast")) {
        return;
    }
#if SERVER_MODE_TADO
    if (to_us && cloud_guard_fw_path(&m)) {
        /* d/fw, fw/rq, b/fw and the like from the cloud: no answer and
         * nothing done (src/cloud_guard.h rule 1); a CON comes again a few
         * times, then the cloud gives up. */
        char path[40];
        coap_path(&m, path, sizeof path);
        own_fw++;
        LOG("session: firmware request for the bridge type %u code %u.%02u mid %04x /%s (%u bytes "
            "payload): refused in tado mode, no answer",
            (unsigned)m.type,
            (unsigned)(m.code >> 5),
            (unsigned)(m.code & 31u),
            (unsigned)m.mid,
            path,
            (unsigned)m.payload_len);
        return;
    }
#endif
    if (to_us && m.type == COAP_CON && m.code == COAP_PUT && coap_path_is(&m, "d/config")) {
        on_config(&m);
        return;
    }
#if !SERVER_MODE_TADO
    if (to_us && m.type == COAP_CON && coap_path_is(&m, "b/fw")) {
        on_fw(&m);
        return;
    }
#endif
    if (to_us && m.type == COAP_CON && pair_remote_path(&m)) {
        on_pair(&m);
        return;
    }
    enum bridge_cmd c = to_us && m.type == COAP_CON ? bridge_cmd_of(&m) : BRIDGE_CMD_NONE;
    if (c != BRIDGE_CMD_NONE) {
        on_cmd(&m, c);
        return;
    }
    char path[40];
    coap_path(&m, path, sizeof path);
    /* Other requests for the bridge itself are not answered
     * (docs/server-api.md "Bridge handles itself"). */
    LOG("session: downlink %s type %u code %u.%02u mid %04x /%s (%u bytes payload) not handled yet",
        to_us ? "for the bridge" : "for no device address",
        (unsigned)m.type,
        (unsigned)(m.code >> 5),
        (unsigned)(m.code & 31u),
        (unsigned)m.mid,
        path,
        (unsigned)m.payload_len);
}

static void leds(void) {
    TickType_t now = xTaskGetTickCount();
    if ((int32_t)(now - next_blink) >= 0) {
        next_blink = now + pdMS_TO_TICKS(LED_BLINK_MS);
        led_blink  = !led_blink;
    }
    if (identifying && elapsed(identify_t0, IDENTIFY_MS)) {
        identifying = false;
    }
    bool on = identifying ? led_blink : phase == P_READY || (phase >= P_CONNECT && led_blink);
    board_led(LED_CLOUD, on);
}

/* No identity record (#21): the power LED shows FAULT_IDENTITY, short
 * flashes and a pause every 2.5 s (src/fault_led.h), as fault_flash_ms() in
 * src/net.c does for the entropy code (docs/hardware.md, "LED roles"), but
 * without blocking: this task keeps its watchdog check-in and the Ethernet
 * side. The net task drives the power LED only after the entropy check
 * passed, so the two codes never mix. At the tick counter's wrap one cycle
 * is cut short. */
_Static_assert(FAULT_IDENTITY <= FAULT_LED_CODE_MAX, "the flashes fit the cycle");
static void identity_led(void) {
    if (identity_state() != IDENTITY_NONE) {
        return; /* TLS setup failed instead: tls.c logged it; LED stays steady */
    }
    board_led(LED_POWER,
              fault_led_on(FAULT_IDENTITY, (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS)));
}

/* Uplinks from devices, queued by the radio task: to the server while the
 * session is ready. Without a session they are dropped: the device's
 * Enhanced ACK has gone out, and it is CoAP that repeats a confirmable
 * message [I] (what stock does without its cloud is not known).
 *
 * A joiner's uplinks wait while its joiner report's first copy has not
 * gone (#41 review L1, #62 review L1 and L-a, src/uplink_hold.h): only
 * that device's, at most UPLINK_HOLD_MS each, while the other devices'
 * uplinks go on. found_poll() sends a report's first copy ahead of any
 * second copy, also one in flight, so this normally takes one pass. */
static struct uplink_hold up_hold;

static size_t up_peek(void *ctx, uint8_t *out, size_t cap) {
    (void)ctx;
    return link_uplink_peek(out, cap);
}

static void up_pop(void *ctx) {
    (void)ctx;
    link_uplink_pop();
}

/* From a device whose joiner report's first copy has not gone yet: in
 * the queue, the one in flight excepted (src/pair_found.h). Its source,
 * the frame header's link-local address, is the address the report
 * carries. Only with a session: without one every uplink is dropped. */
static bool up_held(void *ctx, const uint8_t ipv6[16]) {
    (void)ctx;
    return phase == P_READY && pair_found_unsent(ipv6, found_copy == 1u && found_tx.active);
}

/* The CoAP Message ID of a relayed uplink, for the log (0 if none). */
static unsigned up_mid(const uint8_t *msg, size_t n) {
    return n >= FRAME_HDR + 4u ? (unsigned)(msg[FRAME_HDR + 2] << 8 | msg[FRAME_HDR + 3]) : 0u;
}

static void up_on_hold(void *ctx, const uint8_t *msg, size_t n) {
    (void)ctx;
    LOG("session: uplink from a joiner (mid %04x) held until its POST found is sent (at most "
        "%u s; %u held)",
        up_mid(msg, n),
        UPLINK_HOLD_MS / 1000u,
        uplink_hold_count(&up_hold));
}

static bool up_deliver(void *ctx, const uint8_t *msg, size_t n, const struct uplink_hold_rel *rel) {
    (void)ctx;
    /* Its source, link-local, is a neighbour (#59, src/report.h). */
    report_heard(&rep, msg + 3, now_ms());
    /* It opened under our network key: a device of our network
     * (src/members.h). */
    members_heard(&members, msg + 3, now_ms());
#if SERVER_MODE_TADO
    /* A firmware request from it does not go to the cloud
     * (src/cloud_guard.h rule 1), as the proxy did not let it through. */
    struct coap_msg um;
    size_t          ul = n >= FRAME_HDR ? (size_t)(msg[26] << 8 | msg[27]) : 0u;
    if (n >= FRAME_HDR && ul <= n - FRAME_HDR && coap_parse(msg + FRAME_HDR, ul, &um)
        && cloud_guard_fw_path(&um)) {
        char path[40];
        coap_path(&um, path, sizeof path);
        up_fw++;
        LOG("session: uplink from a device (mid %04x, /%s): firmware, not sent to the cloud "
            "in tado mode",
            (unsigned)um.mid,
            path);
        return true;
    }
#endif
    bool sent = false;
    if (phase == P_READY) {
        if (!ws_send(msg, n)) {
            return false; /* send queue full: kept for the next pass */
        }
        sent = true;
        up_relayed++;
    } else {
        up_dropped++;
    }
    if (rel) {
        LOG("session: uplink from a joiner (mid %04x) held %lu ms: %s",
            up_mid(msg, n),
            (unsigned long)rel->held_ms,
            !sent         ? "dropped, no session"
            : rel->capped ? "sent, the hold's limit reached before its POST found was sent"
                          : "sent, after its POST found");
    }
    return true;
}

static void relay_uplinks(void) {
    static const struct uplink_hold_io io = {
        .ctx     = NULL,
        .peek    = up_peek,
        .pop     = up_pop,
        .held    = up_held,
        .deliver = up_deliver,
        .on_hold = up_on_hold,
    };
    uplink_hold_run(&up_hold, &io, up_msg, sizeof up_msg, now_ms());
}

void session_log_minute(void) {
    LOG("session: 60 s: uplinks to server %lu, dropped without a session %lu; downlinks to the "
        "radio %lu, dropped (queue full) %lu, refused (not a device of our network) %lu",
        (unsigned long)up_relayed,
        (unsigned long)up_dropped,
        (unsigned long)down_relayed,
        (unsigned long)down_dropped,
        (unsigned long)down_not_ours);
    up_relayed = up_dropped = down_relayed = down_dropped = down_not_ours = 0;
#if SERVER_MODE_TADO
    LOG("session: 60 s, tado mode refused: firmware downlinks for devices %lu, firmware uplinks "
        "from devices %lu, firmware requests for the bridge %lu",
        (unsigned long)down_fw,
        (unsigned long)up_fw,
        (unsigned long)own_fw);
    down_fw = up_fw = own_fw = 0;
#endif
}

/* The devices of the device list (#61, src/devlist.h) are members from the
 * start: once, as soon as the radio task has published the list it loaded
 * at boot (right after network_boot(), long before a session can carry a
 * downlink). Devices it lists later become members here by their own
 * evidence (uplink, joiner report) anyway. */
static void members_from_list(void) {
    static bool done;
    if (done || !devlist_ready()) {
        return;
    }
    done       = true;
    unsigned n = devlist_count(), got = 0;
    for (unsigned i = 0; i < n; i++) {
        uint8_t iid[8], ll[16] = {0xFE, 0x80};
        bool    ok = false;
        /* The radio task may append meanwhile (higher priority): ask again. */
        for (unsigned t = 0; t < 4u && !ok; t++) {
            ok = devlist_entry(i, iid);
        }
        if (ok) {
            memcpy(ll + 8, iid, 8);
            members_heard(&members, ll, now_ms());
            got++;
        }
    }
    LOG("session: %u of %u devices of the device list are devices of our network from the start",
        got,
        n);
}

void session_poll(bool net_up, const ip_addr_t *server, bool *busy) {
    static bool started, rep_init;
    *busy = false;
    members_from_list();
    /* The joiner report before the uplinks: the joiner's first auth request
     * may already wait in the uplink queue, and tanoclo refuses it if it
     * comes before the report (#41 review L1). */
    if (!rep_init) {
        rep_init = true;
        report_init(&rep, now_ms());
    }
    if (!found_poll()) {
        relay_uplinks();
    }
    report_pairing(&rep, radio_pairing_open());
    report_poll_tx();
#if !SERVER_MODE_TADO
    fw_poll();
#endif
    pair_poll();
    reboot_poll();
    if (!started) {
        /* The radio task reads the server record (#93) and the identity
         * record at boot (it owns SPI1): wait for both verdicts, then
         * decide once. */
        if (identity_state() == IDENTITY_PENDING || server_cfg_src() == SERVER_CFG_PENDING) {
            return;
        }
        started          = true;
        have_identity    = identity_init();
        stock_login      = have_identity && identity()->has_cred;
        bool have_server = server_cfg_src() != SERVER_CFG_NONE;
#if SERVER_MODE_TADO
        /* Tado's cloud takes only the stock login; it does not answer
         * auth/key with the serial alone (#44, docs/server-api.md), so
         * without the credential nothing goes to it at all. */
        bool tls = have_identity && stock_login && have_server && tls_setup();
#else
        bool tls = have_identity && have_server && tls_setup();
#endif
        if (!have_identity) {
            LOG("session: no bridge identity (no valid identity record in flash, src/identity.h): "
                "not connecting, no server auth");
#if SERVER_MODE_TADO
        } else if (!stock_login) {
            LOG("session: tado mode needs the identity record's auth/token credential (TLV 0x0007, "
                "record version 3); this one has none: not connecting");
            have_identity = false;
#endif
        } else if (!have_server) {
            /* src/server_cfg.c logged why. */
            LOG("session: no server (server record refused, src/server_cfg.h): not connecting");
            have_identity = false;
        } else if (!tls) {
            have_identity = false; /* tls.c logged why */
        } else {
            LOG("session: bridge %s, server wss://%s:%u%s (%s)",
                serial(),
                server_cfg_host(),
                (unsigned)server_cfg_port(),
                SERVER_PATH,
                server_cfg_src() == SERVER_CFG_RECORD ? "server record" : "build values");
            if (stock_login) {
                LOG("session: login as the stock bridge: POST auth/token with the serial and "
                    "the identity record's credential (TLV 0x0007), then GET time");
            } else {
                LOG("session: no auth/token credential in the identity record (version 1 or 2): "
                    "login with POST auth/key, then auth/token with the serial only (as before "
                    "#59; the tado cloud does not answer it), then GET time");
            }
        }
        mid = (uint16_t)rng_u32(); /* random start (RFC 7252 4.4) */
    }
    if (!have_identity) {
        identity_led();
        return;
    }

    bool wb;
    if (phase == P_OFF || phase == P_WAIT) {
        (void)ws_poll(&wb); /* finish a close handshake that is still running */
    }

    if (!net_up) {
        if (phase != P_OFF) {
            if (phase >= P_CONNECT) {
                ws_close(1001); /* going away; abandoned after CLOSE_WAIT_MS if nothing gets out */
            }
            LOG("session: network down; connection dropped (in %s)", phase_name[phase]);
            set_phase(P_OFF);
            pending    = false;
            have_token = false;
        }
        leds();
        return;
    }

    TickType_t now = xTaskGetTickCount();
    if (phase == P_OFF) {
        set_phase(P_WAIT);
        retry_at = now;
    }
    if (phase == P_WAIT) {
        if ((int32_t)(now - retry_at) >= 0) {
            attempts++;
            connects++;
            t_attempt = now;
            set_phase(P_CONNECT);
            if (!ws_open(server, server_cfg_port(), server_cfg_host(), SERVER_PATH, on_message)) {
                schedule_retry(ws_reason());
            }
        }
        leds();
        return;
    }

    enum ws_state s = ws_poll(&wb);
    *busy           = wb;
    if (phase < P_CONNECT) {
        /* A reply handler inside ws_poll() gave up; the close is under way. */
    } else if (s == WS_CLOSED) {
        schedule_retry(ws_reason());
    } else if (phase == P_CONNECT && s == WS_OPEN) {
        LOG("session: WebSocket open on %s after %lu ms",
            SERVER_PATH,
            (unsigned long)(xTaskGetTickCount() - t_attempt));
        /* The first login request: auth/token for the stock login, else
         * auth/key (#59). */
        const char *uri = stock_login ? "auth/token" : "auth/key";
        set_phase(stock_login ? P_AUTH_TOKEN : P_AUTH_KEY);
        if (!request_auth(uri)) {
            give_up(stock_login ? "auth/token not sent" : "auth/key not sent");
        }
    } else if (pending && elapsed(t_phase, REQUEST_TIMEOUT_MS)) {
        char b[96];
        /* tanoclo does not answer a login from a serial it does not know
         * (handlers.js:129-133, 228-232). */
        bool first = phase == (stock_login ? P_AUTH_TOKEN : P_AUTH_KEY);
        snprintf(b,
                 sizeof b,
                 "no reply to %s in %u s%s",
                 phase_name[phase],
                 REQUEST_TIMEOUT_MS / 1000u,
                 first ? TXT_NO_LOGIN_REPLY : "");
        give_up(b);
    }
    leds();
}
