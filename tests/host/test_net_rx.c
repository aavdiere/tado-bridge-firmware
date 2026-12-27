/* Frames from the Ethernet chip to lwIP (src/net_rx.c) over the real lwIP with the firmware's
 * options: short messages from a server, which keep their buffers until the session reads them, and
 * among them UDP datagrams, which nobody sends again. The chip and the server are modelled:
 * the chip has the ENC28J60's room, and the server sends again what is not acknowledged. The
 * session reads as src/tls.c does. Encryption is left out.
 *   test_net_rx            the checks
 *   test_net_rx compare    how many messages are lost, for docs/design.md */
#include "enc28j60.h"
#include "net_rx.h"
#include "test.h"

#include "lwip/etharp.h"
#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/prot/tcp.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include "lwip/udp.h"
#include "netif/ethernet.h"

#include <stdlib.h>

#define UDP_PORT 5540u
#define SERVER_PORT 8443u
#define CHIP_ROOM 0x1A00u /* RX_SIZE, src/enc28j60.c */

static uint32_t now, seed = 1;
u32_t           sys_now(void) {
    return now;
}
uint32_t rng_u32(void) {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    return seed ^= seed << 5;
}
void log_printf(const char *fmt, ...) {
    (void)fmt;
}
void fw_panic(const char *what, const char *file, int line) {
    printf("%s:%d: %s\n", file, line, what);
    abort();
}
void dhcp_set_ntp_servers(u8_t n, const ip4_addr_t *servers);
void dhcp_set_ntp_servers(u8_t n, const ip4_addr_t *servers) {
    (void)n, (void)servers;
}

/* --- The chip ---------------------------------------------------------------- */
static const uint8_t mac[6] = {2, 0, 0, 0, 0, 1}, peer[6] = {2, 0, 0, 0, 0, 2};
static struct {
    uint8_t  p[ENC_TX_MAX];
    uint16_t n;
    uint32_t rsv;
} chip[256];
static unsigned chip_first, chip_n, chip_used, chip_lost;
static bool     begun;

static unsigned room_of(unsigned n) {
    return (6u + n + 4u + 1u) & ~1u;
}
static bool arrives(const uint8_t *p, size_t n, uint32_t rsv) {
    if (n < 60u && (rsv & ENC_RSV_RX_OK)) {
        n = 60; /* padded by the sender */
    }
    if (chip_n == 255u || chip_used + room_of((unsigned)n) > CHIP_ROOM) {
        chip_lost++;
        return false;
    }
    unsigned i = (chip_first + chip_n++) % 256u;
    memcpy(chip[i].p, p, n);
    chip[i].n   = (uint16_t)n;
    chip[i].rsv = rsv;
    chip_used += room_of((unsigned)n);
    return true;
}
uint16_t enc28j60_rx_begin(uint32_t *rsv) {
    CHECK(!begun);
    if (chip_n == 0u) {
        return 0;
    }
    begun = true;
    *rsv  = chip[chip_first].rsv;
    return chip[chip_first].n;
}
void enc28j60_rx_read(void *buf, size_t n) {
    CHECK(begun && n <= chip[chip_first].n);
    memcpy(buf, chip[chip_first].p, n);
}
void enc28j60_rx_end(void) {
    CHECK(begun);
    begun = false;
    chip_used -= room_of(chip[chip_first].n);
    chip_first = (chip_first + 1u) % 256u;
    chip_n--;
}

/* --- The server --------------------------------------------------------------- */
#define SERVER_IP PP_HTONL(LWIP_MAKEU32(10, 0, 0, 2))
#define BRIDGE_IP PP_HTONL(LWIP_MAKEU32(10, 0, 0, 1))
static struct message {
    uint32_t seq, at;
    uint16_t n;
} sent[64]; /* not acknowledged, oldest first */
static unsigned sent_n;
static uint32_t snd, una, rcv, window, again_at, again_ms;
static bool     open_;
static unsigned again;

