#ifndef CRC32_H
#define CRC32_H

/* CRC-32 (IEEE 802.3, reflected, as zlib): the records' check
 * (store_crc32(), src/store.h) and the relay's duplicate check
 * (src/relay.h). Bitwise, so no table takes flash or RAM; the callers check
 * a few hundred bytes at a time. */

#include <stddef.h>
#include <stdint.h>

static inline uint32_t crc32_ieee(const uint8_t *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (unsigned b = 0; b < 8; b++) {
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        }
    }
    return ~c;
}

#endif
