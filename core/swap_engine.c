#include <string.h>

#include "chboot_config.h"
#include "chboot_core.h"
#include "chboot_port.h"
#include "chboot_types.h"
#include "ext_swap.h"

#define TRAILER_CELL 16U
#define TRAILER_CLEARED_OFF 96U
#define ROLLBACK_MAGIC UINT32_C(0x52424B31)
#define SLOT1_DEV (CHBOOT_SLOT1_MEDIUM == CHBOOT_MEDIUM_EXT_SPI ? \
                   CHBOOT_FLASH_DEV_EXT_SPI : CHBOOT_FLASH_DEV_INTERNAL)
#define SWAP_TRANSFORMS (CHBOOT_IMG_FLAG_ENCRYPTED_PSK | CHBOOT_IMG_FLAG_ENCRYPTED_ECIES | \
                         CHBOOT_IMG_FLAG_COMPRESSED_LZ4 | CHBOOT_IMG_FLAG_COMPRESSED_LZMA)

chboot_err_t chboot_check_slot(const chboot_flash_ops_t *flash, uint32_t offset, uint32_t size);
chboot_err_t chboot_check_image_header(const chboot_image_header_t *hdr);
chboot_err_t chboot_copy_image(const chboot_flash_ops_t *src, uint32_t src_offset,
                              const chboot_flash_ops_t *dst, uint32_t dst_offset, uint32_t dst_size,
                              const chboot_image_header_t *hdr, chboot_stage_t stage);
void chboot_normalize_image_header(chboot_image_header_t *hdr);
void chboot_notify_error(chboot_err_t err);
void chboot_notify_progress(chboot_stage_t stage, uint8_t pct);

typedef struct {
    const chboot_flash_ops_t *flash;
    uint32_t offset;
    uint32_t size;
    int device;
} flash_slot_t;

typedef struct {
    uint32_t magic;
    uint32_t swap_size;
    uint8_t swap_mode;
    uint8_t image_ok;
    uint8_t copy_done;
    bool trial_booted;
} slot_trailer_t;

static chboot_image_header_t primary_hdr __attribute__((aligned(16)));
#if CHBOOT_UPGRADE_MODE != CHBOOT_MODE_SINGLE
static chboot_image_header_t pending_hdr __attribute__((aligned(16)));
#endif

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static chboot_err_t open_slot(flash_slot_t *slot, int device, uint32_t offset, uint32_t size)
{
    const chboot_flash_ops_t *flash = chboot_port_get_flash(device);
    chboot_err_t err = chboot_check_slot(flash, offset, size);

    if (err != CHBOOT_OK) {
        return err;
    }
    if (flash->erase == NULL || flash->write == NULL || flash->erased_val != 0xFFU ||
        flash->write_align == 0U || (TRAILER_CELL % flash->write_align) != 0U ||
        (flash->sector_size % TRAILER_CELL) != 0U) {
        return CHBOOT_ERR_FLASH;
    }
    *slot = (flash_slot_t){flash, offset, size, device};
    return CHBOOT_OK;
}

static chboot_err_t open_slot0(flash_slot_t *slot)
{
    return open_slot(slot, CHBOOT_FLASH_DEV_INTERNAL, CHBOOT_SLOT0_OFFSET, CHBOOT_SLOT0_SIZE);
}

static chboot_err_t read_trailer(const flash_slot_t *slot, slot_trailer_t *trailer)
{
    const chboot_flash_ops_t *f = slot->flash;
    uint8_t raw[CHBOOT_TRAILER_TRIAL_BOOT_OFF_FROM_END] __attribute__((aligned(16)));
    uint32_t end = slot->offset + slot->size;
    chboot_err_t err = f->read(f->ctx, end - sizeof(raw), raw, sizeof(raw));

    if (err == CHBOOT_OK) {
        trailer->magic = get_le32(raw + sizeof(raw) - CHBOOT_TRAILER_MAGIC_OFF_FROM_END);
        trailer->image_ok = raw[sizeof(raw) - CHBOOT_TRAILER_IMG_OK_OFF_FROM_END];
        trailer->copy_done = raw[sizeof(raw) - CHBOOT_TRAILER_COPY_DONE_OFF_FROM_END];
        trailer->swap_mode = raw[sizeof(raw) - CHBOOT_TRAILER_SWAP_INFO_OFF_FROM_END];
        trailer->swap_size = get_le32(raw + sizeof(raw) - CHBOOT_TRAILER_SWAP_INFO_OFF_FROM_END + 4U);
        trailer->trial_booted = raw[0] == CHBOOT_FLAG_SET || raw[TRAILER_CELL - 1U] == CHBOOT_FLAG_SET;
    }
    return err;
}

static chboot_err_t write_trailer_cell(const chboot_flash_ops_t *flash, uint32_t offset,
                                      const uint8_t target[TRAILER_CELL])
{
    uint8_t current[TRAILER_CELL] __attribute__((aligned(16)));
    chboot_err_t err = flash->read(flash->ctx, offset, current, sizeof(current));

    if (err != CHBOOT_OK) {
        return err;
    }
    if (memcmp(current, target, sizeof(current)) == 0) {
        return CHBOOT_OK;
    }
    if (!chboot_flash_can_program(flash, current, target, sizeof(current))) {
        return CHBOOT_ERR_STATE;
    }
    chboot_port_wdg_feed();
    return flash->write(flash->ctx, offset, target, sizeof(current));
}

static chboot_err_t write_trailer(const chboot_flash_ops_t *flash, uint32_t slot_end,
                                 uint32_t from_end, uint32_t word0, uint32_t word1)
{
    uint8_t target[TRAILER_CELL] __attribute__((aligned(16)));

    memset(target, 0xFF, sizeof(target));
    put_le32(target, word0);
    put_le32(target + 4U, word1);
    return write_trailer_cell(flash, slot_end - from_end, target);
}

static chboot_err_t set_trailer_flag(const chboot_flash_ops_t *flash, uint32_t end, uint32_t flag)
{
    return write_trailer(flash, end, flag, UINT32_C(0xFFFFFF00) | CHBOOT_FLAG_SET, UINT32_MAX);
}

static chboot_err_t set_trailer_magic(const chboot_flash_ops_t *flash, uint32_t end)
{
    return write_trailer(flash, end, CHBOOT_TRAILER_MAGIC_OFF_FROM_END, CHBOOT_TRAILER_MAGIC, UINT32_MAX);
}

chboot_err_t chboot_trailer_confirm(const chboot_flash_ops_t *flash, uint32_t end)
{
    chboot_err_t err = set_trailer_flag(flash, end, CHBOOT_TRAILER_COPY_DONE_OFF_FROM_END);

    if (err == CHBOOT_OK) {
        err = set_trailer_flag(flash, end, CHBOOT_TRAILER_IMG_OK_OFF_FROM_END);
    }
    if (err == CHBOOT_OK) {
        err = set_trailer_magic(flash, end);
    }
    return err;
}

