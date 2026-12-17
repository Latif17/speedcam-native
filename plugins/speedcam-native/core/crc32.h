#ifndef SPEEDCAM_CRC32_H
#define SPEEDCAM_CRC32_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* IEEE 802.3 CRC-32 (polynomial 0xEDB88320 reflected). */
uint32_t sc_crc32_update(uint32_t crc, const void *data, size_t len);
uint32_t sc_crc32(const void *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_CRC32_H */
