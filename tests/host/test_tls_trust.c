/* Which server certificates the firmware's TLS accepts, with the trust
 * anchor of a server record: a TLS 1.2 handshake in memory between the
 * firmware's client settings and a test server, both on vendor/mbedtls
 * built with src/tado_mbedtls_config.h (tests/host/mbedtls_tls_config.h).
 *
 * The client makes the calls src/tls.c makes: tls_setup() (the trust
 * anchor parsed from DER as the server record holds it, VERIFY_REQUIRED,
 * the anchor as the only CA, TLS 1.2 only, max_fragment_length 2048) and
 * tls_open() (mbedtls_ssl_set_hostname() with the record's host string).
 *
 * The certificates come from test_tls_trust.sh, made with the step-3
 * recipe of docs/install.md and variants of it: <dir>/<name>.pem (the
 * chain the server sends), <name>.key, <name>.der (the same certificate
 * as a trust anchor). Usage: test_tls_trust <dir> */
#include "mbedtls/error.h"
#include "mbedtls/oid.h"
#include "mbedtls/pk.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#include "test.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* src/tado_mbedtls_config.h routes mbedTLS's allocations here (src/tls.c
 * has the firmware's). */
void *tls_calloc(size_t n, size_t size) { return calloc(n, size); }
void  tls_free(void *p) { free(p); }

static const char *dir;

