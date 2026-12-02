#include <string.h>

#include "chboot_config.h"
#include "chboot_core.h"
#include "chboot_crypto.h"
#include "chboot_ecc256.h"
#include "chboot_port.h"
#include "chboot_types.h"
#include "ext_swap.h"

chboot_err_t chboot_check_board_image(const chboot_image_header_t *hdr);

#define ENCRYPT_FLAGS (CHBOOT_IMG_FLAG_ENCRYPTED_PSK | CHBOOT_IMG_FLAG_ENCRYPTED_ECIES)
#define COMPRESS_FLAGS (CHBOOT_IMG_FLAG_COMPRESSED_LZ4 | CHBOOT_IMG_FLAG_COMPRESSED_LZMA)
#define CONTAINER_FLAGS (CHBOOT_IMG_FLAG_CONTAINER | ENCRYPT_FLAGS | COMPRESS_FLAGS)
#define OUTER_DEFER_SIGNATURE (CHBOOT_TRANS_USB_ENABLE && CHBOOT_TRANS_USB_CLASS != 0 && \
                               CHBOOT_VERIFY_MODE == CHBOOT_VERIFY_ECDSA_P256)

enum {
    OUTER_CRC = 1U,
    OUTER_SHA = 2U,
    OUTER_SIG = 4U
};

static struct {
    chboot_sha256_ctx_t sha;
    uint32_t crc;
    uint32_t payload_left;
    uint32_t tlv_left;
    uint16_t tlv_size;
    uint16_t value_left;
    uint8_t header[4];
#if OUTER_DEFER_SIGNATURE
    uint8_t value[32];
    uint8_t signature[64];
#else
    uint8_t value[64];
#endif
    uint8_t digest[32];
    uint8_t header_used;
    uint8_t value_used;
    uint8_t tag;
    uint8_t seen;
    uint8_t required;
    bool info_seen;
#if OUTER_DEFER_SIGNATURE
    bool defer_signature;
#endif
} outer;

static chboot_image_header_t slot_hdr __attribute__((aligned(16)));
static chboot_image_header_t container_hdr __attribute__((aligned(16)));
static uint8_t verify_buf[256] __attribute__((aligned(16)));
static bool slot_hook_active;

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | (uint16_t)p[1] << 8);
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

chboot_err_t chboot_check_slot(const chboot_flash_ops_t *flash, uint32_t offset, uint32_t size)
{
    if (flash == NULL || flash->read == NULL) {
        return CHBOOT_ERR_FLASH;
    }
    if (offset > flash->size || size > flash->size - offset ||
        flash->sector_size < CHBOOT_TRAILER_TRIAL_BOOT_OFF_FROM_END ||
        flash->sector_size > size || size - flash->sector_size < CHBOOT_HEADER_SIZE ||
        (offset % flash->sector_size) != 0U || (size % flash->sector_size) != 0U) {
        return CHBOOT_ERR_SIZE;
    }
    return CHBOOT_OK;
}

chboot_err_t chboot_check_image_header(const chboot_image_header_t *hdr)
{
    uint32_t flags = hdr->flags;

    if (hdr->magic != CHBOOT_IMAGE_MAGIC) {
        return CHBOOT_ERR_MAGIC;
    }
    if (hdr->hdr_size != CHBOOT_HEADER_SIZE || hdr->hdr_version != CHBOOT_HEADER_VERSION ||
        hdr->hdr_crc32 != chboot_crc32(hdr, offsetof(chboot_image_header_t, hdr_crc32))) {
        return CHBOOT_ERR_VERIFY;
    }
    if (hdr->mcu_id != CHBOOT_MCU_ID) {
        return CHBOOT_ERR_MCU_MISMATCH;
    }
    if (hdr->product_id != CHBOOT_PRODUCT_ID) {
        return CHBOOT_ERR_PRODUCT_MISMATCH;
    }
    if (hdr->raw_size == 0U || hdr->payload_size == 0U) {
        return CHBOOT_ERR_SIZE;
    }
    if (hdr->load_addr < CHBOOT_APP_LOAD_ADDR || (hdr->load_addr & 1U) != 0U ||
        hdr->load_addr - CHBOOT_APP_LOAD_ADDR >= hdr->raw_size) {
        return CHBOOT_ERR_VERIFY;
    }
    if ((flags & CHBOOT_IMG_FLAG_CONTAINER) == 0U) {
        if ((flags & CONTAINER_FLAGS) != 0U ||
            hdr->payload_size != hdr->raw_size || hdr->tlv_tot_size != 0U) {
            return CHBOOT_ERR_VERIFY;
        }
    } else {
        if ((flags & ENCRYPT_FLAGS) == ENCRYPT_FLAGS ||
            (flags & COMPRESS_FLAGS) == COMPRESS_FLAGS) {
            return CHBOOT_ERR_VERIFY;
        }
        if (((flags & CHBOOT_IMG_FLAG_ENCRYPTED_PSK) != 0U &&
             CHBOOT_ENCRYPT_MODE != CHBOOT_ENC_AES128_PSK) ||
            ((flags & CHBOOT_IMG_FLAG_ENCRYPTED_ECIES) != 0U &&
             CHBOOT_ENCRYPT_MODE != CHBOOT_ENC_ECIES_P256)) {
            return CHBOOT_ERR_UNSUPPORTED;
        }
        if (hdr->tlv_tot_size < sizeof(chboot_tlv_info_t) || hdr->tlv_tot_size > UINT16_MAX ||
            ((flags & COMPRESS_FLAGS) == 0U && hdr->payload_size != hdr->raw_size)) {
            return CHBOOT_ERR_SIZE;
        }
    }
    return CHBOOT_OK;
}

