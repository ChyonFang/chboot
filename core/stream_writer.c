#include <string.h>

#include "chboot_compress.h"
#include "chboot_config.h"
#include "chboot_core.h"
#include "chboot_crypto.h"
#include "chboot_ecc256.h"
#include "chboot_port.h"
#include "chboot_types.h"
#include "ext_swap.h"

#ifndef CHBOOT_LZMA_DICT_SIZE
#define CHBOOT_LZMA_DICT_SIZE 16384U
#endif

chboot_err_t chboot_check_slot(const chboot_flash_ops_t *flash, uint32_t offset, uint32_t size);
chboot_err_t chboot_check_rollback(const chboot_image_header_t *hdr, bool preserve);
chboot_err_t chboot_verify_raw_digest(const chboot_image_header_t *hdr, uint32_t crc,
                                     const uint8_t digest[32]);
void chboot_normalize_image_header(chboot_image_header_t *hdr);
void chboot_notify_progress(chboot_stage_t stage, uint8_t pct);
chboot_err_t chboot_check_board_image(const chboot_image_header_t *hdr);

static struct {
    chboot_image_header_t hdr __attribute__((aligned(16)));
    const chboot_flash_ops_t *flash;
    uint32_t header_at;
    uint32_t write_at;
    uint32_t erase_at;
    uint32_t output_size;
    uint32_t output_used;
    uint32_t input_left;
    uint32_t crc;
    chboot_sha256_ctx_t sha;
#if CHBOOT_ENCRYPT_MODE != CHBOOT_ENC_NONE
    chboot_aes_ctr_ctx_t aes;
    bool encrypted;
#endif
#if CHBOOT_EXT_SWAP_ENCRYPT
    chboot_ext_cipher_t slot_cipher;
    uint8_t slot_nonce[CHBOOT_EXT_NONCE_SIZE];
    bool encrypt_slot;
#endif
#if CHBOOT_COMPRESS_ENABLE && (CHBOOT_COMPRESS_ALGO == CHBOOT_COMP_LZMA)
    chboot_lzma_ctx_t decomp;
    uint8_t dict[CHBOOT_LZMA_DICT_SIZE];
#elif CHBOOT_COMPRESS_ENABLE && (CHBOOT_COMPRESS_ALGO == CHBOOT_COMP_LZ4)
    chboot_lz4_ctx_t decomp;
#endif
    uint8_t block[256] __attribute__((aligned(16)));
    size_t block_used;
    chboot_stage_t stage;
    uint8_t progress;
    bool active;
    bool ready;
    bool unpack;
    bool compressed;
} writer;

#if CHBOOT_ENCRYPT_MODE != CHBOOT_ENC_NONE
static void clear_secret(void *buf, size_t size)
{
    volatile uint8_t *p = buf;

    while (size-- != 0U) {
        *p++ = 0U;
    }
}
#endif

void chboot_store_close(void)
{
#if CHBOOT_ENCRYPT_MODE != CHBOOT_ENC_NONE
    if (writer.encrypted) {
        clear_secret(&writer.aes, sizeof(writer.aes));
    }
    writer.encrypted = false;
#endif
#if CHBOOT_EXT_SWAP_ENCRYPT
    if (writer.encrypt_slot) {
        chboot_ext_cipher_clear(&writer.slot_cipher);
    }
    writer.encrypt_slot = false;
#endif
    writer.active = false;
    writer.ready = false;
}

static chboot_err_t erase_through(uint32_t end)
{
    const chboot_flash_ops_t *flash = writer.flash;
    chboot_err_t err;

    while (writer.erase_at < end) {
        err = flash->erase(flash->ctx, writer.erase_at, flash->sector_size);
        if (err != CHBOOT_OK) {
            return err;
        }
        writer.erase_at += flash->sector_size;
        chboot_port_service();
    }
    return CHBOOT_OK;
}

static chboot_err_t program_block(void)
{
    const chboot_flash_ops_t *flash = writer.flash;
    size_t pos = 0U;
    size_t n;
    chboot_err_t err;

    while (pos < writer.block_used) {
        n = flash->sector_size - (writer.write_at % flash->sector_size);
        if (n > writer.block_used - pos) {
            n = writer.block_used - pos;
        }
        err = erase_through(writer.write_at + (uint32_t)n);
        if (err == CHBOOT_OK) {
#if CHBOOT_EXT_SWAP_ENCRYPT
            if (writer.encrypt_slot) {
                chboot_ext_cipher_crypt(&writer.slot_cipher, writer.write_at - writer.header_at,
                                        writer.block + pos, n);
            }
#endif
            err = flash->write(flash->ctx, writer.write_at, writer.block + pos, n);
        }
        if (err != CHBOOT_OK) {
            return err;
        }
        writer.write_at += (uint32_t)n;
        pos += n;
        chboot_port_service();
    }
    writer.block_used = 0U;
    return CHBOOT_OK;
}

