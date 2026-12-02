#include "ext_swap.h"

#if CHBOOT_EXT_SWAP_ENCRYPT
#include <string.h>

#include "chboot_core.h"

/* Slot 1 stores a nonce and its complement ahead of the trailer flags. */
#define EXT_NONCE_OFF_FROM_END (CHBOOT_TRAILER_TRIAL_BOOT_OFF_FROM_END + 2U * CHBOOT_EXT_NONCE_SIZE)

static void clear_bytes(void *data, size_t len)
{
    volatile uint8_t *p = data;

    while (len-- != 0U) {
        *p++ = 0U;
    }
}

void chboot_ext_image_nonce(const chboot_image_header_t *hdr, const uint8_t *pending_nonce,
                            uint8_t nonce[CHBOOT_EXT_NONCE_SIZE])
{
    static const char domain[] = "CHBoot ext swap nonce v1";
    chboot_sha256_ctx_t sha;
    uint8_t digest[32];

    chboot_sha256_init(&sha);
    chboot_sha256_update(&sha, domain, sizeof(domain) - 1U);
    chboot_sha256_update(&sha, hdr, sizeof(*hdr));
    if (pending_nonce != NULL) {
        chboot_sha256_update(&sha, pending_nonce, CHBOOT_EXT_NONCE_SIZE);
    }
    chboot_sha256_final(&sha, digest);
    memcpy(nonce, digest, CHBOOT_EXT_NONCE_SIZE);
}

chboot_err_t chboot_ext_cipher_init(chboot_ext_cipher_t *cipher,
                                   const uint8_t nonce[CHBOOT_EXT_NONCE_SIZE])
{
    static const char domain[] = "CHBoot ext swap key v1";
    chboot_sha256_ctx_t sha;
    uint8_t uid[8];
    uint8_t digest[32];
    chboot_err_t err = chboot_port_get_device_uid(uid);

    if (err != CHBOOT_OK) {
        return err;
    }
    chboot_sha256_init(&sha);
    chboot_sha256_update(&sha, domain, sizeof(domain) - 1U);
    chboot_sha256_update(&sha, g_chboot_enc_key, sizeof(g_chboot_enc_key));
    chboot_sha256_update(&sha, uid, sizeof(uid));
    chboot_sha256_update(&sha, nonce, CHBOOT_EXT_NONCE_SIZE);
    chboot_sha256_final(&sha, digest);
    memcpy(cipher->iv, digest + 16U, sizeof(cipher->iv));
    chboot_aes128_ctr_init(&cipher->aes, digest, cipher->iv);
    clear_bytes(digest, sizeof(digest));
    clear_bytes(&sha, sizeof(sha));
    return CHBOOT_OK;
}

void chboot_ext_cipher_crypt(chboot_ext_cipher_t *cipher, uint32_t offset, void *data, size_t len)
{
    chboot_aes128_ctr_seek(&cipher->aes, cipher->iv, offset);
    chboot_aes128_ctr_crypt(&cipher->aes, data, data, len);
    chboot_port_wdg_feed();
}

void chboot_ext_cipher_clear(chboot_ext_cipher_t *cipher)
{
    clear_bytes(cipher, sizeof(*cipher));
}

chboot_err_t chboot_ext_read_nonce(const chboot_flash_ops_t *flash, uint32_t end,
                                  uint8_t nonce[CHBOOT_EXT_NONCE_SIZE])
{
    uint8_t record[2U * CHBOOT_EXT_NONCE_SIZE] __attribute__((aligned(4)));
    chboot_err_t err = flash->read(flash->ctx, end - EXT_NONCE_OFF_FROM_END, record, sizeof(record));

    if (err != CHBOOT_OK) {
        return err;
    }
    for (size_t i = 0; i < CHBOOT_EXT_NONCE_SIZE; ++i) {
        if ((record[i] ^ record[i + CHBOOT_EXT_NONCE_SIZE]) != 0xFFU) {
            return CHBOOT_ERR_DECRYPT;
        }
    }
    memcpy(nonce, record, CHBOOT_EXT_NONCE_SIZE);
    return CHBOOT_OK;
}

chboot_err_t chboot_ext_write_nonce(const chboot_flash_ops_t *flash, uint32_t end,
                                   const uint8_t nonce[CHBOOT_EXT_NONCE_SIZE])
{
    uint8_t record[2U * CHBOOT_EXT_NONCE_SIZE] __attribute__((aligned(4)));

    for (size_t i = 0; i < CHBOOT_EXT_NONCE_SIZE; ++i) {
        record[i] = nonce[i];
        record[i + CHBOOT_EXT_NONCE_SIZE] = (uint8_t)~nonce[i];
    }
    chboot_port_wdg_feed();
    return flash->write(flash->ctx, end - EXT_NONCE_OFF_FROM_END, record, sizeof(record));
}
#endif
