#ifndef CHBOOT_ECC256_H
#define CHBOOT_ECC256_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Optional callback after every eight ladder or inversion iterations. */
typedef void (*chboot_ecc_progress_cb_t)(void);

int chboot_ecdsa_p256_verify_ex(const uint8_t pubkey[64], const uint8_t hash[32],
                                const uint8_t sig[64], chboot_ecc_progress_cb_t progress);
int chboot_ecies_p256_derive_key_ex(const uint8_t privkey[32], const uint8_t ephem_pubkey[64],
                                   const uint8_t salt_iv[16], uint8_t out_aes_key[16],
                                   chboot_ecc_progress_cb_t progress);

#ifdef __cplusplus
}
#endif

#endif