chboot_err_t chboot_trailer_pending(const chboot_flash_ops_t *flash, uint32_t end, uint8_t mode)
{
    chboot_err_t err = write_trailer(flash, end, CHBOOT_TRAILER_SWAP_INFO_OFF_FROM_END,
                                    UINT32_C(0xFFFFFF00) | mode, UINT32_MAX);

    if (err == CHBOOT_OK) {
        err = set_trailer_magic(flash, end);
    }
    return err;
}

static bool trailer_confirmed(const slot_trailer_t *trailer)
{
    return trailer->magic == CHBOOT_TRAILER_MAGIC && trailer->image_ok == CHBOOT_FLAG_SET;
}

static chboot_err_t read_primary(const flash_slot_t *slot, slot_trailer_t *trailer)
{
    chboot_err_t err = read_trailer(slot, trailer);

    if (err != CHBOOT_OK) {
        return err;
    }
    if (CHBOOT_UPGRADE_MODE != CHBOOT_MODE_SINGLE && !trailer_confirmed(trailer)) {
        return CHBOOT_ERR_STATE;
    }
    return chboot_verify_slot_image(slot->device, slot->offset, slot->size, &primary_hdr);
}

#if CHBOOT_ANTI_ROLLBACK
static chboot_err_t read_rollback_floor(const chboot_flash_ops_t *flash, uint32_t *floor)
{
    const uint32_t offset = CHBOOT_ROLLBACK_OFFSET;
    uint8_t raw[TRAILER_CELL] __attribute__((aligned(16)));
    chboot_err_t err;

    if (offset > flash->size || flash->sector_size > flash->size - offset ||
        offset % flash->sector_size != 0U) {
        return CHBOOT_ERR_SIZE;
    }
    err = flash->read(flash->ctx, offset, raw, sizeof(raw));
    if (err != CHBOOT_OK) {
        return err;
    }
    *floor = 0U;
    if (get_le32(raw) == ROLLBACK_MAGIC && get_le32(raw + 4U) == ~ROLLBACK_MAGIC &&
        (get_le32(raw + 8U) ^ get_le32(raw + 12U)) == UINT32_MAX) {
        *floor = get_le32(raw + 8U);
    }
    return CHBOOT_OK;
}

static chboot_err_t store_rollback_floor(const chboot_flash_ops_t *flash, uint32_t count)
{
    uint8_t raw[TRAILER_CELL] __attribute__((aligned(16)));
    uint32_t verified;
    chboot_err_t err;

    /* Slot 0 remains verified and intact until this record is durable. */
    chboot_port_wdg_feed();
    err = flash->erase(flash->ctx, CHBOOT_ROLLBACK_OFFSET, flash->sector_size);
    if (err != CHBOOT_OK) {
        return err;
    }
    put_le32(raw, ROLLBACK_MAGIC);
    put_le32(raw + 4U, ~ROLLBACK_MAGIC);
    put_le32(raw + 8U, count);
    put_le32(raw + 12U, ~count);
    err = flash->write(flash->ctx, CHBOOT_ROLLBACK_OFFSET, raw, sizeof(raw));
    if (err == CHBOOT_OK) {
        err = read_rollback_floor(flash, &verified);
    }
    return err == CHBOOT_OK && verified != count ? CHBOOT_ERR_FLASH : err;
}
#endif

static chboot_err_t boot_slot0(chboot_image_header_t *out_hdr)
{
    flash_slot_t slot;
    slot_trailer_t trailer;
    chboot_err_t err = open_slot0(&slot);
#if CHBOOT_ANTI_ROLLBACK
    uint32_t floor;
#endif

    if (err == CHBOOT_OK) {
        err = read_primary(&slot, &trailer);
    }
#if CHBOOT_ANTI_ROLLBACK
    if (err == CHBOOT_OK) {
        err = read_rollback_floor(slot.flash, &floor);
        if (err == CHBOOT_OK && primary_hdr.sec_cnt < floor) {
            return CHBOOT_ERR_ROLLBACK;
        }
    }
#endif
#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_SINGLE
    if (err == CHBOOT_OK && !trailer_confirmed(&trailer)) {
        err = chboot_trailer_confirm(slot.flash, slot.offset + slot.size);
    }
#endif
    if (err == CHBOOT_OK && out_hdr != NULL) {
        *out_hdr = primary_hdr;
    }
    return err;
}

#if CHBOOT_ANTI_ROLLBACK || CHBOOT_UPGRADE_MODE != CHBOOT_MODE_SINGLE
static bool retryable(chboot_err_t err)
{
    return err == CHBOOT_ERR_FLASH || err == CHBOOT_ERR_IO ||
           err == CHBOOT_ERR_TIMEOUT || err == CHBOOT_ERR_POWER_LOSS;
}
#endif

chboot_err_t chboot_check_rollback(const chboot_image_header_t *hdr, bool preserve)
{
#if CHBOOT_ANTI_ROLLBACK
    flash_slot_t slot;
    slot_trailer_t trailer;
    uint32_t floor;
    chboot_err_t err = open_slot0(&slot);

    if (err == CHBOOT_OK) {
        err = read_rollback_floor(slot.flash, &floor);
    }
    if (err != CHBOOT_OK) {
        return err;
    }
    if (hdr->sec_cnt < floor) {
        return CHBOOT_ERR_ROLLBACK;
    }
    err = read_primary(&slot, &trailer);
    if (retryable(err)) {
        return err;
    }
    if (err == CHBOOT_OK) {
        if (hdr->sec_cnt < primary_hdr.sec_cnt) {
            return CHBOOT_ERR_ROLLBACK;
        }
        if (preserve && primary_hdr.sec_cnt > floor) {
            return store_rollback_floor(slot.flash, primary_hdr.sec_cnt);
        }
    }
#else
    (void)hdr;
    (void)preserve;
#endif
    return CHBOOT_OK;
}

#if CHBOOT_UPGRADE_MODE != CHBOOT_MODE_SINGLE

static chboot_err_t erase_trailer(const flash_slot_t *slot)
{
    const chboot_flash_ops_t *f = slot->flash;

    chboot_port_wdg_feed();
    return f->erase(f->ctx, slot->offset + slot->size - f->sector_size, f->sector_size);
}

static chboot_err_t discard_pending(const flash_slot_t *slot, chboot_err_t reason)
{
    chboot_notify_error(reason);
    if (retryable(reason)) {
        return reason;
    }
    return erase_trailer(slot);
}