void chboot_normalize_image_header(chboot_image_header_t *hdr)
{
    hdr->flags &= ~CONTAINER_FLAGS;
    hdr->payload_size = hdr->raw_size;
    hdr->tlv_tot_size = 0U;
    hdr->hdr_crc32 = chboot_crc32(hdr, offsetof(chboot_image_header_t, hdr_crc32));
}

chboot_err_t chboot_verify_raw_signature(const chboot_image_header_t *hdr, const uint8_t digest[32])
{
#if CHBOOT_VERIFY_MODE == CHBOOT_VERIFY_ECDSA_P256
    const uint8_t *bytes = (const uint8_t *)hdr;
    uint8_t message[80];
    uint8_t sig_digest[32];
    int ret;

    memcpy(message, bytes, offsetof(chboot_image_header_t, raw_sha256));
    memset(message + offsetof(chboot_image_header_t, flags), 0, sizeof(hdr->flags));
    memcpy(message + offsetof(chboot_image_header_t, payload_size),
           bytes + offsetof(chboot_image_header_t, raw_size), sizeof(hdr->raw_size));
    memset(message + offsetof(chboot_image_header_t, tlv_tot_size), 0, sizeof(hdr->tlv_tot_size));
    memcpy(message + offsetof(chboot_image_header_t, raw_sha256), digest, 32U);
    chboot_sha256(message, sizeof(message), sig_digest);
    chboot_port_service();
    ret = chboot_ecdsa_p256_verify_ex(g_chboot_sign_pubkey, sig_digest, hdr->raw_ecdsa_sig,
                                      chboot_port_service);
    chboot_port_service();
    return (chboot_err_t)ret;
#else
    (void)hdr;
    (void)digest;
    return CHBOOT_OK;
#endif
}

chboot_err_t chboot_verify_raw_digest(const chboot_image_header_t *hdr, uint32_t crc,
                                     const uint8_t digest[32])
{
    if ((CHBOOT_VERIFY_MODE == CHBOOT_VERIFY_CRC32 || (hdr->flags & CHBOOT_IMG_FLAG_HAS_CRC32) != 0U) &&
        crc != hdr->raw_crc32) {
        return CHBOOT_ERR_VERIFY;
    }
    if ((CHBOOT_VERIFY_MODE >= CHBOOT_VERIFY_SHA256 || (hdr->flags & CHBOOT_IMG_FLAG_HAS_SHA256) != 0U) &&
        !chboot_crypto_memequal(digest, hdr->raw_sha256, sizeof(hdr->raw_sha256))) {
        return CHBOOT_ERR_VERIFY;
    }
    return chboot_verify_raw_signature(hdr, digest);
}

void chboot_outer_begin(const chboot_image_header_t *hdr, bool defer_signature)
{
    memset(&outer, 0, sizeof(outer));
#if OUTER_DEFER_SIGNATURE
    outer.defer_signature = defer_signature;
#else
    (void)defer_signature;
#endif
    outer.payload_left = hdr->payload_size;
    outer.tlv_size = (uint16_t)hdr->tlv_tot_size;
    outer.tlv_left = hdr->tlv_tot_size;
    if (CHBOOT_VERIFY_MODE == CHBOOT_VERIFY_CRC32 || (hdr->flags & CHBOOT_IMG_FLAG_HAS_CRC32) != 0U) {
        outer.required |= OUTER_CRC;
    }
    if (CHBOOT_VERIFY_MODE >= CHBOOT_VERIFY_SHA256 || (hdr->flags & CHBOOT_IMG_FLAG_HAS_SHA256) != 0U) {
        outer.required |= OUTER_SHA;
    }
    if (CHBOOT_VERIFY_MODE == CHBOOT_VERIFY_ECDSA_P256) {
        outer.required |= OUTER_SIG;
    }
    outer.crc = chboot_crc32_update(chboot_crc32_init(), hdr, CHBOOT_HEADER_SIZE);
    chboot_sha256_init(&outer.sha);
    chboot_sha256_update(&outer.sha, hdr, CHBOOT_HEADER_SIZE);
}

