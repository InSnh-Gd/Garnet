/*
 * garnet_crc.h - Clean-room standalone IEEE 802.3 CRC32 compatibility header.
 */
#ifndef GARNET_CRC_H
#define GARNET_CRC_H

#include <stddef.h>
#include <stdint.h>

static inline uint32_t rdna4crc32(uint32_t crc, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c = ~crc;
    for (size_t i = 0u; i < len; ++i) {
        c ^= p[i];
        for (int b = 0; b < 8; ++b) {
            c = (c >> 1u) ^ (0xEDB88320u & (uint32_t)-(int32_t)(c & 1u));
        }
    }
    return ~c;
}

#endif /* GARNET_CRC_H */