#if CHBOOT_EXT_SWAP_ENCRYPT
static chboot_err_t verify_pending(const flash_slot_t *src, const flash_slot_t *dst,
                                   chboot_image_header_t *hdr, uint8_t nonce[CHBOOT_EXT_NONCE_SIZE])
{
    chboot_err_t err = chboot_ext_read_nonce(src->flash, src->offset + src->size, nonce);

    if (err == CHBOOT_OK) {
        err = chboot_ext_verify_image(src->flash, src->offset, src->size, nonce, hdr);
    }
    if (err == CHBOOT_OK &&
        hdr->raw_size > dst->size - dst->flash->sector_size - CHBOOT_HEADER_SIZE) {
        err = CHBOOT_ERR_SIZE;
    }
    return err == CHBOOT_OK ? chboot_check_rollback(hdr, false) : err;
}
#else
static chboot_err_t verify_pending(const flash_slot_t *src, const flash_slot_t *dst,
                                   chboot_image_header_t *hdr)
{
    const chboot_flash_ops_t *f = src->flash;
    chboot_err_t err = f->read(f->ctx, src->offset, hdr, sizeof(*hdr));

    if (err == CHBOOT_OK) {
        err = chboot_check_image_header(hdr);
    }
    if (err != CHBOOT_OK) {
        return err;
    }
    if (hdr->raw_size > dst->size - dst->flash->sector_size - CHBOOT_HEADER_SIZE) {
        return CHBOOT_ERR_SIZE;
    }
    if ((hdr->flags & CHBOOT_IMG_FLAG_CONTAINER) != 0U) {
        err = chboot_verify_container_image(src->device, src->offset, src->size, hdr);
    } else {
        err = chboot_verify_slot_image(src->device, src->offset, src->size, hdr);
    }
    if (err == CHBOOT_OK) {
        err = chboot_check_rollback(hdr, false);
    }
    if (err == CHBOOT_OK && (hdr->flags & CHBOOT_IMG_FLAG_CONTAINER) != 0U) {
        /* A valid envelope may contain an incompatible key or encoded stream. */
        err = chboot_copy_image(f, src->offset, NULL, 0U, 0U, hdr, CHBOOT_STAGE_VERIFY);
    }
    return err;
}
#endif

#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_OVERWRITE
#define OVERWRITE_CLEANUP_TAG UINT32_C(0x4F57434C)
#define OVERWRITE_CLEANUP_OFF CHBOOT_TRAILER_TRIAL_BOOT_OFF_FROM_END
#define OVERWRITE_CLEANUP_DONE_OFF CHBOOT_TRAILER_SWAP_INFO_OFF_FROM_END

static chboot_err_t read_cleanup(const flash_slot_t *slot, uint32_t *size)
{
    const chboot_flash_ops_t *flash = slot->flash;
    const uint32_t at = slot->offset + slot->size - OVERWRITE_CLEANUP_OFF;
    uint8_t raw[2U * TRAILER_CELL] __attribute__((aligned(16)));
    chboot_err_t err = flash->read(flash->ctx, at, raw, sizeof(raw));

    *size = 0U;
    if (err == CHBOOT_OK && raw[TRAILER_CELL] != CHBOOT_FLAG_SET &&
        get_le32(raw) == OVERWRITE_CLEANUP_TAG && get_le32(raw + 8U) == ~OVERWRITE_CLEANUP_TAG &&
        (get_le32(raw + 4U) ^ get_le32(raw + 12U)) == UINT32_MAX) {
        *size = get_le32(raw + 4U);
    }
    return err;
}

static chboot_err_t cleanup_slot1(const flash_slot_t *src, const flash_slot_t *dst, uint32_t size)
{
    const chboot_flash_ops_t *flash = src->flash;
    const uint32_t sector = flash->sector_size;
    chboot_err_t err = CHBOOT_OK;

    if (size <= CHBOOT_HEADER_SIZE || size > src->size - sector) {
        return CHBOOT_ERR_SIZE;
    }
    for (uint32_t pos = 0U; err == CHBOOT_OK && pos < src->size; pos += sector) {
        chboot_port_wdg_feed();
        err = flash->erase(flash->ctx, src->offset + pos, sector);
    }
    if (err == CHBOOT_OK) {
        err = set_trailer_flag(dst->flash, dst->offset + dst->size, OVERWRITE_CLEANUP_DONE_OFF);
    }
    return err;
}

static chboot_err_t start_cleanup(const flash_slot_t *src, const flash_slot_t *dst, uint32_t size)
{
    const uint32_t at = dst->offset + dst->size - OVERWRITE_CLEANUP_OFF;
    uint8_t raw[TRAILER_CELL] __attribute__((aligned(16)));
    chboot_err_t err;

    put_le32(raw, OVERWRITE_CLEANUP_TAG);
    put_le32(raw + 4U, size);
    put_le32(raw + 8U, ~OVERWRITE_CLEANUP_TAG);
    put_le32(raw + 12U, ~size);
    err = write_trailer_cell(dst->flash, at, raw);
    return err == CHBOOT_OK ? cleanup_slot1(src, dst, size) : err;
}
#endif

#if !CHBOOT_EXT_SWAP_ENCRYPT
static chboot_err_t overwrite_slot(const flash_slot_t *src, const flash_slot_t *dst,
                                   const chboot_image_header_t *hdr)
{
    chboot_err_t err = chboot_copy_image(src->flash, src->offset, dst->flash, dst->offset,
                                        dst->size, hdr, CHBOOT_STAGE_SWAP);

    if (err == CHBOOT_OK) {
        err = chboot_verify_slot_image(dst->device, dst->offset, dst->size, NULL);
    }
    if (err == CHBOOT_OK) {
        err = chboot_trailer_confirm(dst->flash, dst->offset + dst->size);
    }
#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_OVERWRITE
#if CHBOOT_ANTI_ROLLBACK
    if (err == CHBOOT_OK) {
        uint32_t floor;

        err = read_rollback_floor(dst->flash, &floor);
        if (err == CHBOOT_OK && hdr->sec_cnt > floor) {
            err = store_rollback_floor(dst->flash, hdr->sec_cnt);
        }
    }
#endif
    if (err == CHBOOT_OK) {
        err = start_cleanup(src, dst, CHBOOT_HEADER_SIZE + hdr->payload_size + hdr->tlv_tot_size);
    }
#else
    if (err == CHBOOT_OK) {
        err = erase_trailer(src);
    }
#endif
    return err;
}
#endif

#endif

#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_SWAP

enum {
    SWAP_START = 0U,
    SWAP_CLEARED = 4U,
    SWAP_SEAL = 0xA5U
};

typedef struct {
    uint32_t size;
    uint16_t sector;
    uint8_t phase;
    uint8_t mode;
} swap_record_t;

#if CHBOOT_EXT_SWAP_ENCRYPT
#define SWAP_META_DATA_BYTES (2U * CHBOOT_EXT_NONCE_SIZE + 8U)
#define SWAP_META_BYTES (2U * SWAP_META_DATA_BYTES)