static size_t ip_head(uint8_t *f, uint8_t proto, size_t n, uint32_t to) {
    memset(f, 0, 34);
    memcpy(f, mac, 6);
    memcpy(f + 6, peer, 6);
    f[12]             = 8;
    struct ip_hdr *ip = (struct ip_hdr *)(void *)(f + 14);
    IPH_VHL_SET(ip, 4, 5);
    IPH_LEN_SET(ip, lwip_htons((u16_t)(20u + n)));
    IPH_TTL_SET(ip, 64);
    IPH_PROTO_SET(ip, proto);
    ip->src.addr  = SERVER_IP;
    ip->dest.addr = to;
    IPH_CHKSUM_SET(ip, inet_chksum(ip, 20));
    return 34u + n;
}
static uint8_t text(uint32_t seq) {
    return (uint8_t)(seq * 31u >> 3);
}
static void segment(uint32_t seq, uint8_t flags, uint16_t n) {
    static uint8_t  f[ENC_TX_MAX];
    size_t          all = ip_head(f, IP_PROTO_TCP, 20u + n, BRIDGE_IP);
    struct tcp_hdr *t   = (struct tcp_hdr *)(void *)(f + 34);
    memset(t, 0, 20);
    t->src   = lwip_htons(SERVER_PORT);
    t->dest  = lwip_htons(50000);
    t->seqno = lwip_htonl(seq);
    t->ackno = lwip_htonl(rcv);
    t->wnd   = lwip_htons(8000);
    TCPH_HDRLEN_FLAGS_SET(t, 5, flags);
    for (unsigned i = 0; i < n; i++) {
        f[54u + i] = text(seq + i);
    }
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)(20u + n), PBUF_RAM);
    memcpy(p->payload, t, 20u + n);
    ip4_addr_t a = {SERVER_IP}, b = {BRIDGE_IP};
    t->chksum = inet_chksum_pseudo(p, IP_PROTO_TCP, p->tot_len, &a, &b);
    pbuf_free(p);
    (void)arrives(f, all, ENC_RSV_RX_OK);
}
/* False if the bridge's window or the server's own list has no room. */
static bool server_sends(uint16_t n) {
    if (sent_n == LWIP_ARRAYSIZE(sent) || snd + n - una > window) {
        return false;
    }
    if (sent_n == 0u) {
        again_ms = 200;
        again_at = now + again_ms;
    }
    sent[sent_n++] = (struct message){.seq = snd, .at = now, .n = n};
    segment(snd, TCP_ACK | TCP_PSH, n);
    snd += n;
    return true;
}
static void server_time(void) {
    if (sent_n != 0u && (int32_t)(now - again_at) >= 0) {
        for (unsigned i = 0; i < sent_n; i++) {
            segment(sent[i].seq, TCP_ACK | TCP_PSH, sent[i].n);
            again++;
        }
        again_ms *= 2u;
        again_at = now + again_ms;
    }
}
static err_t bridge_sends(struct netif *nif, struct pbuf *p) {
    static uint8_t f[ENC_TX_MAX + ETH_PAD_SIZE];
    (void)nif;
    uint16_t n = pbuf_copy_partial(p, f, sizeof f, ETH_PAD_SIZE);
    if (f[12] == 8 && f[13] == 6) { /* who has: the answer is the question turned round */
        if (memcmp(f + 38, &(uint32_t){SERVER_IP}, 4) == 0) {
            uint8_t a[60] = {0};
            memcpy(a, f + 6, 6);
            memcpy(a + 6, peer, 6);
            memcpy(a + 12, f + 12, 10);
            a[21] = 2;
            memcpy(a + 22, peer, 6);
            memcpy(a + 28, f + 38, 4);
            memcpy(a + 32, f + 22, 10);
            (void)arrives(a, 42, ENC_RSV_RX_OK);
        }
    } else if (n >= 54u && f[23] == IP_PROTO_TCP) {
        const struct tcp_hdr *t = (const struct tcp_hdr *)(const void *)(f + 34);
        window                  = lwip_ntohs(t->wnd);
        if (TCPH_FLAGS(t) & TCP_SYN) {
            rcv = lwip_ntohl(t->seqno) + 1u;
            segment(snd - 1u, TCP_SYN | TCP_ACK, 0);
        } else {
            uint32_t ack = lwip_ntohl(t->ackno);
            if ((int32_t)(ack - una) > 0) {
                una = ack;
                unsigned k = 0;
                while (k < sent_n && (int32_t)(ack - sent[k].seq - sent[k].n) >= 0) {
                    k++;
                }
                memmove(sent, sent + k, (sent_n - k) * sizeof *sent);
                sent_n -= k;
                again_ms = 200;
                again_at = now + again_ms;
            }
        }
    }
    return ERR_OK;
}