#if CHBOOT_VERIFY_MODE == CHBOOT_VERIFY_ECDSA_P256
static chboot_err_t verify_outer_signature(const uint8_t signature[64])
{
    return (chboot_err_t)chboot_ecdsa_p256_verify_ex(g_chboot_sign_pubkey, outer.digest, signature,
                                                   chboot_port_service);
}
#endif

static chboot_err_t check_outer_value(void)
{
    chboot_err_t err = CHBOOT_OK;

    switch (outer.tag) {
    case OUTER_CRC:
        if (get_le32(outer.value) != chboot_crc32_final(outer.crc)) {
            err = CHBOOT_ERR_VERIFY;
        }
        break;
    case OUTER_SHA:
        if (!chboot_crypto_memequal(outer.value, outer.digest, sizeof(outer.digest))) {
            err = CHBOOT_ERR_VERIFY;
        }
        break;
    case OUTER_SIG:
#if OUTER_DEFER_SIGNATURE
        if (!outer.defer_signature) {
            err = verify_outer_signature(outer.signature);
        }
#elif CHBOOT_VERIFY_MODE == CHBOOT_VERIFY_ECDSA_P256
        err = verify_outer_signature(outer.value);
#else
        err = CHBOOT_ERR_SIGNATURE;
#endif
        break;
    default:
        break;
    }
    outer.seen |= outer.tag;
    return err;
}

static chboot_err_t parse_tlv_header(void)
{
    uint16_t type = get_le16(outer.header);
    uint16_t value_len = get_le16(outer.header + 2U);
    uint16_t required_len;

    outer.header_used = 0U;
    if (!outer.info_seen) {
        if (type != CHBOOT_TLV_INFO_MAGIC || value_len != outer.tlv_size) {
            return CHBOOT_ERR_VERIFY;
        }
        outer.info_seen = true;
        return CHBOOT_OK;
    }
    if (value_len > outer.tlv_left) {
        return CHBOOT_ERR_SIZE;
    }
    outer.value_left = value_len;
    outer.value_used = 0U;
    switch (type) {
    case CHBOOT_TLV_CRC32:
        outer.tag = OUTER_CRC;
        required_len = 4U;
        break;
    case CHBOOT_TLV_SHA256:
        outer.tag = OUTER_SHA;
        required_len = 32U;
        break;
    case CHBOOT_TLV_ECDSA256:
        outer.tag = OUTER_SIG;
        required_len = 64U;
        break;
    default:
        outer.tag = 0U;
        return CHBOOT_OK;
    }
    if (value_len != required_len || (outer.seen & outer.tag) != 0U) {
        return CHBOOT_ERR_VERIFY;
    }
    return CHBOOT_OK;
}

chboot_err_t chboot_outer_write(const uint8_t *data, size_t len)
{
    size_t n;
    chboot_err_t err;

    if (outer.payload_left != 0U && len != 0U) {
        n = len < outer.payload_left ? len : outer.payload_left;
        outer.crc = chboot_crc32_update(outer.crc, data, n);
        chboot_sha256_update(&outer.sha, data, n);
        outer.payload_left -= (uint32_t)n;
        data += n;
        len -= n;
        if (outer.payload_left == 0U) {
            chboot_sha256_final(&outer.sha, outer.digest);
        }
    }
    if (len > outer.tlv_left) {
        return CHBOOT_ERR_SIZE;
    }
    while (len != 0U) {
        if (outer.value_left != 0U) {
            n = len < outer.value_left ? len : outer.value_left;
            if (outer.tag != 0U) {
                uint8_t *value = outer.value;

#if OUTER_DEFER_SIGNATURE
                if (outer.tag == OUTER_SIG) {
                    value = outer.signature;
                }
#endif
                memcpy(value + outer.value_used, data, n);
                outer.value_used += (uint8_t)n;
            }
            outer.value_left -= (uint16_t)n;
            outer.tlv_left -= (uint32_t)n;
            if (outer.value_left == 0U) {
                err = check_outer_value();
                if (err != CHBOOT_OK) {
                    return err;
                }
            }
        } else {
            n = sizeof(outer.header) - outer.header_used;
            if (n > len) {
                n = len;
            }
            memcpy(outer.header + outer.header_used, data, n);
            outer.header_used += (uint8_t)n;
            outer.tlv_left -= (uint32_t)n;
            if (outer.header_used == sizeof(outer.header)) {
                err = parse_tlv_header();
                if (err != CHBOOT_OK) {
                    return err;
                }
            }
        }
        data += n;
        len -= n;
    }
    return CHBOOT_OK;
}