typedef struct {
    uint8_t nonce_new[CHBOOT_EXT_NONCE_SIZE];
    uint8_t nonce_old[CHBOOT_EXT_NONCE_SIZE];
    uint32_t new_size;
    uint32_t old_size;
} swap_metadata_t;

typedef struct {
    chboot_ext_cipher_t input;
    chboot_ext_cipher_t output;
} swap_ciphers_t;
#endif

typedef struct {
    flash_slot_t slot0;
    flash_slot_t slot1;
    uint32_t sector_size;
    uint32_t max_size;
    uint32_t journal_start;
    uint32_t journal_limit;
    uint32_t status_at;
#if CHBOOT_EXT_SWAP_ENCRYPT
    swap_metadata_t meta;
#endif
} swap_layout_t;

static union {
    chboot_image_header_t hdr;
    uint8_t bytes[CHBOOT_HEADER_SIZE];
} sector_buf __attribute__((aligned(16)));

static chboot_err_t open_swap(swap_layout_t *layout, const flash_slot_t *slot0, const flash_slot_t *slot1)
{
    const chboot_flash_ops_t *f = slot0->flash;
    const uint32_t sector_size = f->sector_size;
    const uint32_t size = slot0->size < slot1->size ? slot0->size : slot1->size;

    if (sector_size != slot1->flash->sector_size ||
        sector_size < TRAILER_CLEARED_OFF + 2U * TRAILER_CELL ||
        CHBOOT_SCRATCH_OFFSET > f->size || CHBOOT_SCRATCH_SIZE > f->size - CHBOOT_SCRATCH_OFFSET ||
        CHBOOT_SCRATCH_SIZE / sector_size < 2U || CHBOOT_SCRATCH_OFFSET % sector_size != 0U ||
        CHBOOT_SCRATCH_OFFSET < slot0->offset + slot0->size ||
        (slot1->device == slot0->device && CHBOOT_SCRATCH_OFFSET < slot1->offset + slot1->size)) {
        return CHBOOT_ERR_SIZE;
    }
    layout->slot0 = *slot0;
    layout->slot1 = *slot1;
    layout->sector_size = sector_size;
    layout->max_size = size - sector_size;
    layout->journal_start = slot0->offset + slot0->size - sector_size;
    layout->journal_limit = slot0->offset + slot0->size - TRAILER_CLEARED_OFF;
    layout->status_at = CHBOOT_SCRATCH_OFFSET + sector_size;
#if CHBOOT_EXT_SWAP_ENCRYPT
    layout->journal_start += SWAP_META_BYTES;
    if (layout->journal_start >= layout->journal_limit ||
        layout->journal_limit - layout->journal_start < 2U * TRAILER_CELL) {
        return CHBOOT_ERR_SIZE;
    }
#endif
    return CHBOOT_OK;
}

static bool valid_record(const swap_layout_t *layout, const swap_record_t *r)
{
    return r->size >= layout->sector_size && r->size <= layout->max_size &&
           r->size % layout->sector_size == 0U &&
           r->sector < r->size / layout->sector_size &&
           r->mode >= CHBOOT_SWAP_TEST && r->mode <= CHBOOT_SWAP_REVERT &&
           r->phase <= SWAP_CLEARED;
}

static void map_record_polarity(const chboot_flash_ops_t *flash, uint8_t bytes[TRAILER_CELL])
{
    const uint32_t mask = chboot_flash_erased_word(flash) ^ UINT32_MAX;

    /* Keep the journal's complementary fields complementary in the cells. */
    for (size_t i = 0U; i < TRAILER_CELL; ++i) {
        bytes[i] ^= (uint8_t)(mask >> (8U * (i & 3U)));
    }
}

static chboot_err_t read_record(const swap_layout_t *layout, uint32_t offset, swap_record_t *r,
                                bool *valid, bool *blank)
{
    const chboot_flash_ops_t *f = layout->slot0.flash;
    uint8_t bytes[TRAILER_CELL] __attribute__((aligned(16)));
    chboot_err_t err = f->read(f->ctx, offset, bytes, sizeof(bytes));
    size_t i;
    uint8_t phase_mode;

    if (err != CHBOOT_OK) {
        return err;
    }
    map_record_polarity(f, bytes);
    *valid = false;
    *blank = true;
    for (i = 0U; i < sizeof(bytes); ++i) {
        if (bytes[i] != 0xFFU) {
            *blank = false;
            break;
        }
    }
    r->sector = (uint16_t)((uint16_t)bytes[0] | (uint16_t)bytes[1] << 8);
    r->phase = bytes[2];
    r->size = get_le32(bytes + 4U);
    r->mode = bytes[8];
    if (bytes[3] != SWAP_SEAL || !valid_record(layout, r)) {
        return CHBOOT_OK;
    }
    phase_mode = (uint8_t)((r->phase << 4) | r->mode);
    if ((bytes[9] ^ bytes[0]) != 0xFFU || (bytes[10] ^ bytes[1]) != 0xFFU ||
        (get_le32(bytes + 11U) ^ r->size) != UINT32_MAX ||
        (bytes[15] ^ phase_mode) != 0xFFU) {
        return CHBOOT_OK;
    }
    *valid = true;
    return CHBOOT_OK;
}

static chboot_err_t write_record(const swap_layout_t *layout, uint32_t offset, const swap_record_t *r)
{
    const chboot_flash_ops_t *f = layout->slot0.flash;
    uint8_t bytes[TRAILER_CELL] __attribute__((aligned(16)));

    bytes[0] = (uint8_t)r->sector;
    bytes[1] = (uint8_t)(r->sector >> 8);
    bytes[2] = r->phase;
    bytes[3] = SWAP_SEAL;
    put_le32(bytes + 4U, r->size);
    bytes[8] = r->mode;
    /* A partial program or erase cannot turn a sealed record into another record. */
    bytes[9] = (uint8_t)~bytes[0];
    bytes[10] = (uint8_t)~bytes[1];
    put_le32(bytes + 11U, ~r->size);
    bytes[15] = (uint8_t)~((r->phase << 4) | r->mode);
    map_record_polarity(f, bytes);
    chboot_port_wdg_feed();
    return f->write(f->ctx, offset, bytes, sizeof(bytes));
}

#if CHBOOT_EXT_SWAP_ENCRYPT
static void map_metadata_polarity(const chboot_flash_ops_t *flash, uint8_t bytes[SWAP_META_BYTES])
{
    for (size_t pos = 0U; pos < SWAP_META_BYTES; pos += TRAILER_CELL) {
        map_record_polarity(flash, bytes + pos);
    }
}

