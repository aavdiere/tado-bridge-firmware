/* What the bridge refuses from tado's cloud in tado mode (#46). See
 * cloud_guard.h. */
#include "cloud_guard.h"

#include <string.h>

/* --- 1. Firmware paths ------------------------------------------------------- */
static bool contains(const char *s, const char *sub) {
    return strstr(s, sub) != NULL;
}

static bool ends_with(const char *s, size_t n, const char *suf) {
    size_t k = strlen(suf);
    return n >= k && memcmp(s + n - k, suf, k) == 0;
}

bool cloud_guard_fw_path(const struct coap_msg *m) {
    char           p[CLOUD_GUARD_PATH_MAX];
    size_t         pos = 0, n = 0, vlen;
    unsigned       num = 0;
    const uint8_t *val;
    bool           any = false;
    while (coap_next_option(m, &pos, &num, &val, &vlen)) {
        if (num != COAP_OPT_URI_PATH) {
            continue;
        }
        /* '/' before every segment but the first, the segment, the NUL. */
        size_t need = (any ? 1u : 0u) + vlen + 1u;
        if (need > sizeof p - n) {
            return true; /* too long to check: refused */
        }
        if (any) {
            p[n++] = '/';
        }
        for (size_t i = 0; i < vlen; i++) {
            /* A NUL inside a segment would end the string early and hide
             * the rest from the tests below. */
            p[n++] = val[i] != 0u ? (char)val[i] : '?';
        }
        any = true;
    }
    if (!any) {
        return false;
    }
    p[n] = '\0';
    if (contains(p, "fw/state")) {
        return false;
    }
    return strcmp(p, "fw") == 0 || strcmp(p, "d/fw") == 0 || ends_with(p, n, "/fw")
           || contains(p, "/fw/") || contains(p, "fw/rq") || strncmp(p, "fw/", 3) == 0;
}

/* --- 3. Certificate expiry ---------------------------------------------------- */
/* Days from 1970-01-01 to a civil date (proleptic Gregorian), H. Hinnant's
 * days_from_civil; the inverse of civil() in src/session.c. */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2u ? 1 : 0;
    int64_t  era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (m > 2u ? m - 3u : m + 9u) + 2u) / 5u + d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

bool cloud_guard_expired(
    int year, int mon, int day, int hour, int min, int sec, uint32_t now_unix) {
    static const unsigned char mdays[12] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (year < 1970 || year > 9999 || mon < 1 || mon > 12 || day < 1 || day > mdays[mon - 1]
        || hour < 0 || hour > 23 || min < 0 || min > 59 || sec < 0 || sec > 59) {
        return true;
    }
    int64_t t =
        days_from_civil(year, (unsigned)mon, (unsigned)day) * 86400 + hour * 3600 + min * 60 + sec;
    /* RFC 5280 4.1.2.5: the certificate is valid up to and including
     * notAfter. */
    return t < (int64_t)now_unix;
}
