#ifndef SERVER_CFG_H
#define SERVER_CFG_H

/* The server the session connects to (#93, docs/design.md "Server record
 * (#93)"): host, port and the trust anchor of its certificate.
 *
 * Tanoclo mode (the default build): from the server record in external
 * flash (src/store.h, written by tools/server/provision.sh over SWD), read
 * once at boot by the radio task (it owns SPI1), then fixed. Precedence:
 *   - a valid record: its host, port and CA (DER); the build values are
 *     not used, a CA built in included;
 *   - no record at all (both slots' headers erased: never provisioned,
 *     or erased with tools/server/provision.sh --erase): the build values
 *     NET_SERVER_HOST, NET_SERVER_PORT and SERVER_CA_PEM
 *     (config/local.cmake), so bench builds keep working; the release
 *     image has no CA built in and then does not connect;
 *   - anything else (a damaged record, one of an unknown version, other
 *     data in the sectors, contents refused), or flash not usable: no
 *     server, the session does not connect (fail closed: never another
 *     server than the one provisioned).
 * Tado mode (SERVER_MODE=tado): the record is not read; host and port are
 * fixed to ingress.tado.com:443 and the CA is tado's pinned root
 * (cmake/CMakeLists.txt), as before #93.
 *
 * Nothing here is secret: the host is logged, the CA is a public
 * certificate. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum server_cfg_src {
    SERVER_CFG_PENDING, /* the radio task has not read the record yet */
    SERVER_CFG_RECORD,  /* the server record */
    SERVER_CFG_BUILD,   /* the build values (no record, or tado mode) */
    SERVER_CFG_NONE,    /* refused record or flash not usable: no server */
};

/* Radio task, once, after flash_boot() and before identity_boot(), so a
 * task that has seen the identity verdict also sees this one. */
void server_cfg_boot(bool flash_ok);

/* Any task (release/acquire, as identity_state()). Once it is not
 * SERVER_CFG_PENDING it never changes again. */
enum server_cfg_src server_cfg_src(void);

/* The host name or address to resolve and to check the certificate's
 * subjectAltName against, and the port. Only once server_cfg_src() is
 * SERVER_CFG_RECORD or SERVER_CFG_BUILD; otherwise the build values (never
 * NULL), which the session then does not use. */
const char *server_cfg_host(void);
uint16_t    server_cfg_port(void);

/* The record's CA, one certificate in DER: true and *der, *len set with
 * SERVER_CFG_RECORD; false otherwise (the caller takes the CA built in, if
 * any). */
bool server_cfg_ca_der(const uint8_t **der, size_t *len);

#endif
