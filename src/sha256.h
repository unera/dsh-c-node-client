/**
 * SHA-256, streaming, C11, no dependencies.
 *
 * The algorithm is small and fixed (FIPS 180-4); it is here rather than in a
 * library so that the client keeps zero deps on every platform and the memory
 * stays in the caller's arena (the state is a plain struct).
 */
#ifndef CDSHNC_SHA256_H
#define CDSHNC_SHA256_H

#include <stddef.h>
#include <stdint.h>

typedef struct sha256 {
  uint32_t state[8];
  uint64_t bitlen;
  unsigned char buf[64];
  size_t buflen;
} sha256_t;

void sha256_init(sha256_t *ctx);
void sha256_update(sha256_t *ctx, const void *data, size_t len);
void sha256_final(sha256_t *ctx, unsigned char out[32]);
/** Lowercase hex of 32 bytes; `out` must hold 65 bytes. */
void sha256_hex(const unsigned char digest[32], char *out);

#endif