static int emit_output(const uint8_t *data, size_t len, void *ctx)
{
    chboot_err_t err;
    size_t left = len;
    size_t n;
    uint8_t progress;

    (void)ctx;
    if (len > writer.output_size - writer.output_used) {
        return CHBOOT_ERR_SIZE;
    }
    if (writer.unpack) {
        writer.crc = chboot_crc32_update(writer.crc, data, len);
        chboot_sha256_update(&writer.sha, data, len);
    }
    while (writer.flash != NULL && left != 0U) {
        n = sizeof(writer.block) - writer.block_used;
        if (n > left) {
            n = left;
        }
        memcpy(writer.block + writer.block_used, data, n);
        writer.block_used += n;
        data += n;
        left -= n;
        if (writer.block_used == sizeof(writer.block)) {
            err = program_block();
            if (err != CHBOOT_OK) {
                return err;
            }
        }
    }
    writer.output_used += (uint32_t)len;
    progress = (uint8_t)((uint64_t)writer.output_used * 100U / writer.output_size);
    if (progress != writer.progress) {
        writer.progress = progress;
        chboot_notify_progress(writer.stage, progress);
    }
    chboot_port_wdg_feed();
    return CHBOOT_OK;
}

static chboot_err_t init_pipeline(const chboot_image_header_t *hdr)
{
    const uint32_t compression = hdr->flags &
        (CHBOOT_IMG_FLAG_COMPRESSED_LZ4 | CHBOOT_IMG_FLAG_COMPRESSED_LZMA);

#if CHBOOT_ENCRYPT_MODE == CHBOOT_ENC_ECIES_P256
    if ((hdr->flags & CHBOOT_IMG_FLAG_ENCRYPTED_ECIES) != 0U) {
        uint8_t key[16];
        int ret;

        chboot_port_service();
        ret = chboot_ecies_p256_derive_key_ex(g_chboot_enc_key, hdr->ecies_ephem_pubkey,
                                             hdr->aes_iv, key, chboot_port_service);
        chboot_port_service();
        if (ret != CHBOOT_OK) {
            clear_secret(key, sizeof(key));
            return (chboot_err_t)ret;
        }
        chboot_aes128_ctr_init(&writer.aes, key, hdr->aes_iv);
        clear_secret(key, sizeof(key));
        writer.encrypted = true;
    }
#elif CHBOOT_ENCRYPT_MODE == CHBOOT_ENC_AES128_PSK
    if ((hdr->flags & CHBOOT_IMG_FLAG_ENCRYPTED_PSK) != 0U) {
        chboot_aes128_ctr_init(&writer.aes, g_chboot_enc_key, hdr->aes_iv);
        writer.encrypted = true;
    }
#endif

    switch (compression) {
    case 0U:
        break;
#if CHBOOT_COMPRESS_ENABLE && (CHBOOT_COMPRESS_ALGO == CHBOOT_COMP_LZMA)
    case CHBOOT_IMG_FLAG_COMPRESSED_LZMA: {
        int ret = chboot_lzma_init(&writer.decomp, writer.dict, sizeof(writer.dict), emit_output, NULL);

        if (ret != CHBOOT_OK) {
            return (chboot_err_t)ret;
        }
        break;
    }
#elif CHBOOT_COMPRESS_ENABLE && (CHBOOT_COMPRESS_ALGO == CHBOOT_COMP_LZ4)
    case CHBOOT_IMG_FLAG_COMPRESSED_LZ4:
        chboot_lz4_init(&writer.decomp, emit_output, NULL);
        break;
#endif
    default:
        return CHBOOT_ERR_UNSUPPORTED;
    }
    writer.compressed = compression != 0U;
    writer.crc = chboot_crc32_init();
    chboot_sha256_init(&writer.sha);
    return CHBOOT_OK;
}

