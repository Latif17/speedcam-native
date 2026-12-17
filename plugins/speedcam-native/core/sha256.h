#ifndef SPEEDCAM_SHA256_H
#define SPEEDCAM_SHA256_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t data[64];
    size_t datalen;
} ScSha256Ctx;

void sc_sha256_init(ScSha256Ctx *ctx);
void sc_sha256_update(ScSha256Ctx *ctx, const void *data, size_t len);
void sc_sha256_final(ScSha256Ctx *ctx, uint8_t out_hash[32]);
void sc_sha256(const void *data, size_t len, uint8_t out_hash[32]);

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_SHA256_H */