static chboot_err_t read_metadata(swap_layout_t *layout, uint32_t offset, uint32_t swap_size, bool *valid)
{
    const chboot_flash_ops_t *flash = layout->slot0.flash;
    uint8_t bytes[SWAP_META_BYTES] __attribute__((aligned(16)));
    uint32_t new_size;
    uint32_t old_size;
    uint32_t span;
    chboot_err_t err = flash->read(flash->ctx, offset, bytes, sizeof(bytes));

    *valid = false;
    if (err != CHBOOT_OK) {
        return err;
    }
    map_metadata_polarity(flash, bytes);
    for (size_t i = 0U; i < SWAP_META_DATA_BYTES; ++i) {
        if ((bytes[i] ^ bytes[i + SWAP_META_DATA_BYTES]) != 0xFFU) {
            return CHBOOT_OK;
        }
    }
    new_size = get_le32(bytes + 2U * CHBOOT_EXT_NONCE_SIZE);
    old_size = get_le32(bytes + 2U * CHBOOT_EXT_NONCE_SIZE + 4U);
    span = old_size > new_size ? old_size : new_size;
    if (new_size <= CHBOOT_HEADER_SIZE ||
        (old_size != 0U && old_size <= CHBOOT_HEADER_SIZE) ||
        span > swap_size || span <= swap_size - layout->sector_size) {
        return CHBOOT_OK;
    }
    memcpy(layout->meta.nonce_new, bytes, CHBOOT_EXT_NONCE_SIZE);
    memcpy(layout->meta.nonce_old, bytes + CHBOOT_EXT_NONCE_SIZE, CHBOOT_EXT_NONCE_SIZE);
    layout->meta.new_size = new_size;
    layout->meta.old_size = old_size;
    *valid = true;
    return CHBOOT_OK;
}

static chboot_err_t write_metadata(const swap_layout_t *layout, uint32_t offset)
{
    const chboot_flash_ops_t *flash = layout->slot0.flash;
    uint8_t bytes[SWAP_META_BYTES] __attribute__((aligned(16)));

    memcpy(bytes, layout->meta.nonce_new, CHBOOT_EXT_NONCE_SIZE);
    memcpy(bytes + CHBOOT_EXT_NONCE_SIZE, layout->meta.nonce_old, CHBOOT_EXT_NONCE_SIZE);
    put_le32(bytes + 2U * CHBOOT_EXT_NONCE_SIZE, layout->meta.new_size);
    put_le32(bytes + 2U * CHBOOT_EXT_NONCE_SIZE + 4U, layout->meta.old_size);
    for (size_t i = 0U; i < SWAP_META_DATA_BYTES; ++i) {
        bytes[i + SWAP_META_DATA_BYTES] = (uint8_t)~bytes[i];
    }
    map_metadata_polarity(flash, bytes);
    chboot_port_wdg_feed();
    return flash->write(flash->ctx, offset, bytes, sizeof(bytes));
}

static chboot_err_t read_checkpoint(swap_layout_t *layout, swap_record_t *record, bool *valid)
{
    bool blank;
    chboot_err_t err = read_record(layout, layout->status_at, record, valid, &blank);

    if (err == CHBOOT_OK && *valid) {
        err = read_metadata(layout, layout->status_at + TRAILER_CELL, record->size, valid);
    }
    return err;
}
#endif

static chboot_err_t reset_journal(const swap_layout_t *layout, const swap_record_t *record)
{
    const chboot_flash_ops_t *f = layout->slot0.flash;
    chboot_err_t err = erase_trailer(&layout->slot0);

#if CHBOOT_EXT_SWAP_ENCRYPT
    if (err == CHBOOT_OK) {
        err = write_metadata(layout, layout->journal_start - SWAP_META_BYTES);
    }
#endif
    if (err == CHBOOT_OK) {
        err = write_record(layout, layout->journal_start, record);
    }
    if (err == CHBOOT_OK) {
        err = f->erase(f->ctx, layout->status_at, layout->sector_size);
    }
    return err;
}

static chboot_err_t checkpoint(const swap_layout_t *layout, const swap_record_t *record)
{
    const chboot_flash_ops_t *f = layout->slot0.flash;
#if CHBOOT_EXT_SWAP_ENCRYPT
    chboot_port_wdg_feed();
#endif
    chboot_err_t err = f->erase(f->ctx, layout->status_at, layout->sector_size);

    /* Scratch status owns the transaction until the Slot 0 journal is durable. */
#if CHBOOT_EXT_SWAP_ENCRYPT
    if (err == CHBOOT_OK) {
        err = write_metadata(layout, layout->status_at + TRAILER_CELL);
    }
#endif
    if (err == CHBOOT_OK) {
        err = write_record(layout, layout->status_at, record);
    }
    if (err == CHBOOT_OK) {
        err = reset_journal(layout, record);
    }
    return err;
}

static chboot_err_t restore_journal(
#if !CHBOOT_EXT_SWAP_ENCRYPT
                                    const
#endif
                                    swap_layout_t *layout)
{
    swap_record_t record;
    bool valid;
#if CHBOOT_EXT_SWAP_ENCRYPT
    chboot_err_t err = read_checkpoint(layout, &record, &valid);
#else
    bool blank;
    chboot_err_t err = read_record(layout, layout->status_at, &record, &valid, &blank);
#endif

    if (err == CHBOOT_OK && valid) {
        err = reset_journal(layout, &record);
    }
    return err;
}

static chboot_err_t find_progress(const swap_layout_t *layout, swap_record_t *record,
                                  uint32_t *record_at, bool *active)
{
    swap_record_t candidate;
    bool valid;
    bool blank;
    chboot_err_t err;

    *active = false;
    for (*record_at = layout->journal_start; *record_at < layout->journal_limit; *record_at += TRAILER_CELL) {
        err = read_record(layout, *record_at, &candidate, &valid, &blank);
        if (err != CHBOOT_OK) {
            return err;
        }
        if (blank) {
            break;
        }
        if (valid) {
            *record = candidate;
            *active = true;
        }
        chboot_port_wdg_feed();
    }
    if (*active && record->sector == 0U && record->phase == CHBOOT_PHASE_SCRATCH_TO_S1) {
        err = read_record(layout, layout->journal_limit, &candidate, &valid, &blank);
        if (err != CHBOOT_OK) {
            return err;
        }
        if (valid && candidate.phase == SWAP_CLEARED && candidate.sector == 0U &&
            candidate.size == record->size && candidate.mode == record->mode) {
            *active = false;
        }
    }
    return CHBOOT_OK;
}

