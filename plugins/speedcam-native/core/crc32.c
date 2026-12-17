#include "crc32.h"

uint32_t sc_crc32_update(uint32_t crc, const void *data, size_t len)
{
    const uint8_t *bytes = (const uint8_t *)data;
    size_t i;
    uint32_t c = ~crc;

    if (data == NULL || len == 0u) {
        return crc;
    }

    for (i = 0; i < len; ++i) {
        uint32_t b = bytes[i];
        int bit;
        c ^= b;
        for (bit = 0; bit < 8; ++bit) {
            uint32_t mask = (uint32_t)(-(int32_t)(c & 1u));
            c = (c >> 1u) ^ (0xEDB88320u & mask);
        }
    }

    return ~c;
}

uint32_t sc_crc32(const void *data, size_t len)
{
    return sc_crc32_update(0u, data, len);
}
