#ifndef CHBOOT_CRYPTO_H
#define CHBOOT_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __has_include
#if __has_include("chboot_config.h")
#include "chboot_config.h"
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

uint32_t chboot_crc32_init(void);
uint32_t chboot_crc32_update(uint32_t state, const void *data, size_t len);
uint32_t chboot_crc32_final(uint32_t state);
uint32_t chboot_crc32(const void *data, size_t len);

typedef struct {
    uint32_t state[8];
    uint64_t bitcount;
    uint8_t buffer[64];
} chboot_sha256_ctx_t;

void chboot_sha256_init(chboot_sha256_ctx_t *ctx);
void chboot_sha256_update(chboot_sha256_ctx_t *ctx, const void *data, size_t len);
void chboot_sha256_final(chboot_sha256_ctx_t *ctx, uint8_t digest[32]);
void chboot_sha256(const void *data, size_t len, uint8_t digest[32]);
void chboot_hmac_sha256(const uint8_t *key, size_t key_len, const void *data,
                        size_t data_len, uint8_t mac[32]);
int chboot_hkdf_sha256(const uint8_t *ikm, size_t ikm_len, const uint8_t *salt,
                      size_t salt_len, const uint8_t *info, size_t info_len,
                      uint8_t *okm, size_t okm_len);

typedef struct {
    uint8_t key[16];
    uint32_t rk[44];
    uint8_t counter[16];
    uint8_t keystream[16];
    uint8_t ks_pos;
} chboot_aes_ctr_ctx_t;

int chboot_port_hw_aes128_ecb(const uint8_t key[16], const uint8_t in[16],
                             uint8_t out[16]);
void chboot_aes128_ctr_init(chboot_aes_ctr_ctx_t *ctx, const uint8_t key[16],
                           const uint8_t iv[16]);
void chboot_aes128_ctr_seek(chboot_aes_ctr_ctx_t *ctx, const uint8_t iv[16],
                           uint32_t byte_offset);
void chboot_aes128_ctr_crypt(chboot_aes_ctr_ctx_t *ctx, const uint8_t *in,
                            uint8_t *out, size_t len);

/* P-256 integers use 32-byte big-endian encoding. */
int chboot_ecdsa_p256_verify(const uint8_t pubkey[64], const uint8_t hash[32],
                             const uint8_t sig[64]);
int chboot_ecies_p256_derive_key(const uint8_t privkey[32],
                               const uint8_t ephem_pubkey[64],
                               const uint8_t salt_iv[16], uint8_t out_aes_key[16]);
int chboot_crypto_memequal(const void *a, const void *b, size_t len);

#ifdef __cplusplus
}
#endif

#endif