chboot_err_t chboot_outer_finish(void)
{
    if (outer.payload_left != 0U || outer.tlv_left != 0U ||
        outer.header_used != 0U || outer.value_left != 0U || !outer.info_seen) {
        return CHBOOT_ERR_SIZE;
    }
    if ((outer.required & OUTER_SIG) != 0U && (outer.seen & OUTER_SIG) == 0U) {
        return CHBOOT_ERR_SIGNATURE;
    }
    if ((outer.seen & outer.required) != outer.required) {
        return CHBOOT_ERR_VERIFY;
    }
#if OUTER_DEFER_SIGNATURE
    if (outer.defer_signature) {
        return verify_outer_signature(outer.signature);
    }
#endif
    return CHBOOT_OK;
}

#if CHBOOT_EXT_SWAP_ENCRYPT
static chboot_err_t verify_slot_image(const chboot_flash_ops_t *flash, uint32_t slot_offset,
                                      uint32_t slot_size, chboot_image_header_t *out_hdr,
                                      chboot_ext_cipher_t *cipher)
#else
chboot_err_t chboot_verify_slot_image(int flash_dev, uint32_t slot_offset, uint32_t slot_size,
                                     chboot_image_header_t *out_hdr)
#endif
{
#if !CHBOOT_EXT_SWAP_ENCRYPT
    const chboot_flash_ops_t *flash = chboot_port_get_flash(flash_dev);
#endif
    uint8_t digest[32] = {0};
    chboot_sha256_ctx_t sha;
    uint32_t offset = CHBOOT_HEADER_SIZE;
    uint32_t crc = chboot_crc32_init();
    uint32_t remaining;
    bool use_crc;
    bool use_sha;
    chboot_err_t err = chboot_check_slot(flash, slot_offset, slot_size);

    if (slot_hook_active) {
        return CHBOOT_ERR_STATE;
    }
    if (err != CHBOOT_OK) {
        return err;
    }
    err = flash->read(flash->ctx, slot_offset, &slot_hdr, sizeof(slot_hdr));
    if (err != CHBOOT_OK) {
        return err;
    }
#if CHBOOT_EXT_SWAP_ENCRYPT
    if (cipher != NULL) {
        chboot_ext_cipher_crypt(cipher, 0U, &slot_hdr, sizeof(slot_hdr));
    }
#endif
    err = chboot_check_image_header(&slot_hdr);
    if (err != CHBOOT_OK) {
        return err;
    }
    if ((slot_hdr.flags & CHBOOT_IMG_FLAG_CONTAINER) != 0U) {
        return CHBOOT_ERR_VERIFY;
    }
    if (slot_hdr.raw_size > slot_size - flash->sector_size - CHBOOT_HEADER_SIZE) {
        return CHBOOT_ERR_SIZE;
    }

    use_crc = CHBOOT_VERIFY_MODE == CHBOOT_VERIFY_CRC32 ||
              (slot_hdr.flags & CHBOOT_IMG_FLAG_HAS_CRC32) != 0U;
    use_sha = CHBOOT_VERIFY_MODE >= CHBOOT_VERIFY_SHA256 ||
              (slot_hdr.flags & CHBOOT_IMG_FLAG_HAS_SHA256) != 0U;
    if (use_sha) {
        chboot_sha256_init(&sha);
    }
    remaining = use_crc || use_sha ? slot_hdr.raw_size : 0U;
    while (remaining != 0U) {
        size_t n = remaining < sizeof(verify_buf) ? remaining : sizeof(verify_buf);

        err = flash->read(flash->ctx, slot_offset + offset, verify_buf, n);
        if (err != CHBOOT_OK) {
            return err;
        }
#if CHBOOT_EXT_SWAP_ENCRYPT
        if (cipher != NULL) {
            chboot_ext_cipher_crypt(cipher, offset, verify_buf, n);
        }
#endif
        if (use_crc) {
            crc = chboot_crc32_update(crc, verify_buf, n);
        }
        if (use_sha) {
            chboot_sha256_update(&sha, verify_buf, n);
        }
        remaining -= (uint32_t)n;
        offset += (uint32_t)n;
        chboot_port_service();
    }
    if (use_sha) {
        chboot_sha256_final(&sha, digest);
    }
    err = chboot_verify_raw_digest(&slot_hdr, chboot_crc32_final(crc), digest);
    if (err == CHBOOT_OK) {
        slot_hook_active = true;
        err = chboot_check_board_image(&slot_hdr);
        slot_hook_active = false;
    }
    if (err == CHBOOT_OK && out_hdr != NULL) {
        *out_hdr = slot_hdr;
    }
    return err;
}

