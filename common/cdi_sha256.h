#pragma once
#include <stddef.h>
#include <stdint.h>

/* Full byte identity of a module, independent of its load address. */
void cdi_sha256(const uint8_t *data, size_t size, uint8_t digest[32]);
/* Stream a file without allocating its contents. Returns 1 on success. */
int cdi_sha256_file(const char *path, uint8_t digest[32]);

/* Streaming form for inputs that are read piecewise, such as the raw sector
 * stream of a mounted disc image. Chunk boundaries do not affect the digest. */
typedef struct CdiSha256 {
    uint32_t h[8];
    uint8_t buffer[64];
    size_t used;
    uint64_t total;
} CdiSha256;
void cdi_sha256_init(CdiSha256 *ctx);
void cdi_sha256_update(CdiSha256 *ctx, const void *data, size_t size);
void cdi_sha256_final(CdiSha256 *ctx, uint8_t digest[32]);