#if CHBOOT_EXT_SWAP_ENCRYPT
static chboot_err_t copy_sector(const chboot_flash_ops_t *src, uint32_t from,
                                const chboot_flash_ops_t *dst, uint32_t to, uint32_t offset,
                                uint32_t image_size, chboot_ext_cipher_t *cipher)
{
    uint32_t len = offset < image_size ? image_size - offset : 0U;
    chboot_err_t err;

    if (len > dst->sector_size) {
        len = dst->sector_size;
    }
    chboot_port_wdg_feed();
    err = dst->erase(dst->ctx, to, dst->sector_size);
    for (uint32_t pos = 0U; err == CHBOOT_OK && pos < len; pos += sizeof(sector_buf.bytes)) {
        size_t n = len - pos < sizeof(sector_buf.bytes) ? len - pos : sizeof(sector_buf.bytes);

        err = src->read(src->ctx, from + pos, sector_buf.bytes, n);
        if (err == CHBOOT_OK) {
            if (cipher != NULL) {
                chboot_ext_cipher_crypt(cipher, offset + pos, sector_buf.bytes, n);
            }
            if (n % dst->write_align != 0U) {
                const uint32_t erased = chboot_flash_erased_word(dst);

                do {
                    sector_buf.bytes[n] = (uint8_t)(erased >> (8U * (n & 3U)));
                    ++n;
                } while (n % dst->write_align != 0U);
            }
            err = dst->write(dst->ctx, to + pos, sector_buf.bytes, n);
        }
        chboot_port_wdg_feed();
    }
    return err;
}
#else
static chboot_err_t copy_sector(const chboot_flash_ops_t *src, uint32_t from,
                                const chboot_flash_ops_t *dst, uint32_t to, bool normalize)
{
    const uint32_t size = dst->sector_size;
    uint32_t pos;
    size_t n;
    chboot_err_t err = dst->erase(dst->ctx, to, size);

    for (pos = 0U; err == CHBOOT_OK && pos < size; pos += (uint32_t)n) {
        n = size - pos < sizeof(sector_buf.bytes) ? size - pos : sizeof(sector_buf.bytes);
        err = src->read(src->ctx, from + pos, sector_buf.bytes, n);
        if (err == CHBOOT_OK) {
            if (normalize && pos == 0U && n == sizeof(sector_buf.hdr) &&
                (sector_buf.hdr.flags & CHBOOT_IMG_FLAG_CONTAINER) != 0U) {
                chboot_normalize_image_header(&sector_buf.hdr);
            }
            err = dst->write(dst->ctx, to + pos, sector_buf.bytes, n);
        }
        chboot_port_wdg_feed();
    }
    return err;
}
#endif

static chboot_err_t finish_swap(const swap_layout_t *layout, const swap_record_t *record)
{
    const chboot_flash_ops_t *f = layout->slot0.flash;
    const uint32_t end = layout->slot0.offset + layout->slot0.size;
    swap_record_t cleared = *record;
    chboot_err_t err;

    err = write_trailer(f, end, CHBOOT_TRAILER_SWAP_INFO_OFF_FROM_END,
                        UINT32_C(0xFFFFFF00) | record->mode, record->size);
    if (err == CHBOOT_OK) {
        if (record->mode == CHBOOT_SWAP_TEST) {
            err = set_trailer_flag(f, end, CHBOOT_TRAILER_COPY_DONE_OFF_FROM_END);
            if (err == CHBOOT_OK) {
                err = set_trailer_magic(f, end);
            }
        } else {
            err = chboot_trailer_confirm(f, end);
        }
    }
    if (err == CHBOOT_OK) {
        err = erase_trailer(&layout->slot1);
    }
#if CHBOOT_EXT_SWAP_ENCRYPT
    const bool revert = record->mode == CHBOOT_SWAP_REVERT;

    if (err == CHBOOT_OK && (revert || layout->meta.old_size != 0U)) {
        err = chboot_ext_write_nonce(layout->slot1.flash, layout->slot1.offset + layout->slot1.size,
                                      revert ? layout->meta.nonce_new : layout->meta.nonce_old);
    }
#endif
    if (err == CHBOOT_OK) {
        cleared.phase = SWAP_CLEARED;
        err = write_record(layout, layout->journal_limit, &cleared);
    }
    return err;
}

#if CHBOOT_EXT_SWAP_ENCRYPT
static chboot_err_t exchange_sectors(const swap_layout_t *layout, swap_record_t record,
                                      uint32_t record_at, swap_ciphers_t *ciphers)
#else
static chboot_err_t execute_swap(const swap_layout_t *layout, swap_record_t record, uint32_t record_at)
#endif
{
    const chboot_flash_ops_t *f0 = layout->slot0.flash;
    const chboot_flash_ops_t *f1 = layout->slot1.flash;
    const uint32_t sectors = record.size / layout->sector_size;
    const chboot_stage_t stage = record.mode == CHBOOT_SWAP_REVERT ? CHBOOT_STAGE_ROLLBACK : CHBOOT_STAGE_SWAP;
#if CHBOOT_EXT_SWAP_ENCRYPT
    const bool revert = record.mode == CHBOOT_SWAP_REVERT;
    const uint32_t input_size = revert ? layout->meta.old_size : layout->meta.new_size;
    const uint32_t output_size = revert ? layout->meta.new_size : layout->meta.old_size;
#endif
    uint32_t pos;
    chboot_err_t err;

    for (;;) {
        if (record.phase == CHBOOT_PHASE_SCRATCH_TO_S1) {
            chboot_notify_progress(stage, (uint8_t)(100U * (sectors - record.sector) / sectors));
            if (record.sector == 0U) {
                return finish_swap(layout, &record);
            }
        }
        if (record_at == layout->journal_limit) {
            err = checkpoint(layout, &record);
            if (err != CHBOOT_OK) {
                return err;
            }
            record_at = layout->journal_start + TRAILER_CELL;
        }
        pos = (uint32_t)record.sector * layout->sector_size;
        switch (record.phase) {
        case CHBOOT_PHASE_S0_TO_SCRATCH:
#if CHBOOT_EXT_SWAP_ENCRYPT
            err = copy_sector(f1, layout->slot1.offset + pos, f0, layout->slot0.offset + pos,
                              pos, input_size, &ciphers->input);
#else
            err = copy_sector(f1, layout->slot1.offset + pos, f0, layout->slot0.offset + pos,
                              record.sector == 0U);
#endif
            record.phase = CHBOOT_PHASE_S1_TO_S0;
            break;
        case CHBOOT_PHASE_S1_TO_S0:
#if CHBOOT_EXT_SWAP_ENCRYPT
            err = copy_sector(f0, CHBOOT_SCRATCH_OFFSET, f1, layout->slot1.offset + pos,
                              pos, output_size, &ciphers->output);
#else
            err = copy_sector(f0, CHBOOT_SCRATCH_OFFSET, f1, layout->slot1.offset + pos, false);
#endif
            record.phase = CHBOOT_PHASE_SCRATCH_TO_S1;
            break;
        case CHBOOT_PHASE_SCRATCH_TO_S1:
            --record.sector;
            pos -= layout->sector_size;
            /* fall through */
        case SWAP_START:
#if CHBOOT_EXT_SWAP_ENCRYPT
            err = copy_sector(f0, layout->slot0.offset + pos, f0, CHBOOT_SCRATCH_OFFSET,
                              0U, layout->sector_size, NULL);
#else
            err = copy_sector(f0, layout->slot0.offset + pos, f0, CHBOOT_SCRATCH_OFFSET, false);
#endif
            record.phase = CHBOOT_PHASE_S0_TO_SCRATCH;
            break;
        default:
            return CHBOOT_ERR_STATE;
        }
        if (err == CHBOOT_OK) {
            err = write_record(layout, record_at, &record);
        }
        if (err != CHBOOT_OK) {
            return err;
        }
        record_at += TRAILER_CELL;
    }
}

