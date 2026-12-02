#ifndef CHBOOT_EXT_SWAP_H
#define CHBOOT_EXT_SWAP_H

#include "chboot_types.h"

#if CHBOOT_EXT_SWAP_ENCRYPT
#include "chboot_crypto.h"
#include "chboot_image.h"
#include "chboot_port.h"

#define CHBOOT_EXT_NONCE_SIZE 16U

typedef struct {
    chboot_aes_ctr_ctx_t aes;
    uint8_t iv[16];
} chboot_ext_cipher_t;

void chboot_ext_image_nonce(const chboot_image_header_t *hdr, const uint8_t *pending_nonce,
                            uint8_t nonce[CHBOOT_EXT_NONCE_SIZE]);
chboot_err_t chboot_ext_cipher_init(chboot_ext_cipher_t *cipher,
                                   const uint8_t nonce[CHBOOT_EXT_NONCE_SIZE]);
void chboot_ext_cipher_crypt(chboot_ext_cipher_t *cipher, uint32_t offset, void *data, size_t len);
void chboot_ext_cipher_clear(chboot_ext_cipher_t *cipher);
chboot_err_t chboot_ext_read_nonce(const chboot_flash_ops_t *flash, uint32_t end,
                                  uint8_t nonce[CHBOOT_EXT_NONCE_SIZE]);
chboot_err_t chboot_ext_write_nonce(const chboot_flash_ops_t *flash, uint32_t end,
                                   const uint8_t nonce[CHBOOT_EXT_NONCE_SIZE]);
chboot_err_t chboot_ext_verify_image(const chboot_flash_ops_t *flash, uint32_t offset, uint32_t size,
                                    const uint8_t nonce[CHBOOT_EXT_NONCE_SIZE],
                                    chboot_image_header_t *hdr);
#endif

#endif
