/* Host test for the time limits of src/tls.c: a server that accepts the
 * connection and then says nothing must not hold it open for good. The
 * module is included whole, over a fake TCP; the handshake itself is
 * tested in test_tls_trust.c. */
#include "../../src/tls.c"

#include "test.h"

#include <stdlib.h>

/* --- Fakes ------------------------------------------------------------------ */
static TickType_t       now;
static struct tcp_pcb   the_pcb;
static tcp_connected_fn connected;
static size_t           sent;

TickType_t xTaskGetTickCount(void) {
    return now;
}
uint32_t timebase_us(void) {
    return now * 1000u;
}
size_t xPortGetFreeHeapSize(void) {
    return 0;
}
size_t xPortGetMinimumEverFreeHeapSize(void) {
    return 0;
}
void *pvPortCalloc(size_t n, size_t size) {
    return calloc(n, size);
}
void vPortFree(void *p) {
    free(p);
}
void log_printf(const char *fmt, ...) {
    (void)fmt;
}
int rng_random(void *ctx, unsigned char *out, size_t n) {
    (void)ctx;
    memset(out, 0x5a, n);
    return 0;
}
bool server_cfg_ca_der(const uint8_t **der, size_t *len) {
    (void)der;
    (void)len;
    return false;
}
struct tcp_pcb *tcp_new_ip_type(u8_t type) {
    (void)type;
    memset(&the_pcb, 0, sizeof the_pcb);
    the_pcb.snd_buf = 2048;
    return &the_pcb;
}
void tcp_arg(struct tcp_pcb *p, void *arg) {
    (void)p;
    (void)arg;
}
void tcp_recv(struct tcp_pcb *p, tcp_recv_fn f) {
    (void)p;
    (void)f;
}
void tcp_err(struct tcp_pcb *p, tcp_err_fn f) {
    (void)p;
    (void)f;
}
err_t tcp_connect(struct tcp_pcb *p, const ip_addr_t *ip, u16_t port, tcp_connected_fn f) {
    (void)p;
    (void)ip;
    (void)port;
    connected = f;
    return ERR_OK;
}
err_t tcp_write(struct tcp_pcb *p, const void *b, u16_t n, u8_t flags) {
    (void)p;
    (void)b;
    (void)flags;
    sent += n;
    return ERR_OK;
}
err_t tcp_output(struct tcp_pcb *p) {
    (void)p;
    return ERR_OK;
}
void tcp_recved(struct tcp_pcb *p, u16_t n) {
    (void)p;
    (void)n;
}
void tcp_abort(struct tcp_pcb *p) {
    (void)p;
}
err_t tcp_close(struct tcp_pcb *p) {
    (void)p;
    return ERR_OK;
}
u8_t pbuf_free(struct pbuf *p) {
    (void)p;
    return 1;
}
void pbuf_cat(struct pbuf *h, struct pbuf *t) {
    (void)h;
    (void)t;
}
u16_t pbuf_copy_partial(const struct pbuf *p, void *d, u16_t n, u16_t off) {
    (void)p;
    (void)d;
    (void)n;
    (void)off;
    return 0;
}
struct pbuf *pbuf_free_header(struct pbuf *p, u16_t n) {
    (void)n;
    return p;
}

/* --- Tests ------------------------------------------------------------------ */
static enum tls_state poll(void) {
    bool busy;
    return tls_poll(&busy);
}

/* Polled every 100 ms while it stays in s; returns how long that was. */
static TickType_t stays(enum tls_state s, TickType_t most) {
    TickType_t t0 = now;
    while (poll() == s && now - t0 < most) {
        now += 100;
    }
    return now - t0;
}

static void check_error(const char *want) {
    int code;
    CHECK(strcmp(tls_error(&code), want) == 0 && code == ERR_TIMEOUT);
}

int main(void) {
    static ip_addr_t ip;
    CHECK(
        mbedtls_ssl_config_defaults(
            &conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT)
        == 0);
    mbedtls_ssl_conf_max_tls_version(&conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_rng(&conf, rng_random, NULL);
    configured = true;

    /* The second start has the clock wrap during the handshake. */
    const TickType_t start[] = {5000u, (TickType_t)0 - 12000u};
    for (unsigned i = 0; i < 2; i++) {
        now = start[i];
        /* The server never accepts. */
        CHECK(tls_open(&ip, 443, "test.example"));
        TickType_t t = stays(TLS_CONNECTING, 100000u);
        CHECK(poll() == TLS_FAILED && t > 10000u && t <= 10200u);
        check_error("tcp connect timeout");
        tls_close();

        /* It accepts, takes our hello and says nothing. */
        now  = start[i];
        sent = 0;
        CHECK(tls_open(&ip, 443, "test.example"));
        CHECK(poll() == TLS_CONNECTING);
        now += 4000;
        CHECK_EQ(connected(NULL, &the_pcb, ERR_OK), ERR_OK);
        t = stays(TLS_HANDSHAKE, 100000u);
        CHECK(sent > 0);
        CHECK(poll() == TLS_FAILED && t > 30000u && t <= 30200u);
        check_error("handshake timeout");
        /* The session closes it and may connect again. */
        tls_close();
        CHECK(poll() == TLS_IDLE);
    }
    mbedtls_ssl_config_free(&conf);
    return TEST_REPORT("test_tls_timeout");
}
