/* The server's control requests for the bridge itself (#59). See
 * bridge_cmd.h. */
#include "bridge_cmd.h"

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
        return BRIDGE_CMD_RFKEY;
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
        case BRIDGE_CMD_METHOD:
            return COAP_CODE(4, 5);
        default:
            return 0u;
    }
}
