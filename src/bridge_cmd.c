/* The server's control requests for the bridge itself (#59). See
 * bridge_cmd.h. */
#include "bridge_cmd.h"

#include "mbedtls/platform_util.h"

enum bridge_cmd bridge_cmd_of(const struct coap_msg *m) {
    if (coap_path_is(m, "d/identify")) {
        return m->code == COAP_PUT ? BRIDGE_CMD_IDENTIFY : BRIDGE_CMD_METHOD;
    }
    if (coap_path_is(m, "d/reboot")) {
        return m->code == COAP_POST ? BRIDGE_CMD_REBOOT : BRIDGE_CMD_METHOD;
    }
    if (coap_path_is(m, "d/info")) {
        return BRIDGE_CMD_INFO;
    }
    if (coap_path_is(m, "d/rfkey")) {
        return m->code == COAP_GET ? BRIDGE_CMD_RFKEY : BRIDGE_CMD_METHOD;
    }
    return BRIDGE_CMD_NONE;
}

uint8_t bridge_cmd_code(enum bridge_cmd c) {
    switch (c) {
        case BRIDGE_CMD_IDENTIFY:
        case BRIDGE_CMD_REBOOT:
            return COAP_CHANGED;
        case BRIDGE_CMD_INFO:
            return COAP_NOT_FOUND;
        case BRIDGE_CMD_RFKEY:
            return COAP_CONTENT;
        case BRIDGE_CMD_METHOD:
            return COAP_CODE(4, 5);
        default:
            return 0u;
    }
}

size_t
bridge_cmd_rfkey_reply(const struct coap_msg *req, const uint8_t *key, uint8_t *buf, size_t cap) {
    if (key == NULL) {
        return coap_reply(req, COAP_NOT_FOUND, buf, cap);
    }
    uint8_t p[3u + BRIDGE_CMD_KEY_LEN];
    size_t  pl = 0;
    size_t  n  = 0;
    if (tlv_put(p, sizeof p, &pl, BRIDGE_CMD_FID_RFKEY, key, BRIDGE_CMD_KEY_LEN)) {
        n = coap_reply_payload(req, COAP_CONTENT, p, pl, buf, cap);
    }
    mbedtls_platform_zeroize(p, sizeof p);
    if (n == 0u) {
        mbedtls_platform_zeroize(buf, cap);
    }
    return n;
}