chboot_err_t chboot_store_open(const chboot_flash_ops_t *flash, uint32_t offset, uint32_t size,
                              const chboot_image_header_t *hdr, bool unpack, chboot_stage_t stage)
{
    chboot_err_t err = CHBOOT_OK;

    chboot_store_close();
    writer.hdr = *hdr;
    writer.flash = flash;
    writer.header_at = offset;
    writer.write_at = offset + CHBOOT_HEADER_SIZE;
    writer.erase_at = offset;
    writer.output_size = unpack ? hdr->raw_size : hdr->payload_size + hdr->tlv_tot_size;
    writer.input_left = unpack ? hdr->payload_size : writer.output_size;
    writer.output_used = 0U;
    writer.block_used = 0U;
    writer.stage = stage;
    writer.progress = 0U;
    writer.compressed = false;
    writer.unpack = unpack;

    if (flash != NULL) {
        err = chboot_check_slot(flash, offset, size);
        if (err != CHBOOT_OK) {
            return err;
        }
        if (flash->write == NULL || flash->erase == NULL || flash->erased_val != 0xFFU ||
            flash->write_align == 0U || (16U % flash->write_align) != 0U ||
            (flash->sector_size % flash->write_align) != 0U) {
            return CHBOOT_ERR_FLASH;
        }
        if (writer.output_size > size - flash->sector_size - CHBOOT_HEADER_SIZE) {
            return CHBOOT_ERR_SIZE;
        }
    }
    if (unpack) {
        err = init_pipeline(hdr);
    }
#if CHBOOT_EXT_SWAP_ENCRYPT
    if (err == CHBOOT_OK && flash != NULL && offset == CHBOOT_SLOT1_OFFSET &&
        flash == chboot_port_get_flash(CHBOOT_FLASH_DEV_EXT_SPI)) {
        if (!unpack || size != CHBOOT_SLOT1_SIZE) {
            err = CHBOOT_ERR_STATE;
        } else {
            chboot_ext_image_nonce(hdr, NULL, writer.slot_nonce);
            err = chboot_ext_cipher_init(&writer.slot_cipher, writer.slot_nonce);
            writer.encrypt_slot = err == CHBOOT_OK;
        }
    }
#endif
    if (err == CHBOOT_OK && flash != NULL) {
#if CHBOOT_ANTI_ROLLBACK
        if (offset == CHBOOT_SLOT0_OFFSET && flash == chboot_port_get_flash(CHBOOT_FLASH_DEV_INTERNAL)) {
            err = chboot_check_rollback(hdr, true);
        }
#endif
        if (err == CHBOOT_OK) {
            err = flash->erase(flash->ctx, offset + size - flash->sector_size, flash->sector_size);
        }
        if (err == CHBOOT_OK) {
            err = erase_through(writer.write_at);
        }
    }
    if (err != CHBOOT_OK) {
        chboot_store_close();
        return err;
    }
    writer.active = true;
    chboot_notify_progress(stage, 0U);
    return CHBOOT_OK;
}

chboot_err_t chboot_store_write(const uint8_t *data, size_t len)
{
#if CHBOOT_ENCRYPT_MODE != CHBOOT_ENC_NONE
    uint8_t plaintext[256];
#endif
    size_t n;
    const uint8_t *src;
    int ret;

    if (!writer.active || writer.ready) {
        return CHBOOT_ERR_STATE;
    }
    if (len > writer.input_left) {
        return CHBOOT_ERR_SIZE;
    }
    while (len != 0U) {
        n = len < sizeof(writer.block) ? len : sizeof(writer.block);
        src = data;
#if CHBOOT_ENCRYPT_MODE != CHBOOT_ENC_NONE
        if (writer.encrypted) {
            chboot_aes128_ctr_crypt(&writer.aes, data, plaintext, n);
            src = plaintext;
        }
#endif
#if CHBOOT_COMPRESS_ENABLE && (CHBOOT_COMPRESS_ALGO == CHBOOT_COMP_LZMA)
        if (writer.compressed) {
            ret = chboot_lzma_feed(&writer.decomp, src, n);
        } else
#elif CHBOOT_COMPRESS_ENABLE && (CHBOOT_COMPRESS_ALGO == CHBOOT_COMP_LZ4)
        if (writer.compressed) {
            ret = chboot_lz4_feed(&writer.decomp, src, n);
        } else
#endif
        {
            ret = emit_output(src, n, NULL);
        }
        if (ret != CHBOOT_OK) {
            return (chboot_err_t)ret;
        }
        writer.input_left -= (uint32_t)n;
        data += n;
        len -= n;
        chboot_port_wdg_feed();
    }
    return CHBOOT_OK;
}