/* --- The bridge ----------------------------------------------------------------- */
static struct netif    nif;
static struct tcp_pcb *pcb;
static struct pbuf    *rxq;
static bool            session_reads = true;
static uint32_t        read_to;
static unsigned        datagrams, waits, dropped;

static err_t on_recv(void *arg, struct tcp_pcb *t, struct pbuf *p, err_t err) {
    (void)arg, (void)err;
    tcp_set_flags(t, TF_ACK_NOW);
    if (rxq == NULL) {
        rxq = p;
    } else {
        pbuf_cat(rxq, p);
    }
    return ERR_OK;
}
static err_t on_open(void *arg, struct tcp_pcb *t, err_t err) {
    (void)arg, (void)t, (void)err;
    open_ = true;
    return ERR_OK;
}
static void on_datagram(void *arg, struct udp_pcb *u, struct pbuf *p, const ip_addr_t *a, u16_t port) {
    (void)arg, (void)u, (void)a, (void)port;
    datagrams++;
    pbuf_free(p);
}
static err_t nif_open(struct netif *n) {
    n->mtu        = 1500;
    n->hwaddr_len = 6;
    memcpy(n->hwaddr, mac, 6);
    n->flags      = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;
    n->output     = etharp_output;
    n->linkoutput = bridge_sends;
    return ERR_OK;
}
/* One pass of the network task (net_task_run() in src/net.c), a millisecond long. */
static struct net_rx pass(void) {
    struct net_rx r = {0};
    if (chip_n != 0u) {
        CHECK(net_rx(&nif, mac, &r));
    }
    waits += r.waits;
    dropped += r.dropped;
    sys_check_timeouts();
    while (session_reads && rxq != NULL) {
        uint8_t  b[512];
        uint16_t n = pbuf_copy_partial(rxq, b, sizeof b, 0);
        for (unsigned i = 0; i < n; i++) {
            t_failed += b[i] != text(read_to + i);
        }
        read_to += n;
        rxq = pbuf_free_header(rxq, n);
        tcp_recved(pcb, n);
    }
    now++;
    server_time();
    return r;
}
static void datagram_sends(void) {
    static uint8_t  f[ENC_TX_MAX];
    const uint16_t  n   = 120;
    size_t          all = ip_head(f, IP_PROTO_UDP, 8u + n, BRIDGE_IP);
    struct udp_hdr *u   = (struct udp_hdr *)(void *)(f + 34);
    *u                  = (struct udp_hdr){.src  = lwip_htons(UDP_PORT),
                                           .dest = lwip_htons(UDP_PORT),
                                           .len  = lwip_htons((u16_t)(8u + n))};
    (void)arrives(f, all, ENC_RSV_RX_OK);
}
static void quiet(void) {
    for (unsigned i = 0; i < 20000u && (chip_n != 0u || sent_n != 0u || rxq != NULL); i++) {
        (void)pass();
    }
    CHECK(chip_n == 0u && sent_n == 0u && rxq == NULL);
    CHECK_EQ(read_to, snd);
}

/* The server's messages and the datagrams come in any order while the task is in a long step. */
struct lost {
    unsigned datagrams, of, chip, again, late;
};
static struct lost bursts(unsigned commands, unsigned rounds) {
    struct lost l    = {0};
    unsigned    was  = datagrams, chip_was = chip_lost, again_was = again;
    for (unsigned k = 0; k < rounds; k++) {
        unsigned c = commands, g = 2;
        l.of += g;
        while (c + g != 0u) {
            if (rng_u32() % (c + g) < c) {
                (void)server_sends((uint16_t)(60u + rng_u32() % 200u));
                c--;
            } else {
                datagram_sends();
                g--;
            }
        }
        now += 150; /* the step goes on; shorter than the server's patience */
        uint32_t t = now;
        quiet();
        l.late = now - t > l.late ? now - t : l.late;
        now += 1000;
        quiet();
    }
    l.datagrams = l.of - (datagrams - was);
    l.chip   = chip_lost - chip_was;
    l.again  = again - again_was;
    return l;
}