/* --- Files ---------------------------------------------------------------- */
/* The whole file plus a NUL (PEM parsing wants the NUL counted). */
static unsigned char *load(const char *name, size_t *len) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        printf("FAIL test_tls_trust: %s missing\n", path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *b = calloc((size_t)n + 1, 1);
    if (b == NULL || fread(b, 1, (size_t)n, f) != (size_t)n) {
        printf("FAIL test_tls_trust: cannot read %s\n", path);
        exit(1);
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

/* --- Random numbers: deterministic, enough for a test ---------------------- */
static int test_rng(void *ctx, unsigned char *out, size_t n) {
    uint64_t *s = ctx;
    for (size_t i = 0; i < n; i++) {
        *s ^= *s << 13;
        *s ^= *s >> 7;
        *s ^= *s << 17;
        out[i] = (unsigned char)(*s >> 32);
    }
    return 0;
}

/* --- Two byte pipes between client and server ------------------------------ */
typedef struct {
    unsigned char buf[65536];
    size_t        len;
} pipe_t;

/* One end of the connection: writes to out, reads from in. */
typedef struct {
    pipe_t *out, *in;
} end_t;

static int pipe_send(void *ctx, const unsigned char *b, size_t n) {
    pipe_t *p = ((end_t *)ctx)->out;
    if (n > sizeof p->buf - p->len) {
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    memcpy(p->buf + p->len, b, n);
    p->len += n;
    return (int)n;
}

static int pipe_recv(void *ctx, unsigned char *b, size_t n) {
    pipe_t *p = ((end_t *)ctx)->in;
    if (p->len == 0) {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }
    if (n > p->len) {
        n = p->len;
    }
    memcpy(b, p->buf, n);
    memmove(p->buf, p->buf + n, p->len - n);
    p->len -= n;
    return (int)n;
}

static pipe_t to_client, to_server;
static end_t  client_end = {&to_server, &to_client};
static end_t  server_end = {&to_client, &to_server};

typedef struct {
    int      ret;   /* the client's handshake result: 0 or an mbedTLS error */
    uint32_t flags; /* mbedtls_ssl_get_verify_result() */
} result_t;

/* One handshake: the server sends <chain>.pem with <chain>.key; the client
 * trusts <anchor>.der only and checks <host>. */
static result_t handshake(const char *chain, const char *anchor, const char *host) {
    char     name[128];
    size_t   len;
    uint64_t cli_seed = 0x9e3779b97f4a7c15u, srv_seed = 0xd1b54a32d192ed03u;
    result_t r        = {-1, 0};

    /* Server: tanoclo's part, as Node's TLS server plays it. */
    mbedtls_x509_crt   srv_chain;
    mbedtls_pk_context srv_key;
    mbedtls_ssl_config srv_conf;
    mbedtls_ssl_context srv;
    mbedtls_x509_crt_init(&srv_chain);
    mbedtls_pk_init(&srv_key);
    mbedtls_ssl_config_init(&srv_conf);
    mbedtls_ssl_init(&srv);
    snprintf(name, sizeof name, "%s.pem", chain);
    unsigned char *pem = load(name, &len);
    CHECK_EQ(mbedtls_x509_crt_parse(&srv_chain, pem, len + 1), 0);
    free(pem);
    snprintf(name, sizeof name, "%s.key", chain);
    unsigned char *key = load(name, &len);
    CHECK_EQ(mbedtls_pk_parse_key(&srv_key, key, len + 1, NULL, 0, test_rng, &srv_seed), 0);
    free(key);
    CHECK_EQ(mbedtls_ssl_config_defaults(&srv_conf, MBEDTLS_SSL_IS_SERVER,
                                         MBEDTLS_SSL_TRANSPORT_STREAM,
                                         MBEDTLS_SSL_PRESET_DEFAULT),
             0);
    mbedtls_ssl_conf_rng(&srv_conf, test_rng, &srv_seed);
    CHECK_EQ(mbedtls_ssl_conf_own_cert(&srv_conf, &srv_chain, &srv_key), 0);
    CHECK_EQ(mbedtls_ssl_setup(&srv, &srv_conf), 0);
    mbedtls_ssl_set_bio(&srv, &server_end, pipe_send, pipe_recv, NULL);

    /* Client: src/tls.c tls_setup() and tls_open(). */
    mbedtls_x509_crt    ca;
    mbedtls_ssl_config  conf;
    mbedtls_ssl_context ssl;
    mbedtls_x509_crt_init(&ca);
    mbedtls_ssl_config_init(&conf);
    mbedtls_ssl_init(&ssl);
    snprintf(name, sizeof name, "%s.der", anchor);
    unsigned char *der = load(name, &len);
    CHECK_EQ(mbedtls_x509_crt_parse_der(&ca, der, len), 0); /* src/tls.c ca_parse() */
    free(der);
    CHECK_EQ(mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT,
                                         MBEDTLS_SSL_TRANSPORT_STREAM,
                                         MBEDTLS_SSL_PRESET_DEFAULT),
             0);
    mbedtls_ssl_conf_min_tls_version(&conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_max_tls_version(&conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&conf, &ca, NULL);
    mbedtls_ssl_conf_rng(&conf, test_rng, &cli_seed);
    CHECK_EQ(mbedtls_ssl_conf_max_frag_len(&conf, MBEDTLS_SSL_MAX_FRAG_LEN_2048), 0);
    CHECK_EQ(mbedtls_ssl_setup(&ssl, &conf), 0);
    CHECK_EQ(mbedtls_ssl_set_hostname(&ssl, host), 0);
    mbedtls_ssl_set_bio(&ssl, &client_end, pipe_send, pipe_recv, NULL);
    to_client.len = to_server.len = 0;

    int cli_ret = MBEDTLS_ERR_SSL_WANT_READ, srv_ret = MBEDTLS_ERR_SSL_WANT_READ;
    for (int i = 0; i < 100; i++) {
        if (cli_ret == MBEDTLS_ERR_SSL_WANT_READ || cli_ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            cli_ret = mbedtls_ssl_handshake(&ssl);
        }
        if (srv_ret == MBEDTLS_ERR_SSL_WANT_READ || srv_ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            srv_ret = mbedtls_ssl_handshake(&srv);
        }
        bool cli_busy = cli_ret == MBEDTLS_ERR_SSL_WANT_READ || cli_ret == MBEDTLS_ERR_SSL_WANT_WRITE;
        if (!cli_busy) {
            break; /* the client's verdict is what the test looks at */
        }
    }
    r.ret   = cli_ret;
    r.flags = mbedtls_ssl_get_verify_result(&ssl);

    mbedtls_ssl_free(&ssl);
    mbedtls_ssl_config_free(&conf);
    mbedtls_x509_crt_free(&ca);
    mbedtls_ssl_free(&srv);
    mbedtls_ssl_config_free(&srv_conf);
    mbedtls_pk_free(&srv_key);
    mbedtls_x509_crt_free(&srv_chain);
    return r;
}

static void show(const char *what, result_t r) {
    char err[96] = "";
    if (r.ret != 0) {
        snprintf(err, sizeof err, "-0x%04x", (unsigned)-r.ret);
    }
    printf("  %-62s %s%s flags %08lx\n", what, r.ret == 0 ? "accepted" : "refused ", err,
           (unsigned long)r.flags);
}

static void accepted(const char *what, const char *chain, const char *anchor, const char *host) {
    result_t r = handshake(chain, anchor, host);
    show(what, r);
    CHECK_EQ(r.ret, 0);
    CHECK_EQ(r.flags, 0);
}

static void refused(const char *what, const char *chain, const char *anchor, const char *host,
                    uint32_t flag) {
    result_t r = handshake(chain, anchor, host);
    show(what, r);
    CHECK(r.ret != 0);
    CHECK(r.flags != UINT32_MAX); /* the client did check the certificate */
    CHECK((r.flags & flag) == flag);
}

/* The usage checks the client makes on the server certificate after the
 * chain (ssl_tls.c:10027-10035 -> mbedtls_ssl_check_cert_usage(),
 * ssl_tls.c:9811-9891), for the ECDHE-ECDSA suite: keyUsage, if present,
 * must allow digitalSignature; extendedKeyUsage, if present, must allow
 * serverAuth. Checked here with the same functions directly, because an
 * mbedTLS server refuses to send such a certificate in the first place
 * (ssl_tls12_server.c:758); Node's would send it. Also: the chain alone
 * (with the certificate as its own anchor) passes. Returns whether the
 * usage allows a TLS 1.2 ECDHE-ECDSA server. */
static bool usage_ok(const char *name) {
    char   file[128];
    size_t len;
    snprintf(file, sizeof file, "%s.der", name);
    unsigned char   *der = load(file, &len);
    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    CHECK_EQ(mbedtls_x509_crt_parse_der(&crt, der, len), 0);
    free(der);
    uint32_t flags = 0;
    CHECK_EQ(mbedtls_x509_crt_verify(&crt, &crt, NULL, "192.168.1.10", &flags, NULL, NULL), 0);
    CHECK_EQ(flags, 0);
    bool ok = mbedtls_x509_crt_check_key_usage(&crt, MBEDTLS_X509_KU_DIGITAL_SIGNATURE) == 0
              && mbedtls_x509_crt_check_extended_key_usage(
                     &crt, MBEDTLS_OID_SERVER_AUTH, MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH))
                     == 0;
    mbedtls_x509_crt_free(&crt);
    printf("  %-62s %s\n", name, ok ? "usage ok" : "usage refused");
    return ok;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <certificate dir>\n", argv[0]);
        return 2;
    }
    dir = argv[1];
    const char *ip = "192.168.1.10"; /* the address the recipe was run with */

    printf("test_tls_trust: firmware TLS against a self-signed server certificate\n");
    /* The step-3 recipe: self-signed, CA:FALSE, keyUsage digitalSignature,
     * serverAuth, SAN IP. Trusted as an end-entity certificate that is
     * byte for byte in the trust list (x509_crt.c:2448-2470, 2595-2599);
     * no CA bit and no keyCertSign needed. */
    accepted("recipe cert, anchor = itself, host = its IP", "self", "self", ip);
    /* A certificate with the same subject, SAN and recipe, other key. */
    refused("other self-signed cert (same subject and SAN)", "self", "other", ip,
            MBEDTLS_X509_BADCERT_NOT_TRUSTED);
    refused("the other one served, anchor = recipe cert", "other", "self", ip,
            MBEDTLS_X509_BADCERT_NOT_TRUSTED);
    /* The name check (x509_crt.c:2992-3016, 2912-2932): the host string
     * against the iPAddress SAN, parsed by mbedTLS's own inet_pton. */
    refused("recipe cert, host = another IP", "self", "self", "192.168.1.11",
            MBEDTLS_X509_BADCERT_CN_MISMATCH);
    refused("recipe cert, host = a prefix of its IP", "self", "self", "192.168.1.1",
            MBEDTLS_X509_BADCERT_CN_MISMATCH);
    refused("recipe cert, host = a DNS name", "self", "self", "tanoclo.lan",
            MBEDTLS_X509_BADCERT_CN_MISMATCH);
    refused("cert with SAN IP .11, anchor = itself, host .10", "wrongip", "wrongip", ip,
            MBEDTLS_X509_BADCERT_CN_MISMATCH);
    accepted("cert with SAN IP .11, anchor = itself, host .11", "wrongip", "wrongip",
             "192.168.1.11");
    /* CA:FALSE keeps the anchor to itself: a certificate signed with the
     * recipe's key is not trusted (x509_crt.c:2196-2207). */
    refused("cert issued with the recipe cert's key", "issued", "self", ip,
            MBEDTLS_X509_BADCERT_NOT_TRUSTED);

    /* Variants of the recipe. openssl's default self-signed extensions
     * (CA:TRUE, no keyUsage) also work: the same end-entity path. */
    accepted("self-signed with CA:TRUE, no keyUsage", "catrue", "catrue", ip);
    /* keyUsage and extendedKeyUsage (usage_ok()): the recipe's pass; a
     * keyUsage without digitalSignature (the server's ECDHE signature
     * needs it) or an extendedKeyUsage without serverAuth fails, whatever
     * the trust path. */
    CHECK(usage_ok("self"));
    CHECK(usage_ok("catrue"));
    CHECK(!usage_ok("kucertsign"));
    CHECK(!usage_ok("ekuclient"));

    /* A chain: leaf signed by an intermediate, signed by a root; the
     * server sends leaf and intermediate. The last certificate the server
     * sends (the intermediate) as the anchor is trusted although it is
     * not self-signed (x509_crt.c:2185-2213, 2581-2584, 2688); the root works
     * too (the bench's setup, docs/test-bench.md "Bench certificate"). */
    accepted("chain leaf+intermediate, anchor = intermediate", "chain", "inter", ip);
    accepted("chain leaf+intermediate, anchor = root", "chain", "root", ip);
    refused("chain leaf+intermediate, anchor = recipe cert", "chain", "self", ip,
            MBEDTLS_X509_BADCERT_NOT_TRUSTED);
    refused("chain leaf+intermediate, anchor = leaf", "chain", "leaf", ip,
            MBEDTLS_X509_BADCERT_NOT_TRUSTED);

    return TEST_REPORT("test_tls_trust");
}