chboot_err_t chboot_store_finish(void)
{
    const chboot_flash_ops_t *flash = writer.flash;
    uint8_t digest[32];
    int ret = CHBOOT_OK;
    chboot_err_t err;

    if (!writer.active || writer.ready) {
        return CHBOOT_ERR_STATE;
    }
    if (writer.input_left != 0U) {
        return CHBOOT_ERR_SIZE;
    }
#if CHBOOT_COMPRESS_ENABLE && (CHBOOT_COMPRESS_ALGO == CHBOOT_COMP_LZMA)
    if (writer.compressed) {
        ret = chboot_lzma_finish(&writer.decomp);
    }
#elif CHBOOT_COMPRESS_ENABLE && (CHBOOT_COMPRESS_ALGO == CHBOOT_COMP_LZ4)
    if (writer.compressed) {
        ret = chboot_lz4_finish(&writer.decomp);
    }
#endif
    if (ret != CHBOOT_OK) {
        return (chboot_err_t)ret;
    }
    if (writer.output_used != writer.output_size) {
        return CHBOOT_ERR_SIZE;
    }
    if (flash != NULL && writer.block_used != 0U) {
        const uint32_t erased = chboot_flash_erased_word(flash);
        const size_t pad = (flash->write_align - writer.block_used % flash->write_align) %
                           flash->write_align;
        const size_t end = writer.block_used + pad;

        for (size_t pos = writer.block_used; pos < end; ++pos) {
            writer.block[pos] = (uint8_t)(erased >> (8U * ((writer.write_at + pos) & 3U)));
        }
        writer.block_used = end;
        err = program_block();
        if (err != CHBOOT_OK) {
            return err;
        }
    }
    if (writer.unpack) {
        chboot_sha256_final(&writer.sha, digest);
        err = chboot_verify_raw_digest(&writer.hdr, chboot_crc32_final(writer.crc), digest);
        if (err != CHBOOT_OK) {
            return err;
        }
        chboot_normalize_image_header(&writer.hdr);
        err = chboot_check_board_image(&writer.hdr);
        if (err != CHBOOT_OK) {
            return err;
        }
    }
    writer.ready = true;
    return CHBOOT_OK;
}

chboot_err_t chboot_store_commit(void)
{
    const chboot_flash_ops_t *flash = writer.flash;

    if (!writer.ready || flash == NULL) {
        return CHBOOT_ERR_STATE;
    }
    chboot_port_wdg_feed();
#if CHBOOT_EXT_SWAP_ENCRYPT
    if (writer.encrypt_slot) {
        chboot_err_t err;

        chboot_ext_cipher_crypt(&writer.slot_cipher, 0U, &writer.hdr, sizeof(writer.hdr));
        err = flash->write(flash->ctx, writer.header_at, &writer.hdr, sizeof(writer.hdr));
        if (err == CHBOOT_OK) {
            err = chboot_ext_write_nonce(flash, writer.header_at + CHBOOT_SLOT1_SIZE, writer.slot_nonce);
        }
        return err;
    }
#endif
    return flash->write(flash->ctx, writer.header_at, &writer.hdr, sizeof(writer.hdr));
}

chboot_err_t chboot_copy_image(const chboot_flash_ops_t *src, uint32_t src_offset,
                              const chboot_flash_ops_t *dst, uint32_t dst_offset, uint32_t dst_size,
                              const chboot_image_header_t *hdr, chboot_stage_t stage)
{
    uint8_t buf[256] __attribute__((aligned(16)));
    uint32_t offset = src_offset + CHBOOT_HEADER_SIZE;
    uint32_t left = hdr->payload_size;
    size_t n;
    chboot_err_t err = chboot_store_open(dst, dst_offset, dst_size, hdr, true, stage);

    while (err == CHBOOT_OK && left != 0U) {
        n = left < sizeof(buf) ? left : sizeof(buf);
        err = src->read(src->ctx, offset, buf, n);
        if (err == CHBOOT_OK) {
            err = chboot_store_write(buf, n);
        }
        left -= (uint32_t)n;
        offset += (uint32_t)n;
    }
    if (err == CHBOOT_OK) {
        err = chboot_store_finish();
    }
    if (err == CHBOOT_OK && dst != NULL) {
        err = chboot_store_commit();
    }
    chboot_store_close();
    return err;
}