static void begin(void) {
    ip4_addr_t ip = {BRIDGE_IP}, mask = {PP_HTONL(0xFFFFFF00u)}, none = {0};
    ip_addr_t  to = {.addr = SERVER_IP};
    lwip_init();
    netif_add(&nif, &ip, &mask, &none, NULL, nif_open, ethernet_input);
    netif_set_default(&nif);
    netif_set_up(&nif);
    netif_set_link_up(&nif);
    struct udp_pcb *u = udp_new();
    udp_bind(u, IP_ADDR_ANY, UDP_PORT);
    udp_recv(u, on_datagram, NULL);
    snd = una = read_to = 1000;
    pcb                 = tcp_new();
    tcp_bind(pcb, IP_ADDR_ANY, 50000);
    tcp_recv(pcb, on_recv);
    tcp_connect(pcb, &to, SERVER_PORT, on_open);
    for (unsigned i = 0; i < 100u; i++) {
        (void)pass();
    }
    CHECK(open_);
}

int main(int argc, char **argv) {
    begin();
    if (argc > 1 && strcmp(argv[1], "compare") == 0) {
        printf("%u buffers, %s\n", (unsigned)PBUF_POOL_SIZE,
               NET_RX_WAIT_PASSES ? "frames wait in the chip" : "frames are dropped");
        for (unsigned c = 0; c <= 14u; c += 2) {
            struct lost l = bursts(c, 1000);
            printf("  %2u from the server: %4u of %u datagrams lost, chip full %u, sent again %u, "
                   "all read after %u ms at most\n",
                   c, l.datagrams, l.of, l.chip, l.again, l.late);
        }
        return t_failed != 0;
    }

    /* More short messages than buffers: none is lost, and none has to be sent again. */
    for (unsigned c = 0; c <= 12u; c++) {
        struct lost l = bursts(c, 50);
        CHECK_EQ(l.datagrams, 0);
        CHECK_EQ(l.again, 0);
    }
    CHECK(waits != 0u);
    CHECK_EQ(dropped, 0);

    /* A session that does not read: frames wait, and then they are dropped, so that the one it
     * waits for can come. */
    session_reads = false;
    for (unsigned i = 0; i < PBUF_POOL_SIZE + 3u; i++) {
        CHECK(server_sends(60));
    }
    int passes = 0;
    while (chip_n != 0u && passes < 100) {
        CHECK(pass().dropped == 0u || passes + 1 > NET_RX_WAIT_PASSES);
        passes++;
    }
    CHECK(chip_n == 0u && dropped == 3u);
    CHECK(passes >= NET_RX_WAIT_PASSES && passes < NET_RX_WAIT_PASSES + 3);
    /* With none free still, the next is not waited for again. */
    datagram_sends();
    CHECK_EQ(pass().dropped, 1);
    session_reads = true;
    quiet();
    unsigned was = datagrams;
    datagram_sends();
    (void)pass();
    CHECK_EQ(datagrams, was + 1u);

    /* Bad frames are counted, give their buffer back and hold nothing up. */
    uint8_t f[100] = {0};
    for (unsigned i = 0; i < 40u; i++) {
        memcpy(f + 6, i % 4u == 3u ? mac : peer, 6);
        static const uint32_t rsv[4] = {ENC_RSV_CRC, 0, ENC_RSV_RX_OK, ENC_RSV_RX_OK};
        (void)arrives(f, 80, rsv[i % 4u]);
    }
    struct net_rx r = pass();
    CHECK_EQ(r.taken, NET_RX_PER_PASS);
    CHECK_EQ(r.crc, 4);
    CHECK_EQ(r.bad, 8);
    CHECK_EQ(r.ok, 4);
    CHECK_EQ(r.own, 4);
    quiet();
    chip[(chip_first + chip_n++) % 256u] = (typeof(chip[0])){.n = 40, .rsv = ENC_RSV_RX_OK};
    chip_used += room_of(40);
    r = pass();
    CHECK(r.runt == 1u && r.bad == 1u && r.ok == 0u);
    CHECK_EQ(bursts(12, 20).datagrams, 0); /* all buffers are back */
    printf("test_net_rx: %d checks, %d failed\n", t_checks, t_failed);
    return t_failed != 0;
}