#if CHBOOT_EXT_SWAP_ENCRYPT
chboot_err_t chboot_ext_verify_image(const chboot_flash_ops_t *flash, uint32_t offset, uint32_t size,
                                    const uint8_t nonce[CHBOOT_EXT_NONCE_SIZE],
                                    chboot_image_header_t *hdr)
{
    chboot_ext_cipher_t cipher;
    chboot_err_t err = chboot_ext_cipher_init(&cipher, nonce);

    if (err == CHBOOT_OK) {
        err = verify_slot_image(flash, offset, size, hdr, &cipher);
        chboot_ext_cipher_clear(&cipher);
    }
    return err;
}

chboot_err_t chboot_verify_slot_image(int flash_dev, uint32_t slot_offset, uint32_t slot_size,
                                     chboot_image_header_t *out_hdr)
{
    const chboot_flash_ops_t *flash = chboot_port_get_flash(flash_dev);

    if (flash_dev == CHBOOT_FLASH_DEV_EXT_SPI) {
        uint8_t nonce[CHBOOT_EXT_NONCE_SIZE];
        chboot_err_t err = chboot_check_slot(flash, slot_offset, slot_size);

        if (err == CHBOOT_OK) {
            err = chboot_ext_read_nonce(flash, slot_offset + slot_size, nonce);
        }
        if (err == CHBOOT_OK) {
            err = chboot_ext_verify_image(flash, slot_offset, slot_size, nonce, out_hdr);
        }
        return err;
    }
    return verify_slot_image(flash, slot_offset, slot_size, out_hdr, NULL);
}
#endif

chboot_err_t chboot_verify_container_image(int flash_dev, uint32_t slot_offset, uint32_t slot_size,
                                          chboot_image_header_t *out_hdr)
{
    const chboot_flash_ops_t *flash = chboot_port_get_flash(flash_dev);
    uint32_t offset = CHBOOT_HEADER_SIZE;
    uint32_t remaining;
    uint32_t capacity;
    chboot_err_t err = chboot_check_slot(flash, slot_offset, slot_size);

    if (err != CHBOOT_OK) {
        return err;
    }
    err = flash->read(flash->ctx, slot_offset, &container_hdr, sizeof(container_hdr));
    if (err == CHBOOT_OK) {
        err = chboot_check_image_header(&container_hdr);
    }
    if (err != CHBOOT_OK) {
        return err;
    }
    if ((container_hdr.flags & CHBOOT_IMG_FLAG_CONTAINER) == 0U) {
        return CHBOOT_ERR_VERIFY;
    }
    capacity = slot_size - flash->sector_size - CHBOOT_HEADER_SIZE;
    if (container_hdr.payload_size > capacity ||
        container_hdr.tlv_tot_size > capacity - container_hdr.payload_size) {
        return CHBOOT_ERR_SIZE;
    }
    chboot_outer_begin(&container_hdr, false);
    remaining = container_hdr.payload_size + container_hdr.tlv_tot_size;
    while (remaining != 0U) {
        size_t n = remaining < sizeof(verify_buf) ? remaining : sizeof(verify_buf);

        err = flash->read(flash->ctx, slot_offset + offset, verify_buf, n);
        if (err == CHBOOT_OK) {
            err = chboot_outer_write(verify_buf, n);
        }
        if (err != CHBOOT_OK) {
            return err;
        }
        offset += (uint32_t)n;
        remaining -= (uint32_t)n;
        chboot_port_wdg_feed();
    }
    err = chboot_outer_finish();
    if (err == CHBOOT_OK) {
        err = chboot_verify_raw_signature(&container_hdr, container_hdr.raw_sha256);
    }
    if (err == CHBOOT_OK && out_hdr != NULL) {
        *out_hdr = container_hdr;
    }
    return err;
}