#if CHBOOT_EXT_SWAP_ENCRYPT
static chboot_err_t execute_swap(const swap_layout_t *layout, swap_record_t record, uint32_t record_at)
{
    const bool revert = record.mode == CHBOOT_SWAP_REVERT;
    swap_ciphers_t ciphers;
    chboot_err_t err;

    if ((revert || record.mode == CHBOOT_SWAP_TEST) && layout->meta.old_size == 0U) {
        return CHBOOT_ERR_STATE;
    }
    err = chboot_ext_cipher_init(&ciphers.input, revert ? layout->meta.nonce_old : layout->meta.nonce_new);
    if (err == CHBOOT_OK && layout->meta.old_size != 0U) {
        err = chboot_ext_cipher_init(&ciphers.output, revert ? layout->meta.nonce_new : layout->meta.nonce_old);
    }
    if (err == CHBOOT_OK) {
        err = exchange_sectors(layout, record, record_at, &ciphers);
    }
    chboot_ext_cipher_clear(&ciphers.input);
    chboot_ext_cipher_clear(&ciphers.output);
    return err;
}
#endif

static chboot_err_t start_swap(const swap_layout_t *layout, uint8_t mode, uint32_t sectors)
{
    swap_record_t record;
    chboot_err_t err;

    if (sectors == 0U || sectors - 1U > UINT16_MAX ||
        sectors > layout->max_size / layout->sector_size) {
        return CHBOOT_ERR_SIZE;
    }
    record = (swap_record_t){sectors * layout->sector_size, (uint16_t)(sectors - 1U), SWAP_START, mode};
    err = checkpoint(layout, &record);
    if (err != CHBOOT_OK) {
        return err;
    }
    return execute_swap(layout, record, layout->journal_start + TRAILER_CELL);
}

static bool trial_pending(const slot_trailer_t *trailer)
{
    return trailer->magic == CHBOOT_TRAILER_MAGIC &&
           trailer->copy_done == CHBOOT_FLAG_SET &&
           trailer->image_ok != CHBOOT_FLAG_SET && trailer->swap_mode == CHBOOT_SWAP_TEST;
}

static chboot_err_t finish_trial(swap_layout_t *layout, const slot_trailer_t *trailer,
                                 chboot_image_header_t *out_hdr)
{
    const flash_slot_t *slot0 = &layout->slot0;
    const flash_slot_t *slot1 = &layout->slot1;
    const uint32_t size = trailer->swap_size;
    chboot_err_t err;

    if (!trailer->trial_booted) {
        err = chboot_verify_slot_image(slot0->device, slot0->offset, slot0->size, out_hdr);
        if (err == CHBOOT_OK) {
            return CHBOOT_OK;
        }
        if (retryable(err)) {
            return err;
        }
        chboot_notify_error(err);
    }
    if (size == 0U || size > layout->max_size || (size % layout->sector_size) != 0U) {
        return CHBOOT_ERR_SIZE;
    }
#if CHBOOT_EXT_SWAP_ENCRYPT
    bool valid;

    err = read_metadata(layout, layout->journal_start - SWAP_META_BYTES, size, &valid);
    if (err == CHBOOT_OK && (!valid || layout->meta.old_size == 0U)) {
        err = CHBOOT_ERR_STATE;
    }
    if (err == CHBOOT_OK) {
        err = chboot_ext_verify_image(slot1->flash, slot1->offset, slot1->size,
                                      layout->meta.nonce_old, &pending_hdr);
    }
    if (err == CHBOOT_OK && CHBOOT_HEADER_SIZE + pending_hdr.raw_size != layout->meta.old_size) {
        err = CHBOOT_ERR_SIZE;
    }
    if (err == CHBOOT_OK) {
        /* Reverse output uses a separate counter stream from staging. */
        chboot_ext_image_nonce(&pending_hdr, layout->meta.nonce_old, layout->meta.nonce_new);
    }
#else
    err = chboot_verify_slot_image(slot1->device, slot1->offset, slot1->size, NULL);
#endif
    if (err == CHBOOT_OK) {
        err = start_swap(layout, CHBOOT_SWAP_REVERT, size / layout->sector_size);
    }
    if (err == CHBOOT_OK) {
        err = boot_slot0(out_hdr);
    }
    return err;
}

static chboot_err_t install_swap(swap_layout_t *layout, const chboot_image_header_t *hdr,
                                 uint8_t mode)
{
    uint32_t size = CHBOOT_HEADER_SIZE + hdr->raw_size;
    const uint32_t sector_size = layout->sector_size;
    chboot_err_t err = boot_slot0(NULL);

    if (retryable(err)) {
        return err;
    }
#if CHBOOT_EXT_SWAP_ENCRYPT
    layout->meta.new_size = size;
    layout->meta.old_size = 0U;
    memset(layout->meta.nonce_old, 0, sizeof(layout->meta.nonce_old));
#endif
    if (err == CHBOOT_OK) {
#if CHBOOT_EXT_SWAP_ENCRYPT
        layout->meta.old_size = CHBOOT_HEADER_SIZE + primary_hdr.raw_size;
        chboot_ext_image_nonce(&primary_hdr, layout->meta.nonce_new, layout->meta.nonce_old);
#endif
        if (size < CHBOOT_HEADER_SIZE + primary_hdr.raw_size) {
            size = CHBOOT_HEADER_SIZE + primary_hdr.raw_size;
        }
    } else {
        mode = CHBOOT_SWAP_PERM;
    }
#if !CHBOOT_EXT_SWAP_ENCRYPT
    if ((hdr->flags & SWAP_TRANSFORMS) != 0U ||
        ((hdr->flags & CHBOOT_IMG_FLAG_CONTAINER) != 0U && sector_size < CHBOOT_HEADER_SIZE)) {
        if (mode == CHBOOT_SWAP_TEST) {
            return discard_pending(&layout->slot1, CHBOOT_ERR_UNSUPPORTED);
        }
        return overwrite_slot(&layout->slot1, &layout->slot0, hdr);
    }
#endif
    if (size > layout->max_size) {
        return discard_pending(&layout->slot1, CHBOOT_ERR_SIZE);
    }
    return start_swap(layout, mode, (size - 1U) / sector_size + 1U);
}

#endif

chboot_err_t chboot_stage_allowed(void)
{
#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_SWAP
    flash_slot_t slot0;
    flash_slot_t slot1;
    slot_trailer_t trailer;
    swap_layout_t layout;
    swap_record_t record;
    uint32_t record_at;
    bool active;
#if !CHBOOT_EXT_SWAP_ENCRYPT
    bool blank;
#endif
    chboot_err_t err = open_slot0(&slot0);

    if (err == CHBOOT_OK) {
        err = open_slot(&slot1, SLOT1_DEV, CHBOOT_SLOT1_OFFSET, CHBOOT_SLOT1_SIZE);
    }
    if (err == CHBOOT_OK) {
        err = open_swap(&layout, &slot0, &slot1);
    }
    if (err == CHBOOT_OK) {
#if CHBOOT_EXT_SWAP_ENCRYPT
        err = read_checkpoint(&layout, &record, &active);
#else
        err = read_record(&layout, layout.status_at, &record, &active, &blank);
#endif
    }
    if (err != CHBOOT_OK || active) {
        return err != CHBOOT_OK ? err : CHBOOT_ERR_STATE;
    }
    err = find_progress(&layout, &record, &record_at, &active);
    if (err == CHBOOT_OK && !active) {
        err = read_trailer(&slot0, &trailer);
        if (err == CHBOOT_OK) {
            active = trial_pending(&trailer);
        }
    }
    return err == CHBOOT_OK && active ? CHBOOT_ERR_STATE : err;
#elif CHBOOT_UPGRADE_MODE == CHBOOT_MODE_OVERWRITE
    flash_slot_t slot0;
    uint32_t cleanup_size;
    chboot_err_t err = open_slot0(&slot0);

    if (err == CHBOOT_OK) {
        err = read_cleanup(&slot0, &cleanup_size);
    }
    return err == CHBOOT_OK && cleanup_size != 0U ? CHBOOT_ERR_STATE : err;
#else
    return CHBOOT_OK;
#endif
}

chboot_err_t chboot_arm_trial_boot(void)
{
#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_SWAP
    flash_slot_t slot0;
    slot_trailer_t trailer;
    uint8_t target[TRAILER_CELL] __attribute__((aligned(16)));
    chboot_err_t err = open_slot0(&slot0);

    if (err == CHBOOT_OK) {
        err = read_trailer(&slot0, &trailer);
    }
    if (err == CHBOOT_OK && trial_pending(&trailer) && !trailer.trial_booted) {
        const uint32_t offset = slot0.offset + slot0.size - CHBOOT_TRAILER_TRIAL_BOOT_OFF_FROM_END;

        /* A prefix-only program must leave the trial unarmed. */
        memset(target, 0xFF, sizeof(target));
        target[TRAILER_CELL - 1U] = CHBOOT_FLAG_SET;
        err = write_trailer_cell(slot0.flash, offset, target);
    }
    return err;
#else
    return CHBOOT_OK;
#endif
}

chboot_err_t chboot_prepare_upgrade(chboot_image_header_t *out_hdr)
{
#if CHBOOT_UPGRADE_MODE != CHBOOT_MODE_SINGLE
    flash_slot_t slot0;
    flash_slot_t slot1;
    slot_trailer_t t1;
    chboot_err_t err = open_slot0(&slot0);
#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_SWAP
    swap_layout_t layout;
    swap_record_t record;
    slot_trailer_t t0;
    uint32_t record_at;
    bool active;
#else
    uint32_t cleanup_size;
#endif

    if (err != CHBOOT_OK) {
        return err;
    }
    err = open_slot(&slot1, SLOT1_DEV, CHBOOT_SLOT1_OFFSET, CHBOOT_SLOT1_SIZE);
    if (err != CHBOOT_OK) {
        chboot_notify_error(err);
        return boot_slot0(out_hdr);
    }
    if (slot0.device == slot1.device && slot0.offset < slot1.offset + slot1.size &&
        slot1.offset < slot0.offset + slot0.size) {
        return CHBOOT_ERR_SIZE;
    }
#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_SWAP
    err = open_swap(&layout, &slot0, &slot1);
    if (err == CHBOOT_OK) {
        err = restore_journal(&layout);
    }
    if (err == CHBOOT_OK) {
        err = find_progress(&layout, &record, &record_at, &active);
    }
    if (err != CHBOOT_OK) {
        return err;
    }
    if (active) {
#if CHBOOT_EXT_SWAP_ENCRYPT
        bool valid;

        err = read_metadata(&layout, layout.journal_start - SWAP_META_BYTES, record.size, &valid);
        if (err != CHBOOT_OK || !valid) {
            return err == CHBOOT_OK ? CHBOOT_ERR_STATE : err;
        }
#endif
        err = execute_swap(&layout, record, record_at);
        if (err != CHBOOT_OK) {
            return err;
        }
    }
    err = read_trailer(&slot0, &t0);
    if (err != CHBOOT_OK) {
        return err;
    }
    if (trial_pending(&t0)) {
        return finish_trial(&layout, &t0, out_hdr);
    }
#else
    err = read_cleanup(&slot0, &cleanup_size);
    if (err != CHBOOT_OK) {
        return err;
    }
    if (cleanup_size != 0U) {
        err = boot_slot0(out_hdr);
        return err == CHBOOT_OK ? cleanup_slot1(&slot1, &slot0, cleanup_size) : err;
    }
#endif
    err = read_trailer(&slot1, &t1);
    if (err != CHBOOT_OK) {
        return err;
    }
    if (t1.magic == CHBOOT_TRAILER_MAGIC && t1.swap_mode != CHBOOT_SWAP_NONE) {
        if (t1.swap_mode == CHBOOT_SWAP_TEST || t1.swap_mode == CHBOOT_SWAP_PERM) {
#if CHBOOT_EXT_SWAP_ENCRYPT
            err = verify_pending(&slot1, &slot0, &pending_hdr, layout.meta.nonce_new);
#else
            err = verify_pending(&slot1, &slot0, &pending_hdr);
#endif
        } else {
            err = CHBOOT_ERR_STATE;
        }
        if (err != CHBOOT_OK) {
            err = discard_pending(&slot1, err);
        } else {
#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_SWAP
            err = install_swap(&layout, &pending_hdr, t1.swap_mode);
            if (err == CHBOOT_OK) {
                err = read_trailer(&slot0, &t0);
            }
            if (err == CHBOOT_OK && trial_pending(&t0)) {
                return finish_trial(&layout, &t0, out_hdr);
            }
#else
            err = overwrite_slot(&slot1, &slot0, &pending_hdr);
#endif
        }
        if (err != CHBOOT_OK) {
            return err;
        }
    }
#endif
    return boot_slot0(out_hdr);
}

chboot_err_t chboot_run_upgrade_engine(void)
{
    chboot_err_t err = chboot_prepare_upgrade(NULL);

    return err == CHBOOT_OK ? chboot_arm_trial_boot() : err;
}
