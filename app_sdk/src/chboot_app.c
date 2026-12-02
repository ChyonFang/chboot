#include "chboot_app.h"

#include <string.h>

#include "chboot_app_layout.h"
#include "chboot_port.h"
#include "chboot_types.h"

#define TRAILER_RECORD_SIZE 16U

typedef union {
    uint32_t words[TRAILER_RECORD_SIZE / sizeof(uint32_t)];
    uint8_t bytes[TRAILER_RECORD_SIZE];
} flash_record_t;

typedef struct {
    const chboot_flash_ops_t *flash;
    uint32_t offset;
    uint32_t size;
} app_slot_t;

static chboot_err_t get_slot(app_slot_t *slot, int dev, uint32_t offset, uint32_t size)
{
    const chboot_flash_ops_t *flash;

    if (size == 0U) {
        return CHBOOT_ERR_UNSUPPORTED;
    }
    flash = chboot_port_get_flash(dev);
    if (flash == NULL || flash->read == NULL || flash->write == NULL ||
        flash->erase == NULL || flash->sector_size < CHBOOT_TRAILER_TRIAL_BOOT_OFF_FROM_END ||
        flash->write_align == 0U || TRAILER_RECORD_SIZE % flash->write_align != 0U ||
        flash->erased_val != CHBOOT_FLAG_UNSET) {
        return CHBOOT_ERR_FLASH;
    }
    if (offset > flash->size || size > flash->size - offset ||
        offset % flash->sector_size != 0U || size % flash->sector_size != 0U ||
        flash->sector_size % TRAILER_RECORD_SIZE != 0U) {
        return CHBOOT_ERR_SIZE;
    }
    slot->flash = flash;
    slot->offset = offset;
    slot->size = size;
    return CHBOOT_OK;
}

static chboot_err_t get_slot0(app_slot_t *slot)
{
    return get_slot(slot, CHBOOT_FLASH_DEV_INTERNAL, CHBOOT_SLOT0_OFFSET, CHBOOT_SLOT0_SIZE);
}

static chboot_err_t get_slot1(app_slot_t *slot)
{
    int dev = CHBOOT_SLOT1_MEDIUM == CHBOOT_MEDIUM_EXT_SPI ?
              CHBOOT_FLASH_DEV_EXT_SPI : CHBOOT_FLASH_DEV_INTERNAL;

#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_SWAP
    if (!chboot_app_is_confirmed()) {
        return CHBOOT_ERR_STATE;
    }
#endif
#if CHBOOT_EXT_SWAP_ENCRYPT
    return CHBOOT_ERR_UNSUPPORTED;
#endif
    return get_slot(slot, dev, CHBOOT_SLOT1_OFFSET, CHBOOT_SLOT1_SIZE);
}

static uint32_t trailer_offset(const app_slot_t *slot, uint32_t from_end)
{
    return slot->offset + slot->size - from_end;
}

static chboot_err_t read_image_ok(const app_slot_t *slot, uint8_t *value)
{
    return slot->flash->read(slot->flash->ctx,
                            trailer_offset(slot, CHBOOT_TRAILER_IMG_OK_OFF_FROM_END), value, 1U);
}

static chboot_err_t program_record(const app_slot_t *slot, uint32_t from_end,
                                   const flash_record_t *record)
{
    const chboot_flash_ops_t *flash = slot->flash;
    const uint32_t offset = trailer_offset(slot, from_end);
    flash_record_t current;
    chboot_err_t err = flash->read(flash->ctx, offset, current.bytes, sizeof(current.bytes));

    if (err != CHBOOT_OK) {
        return err;
    }
    if (memcmp(current.bytes, record->bytes, sizeof(current.bytes)) == 0) {
        return CHBOOT_OK;
    }
    if (!chboot_flash_can_program(flash, current.bytes, record->bytes, sizeof(current.bytes))) {
        return CHBOOT_ERR_STATE;
    }
    return flash->write(flash->ctx, offset, record->bytes, sizeof(record->bytes));
}

chboot_err_t chboot_app_confirm(void)
{
    app_slot_t slot;
    flash_record_t record;
    uint8_t value;
    chboot_err_t err = get_slot0(&slot);

    if (err != CHBOOT_OK) {
        return err;
    }
    err = read_image_ok(&slot, &value);
    if (err != CHBOOT_OK || value == CHBOOT_FLAG_SET) {
        return err;
    }
    if (value != (uint8_t)chboot_flash_erased_word(slot.flash)) {
        return CHBOOT_ERR_STATE;
    }
    memset(record.bytes, CHBOOT_FLAG_UNSET, sizeof(record.bytes));
    record.bytes[0] = CHBOOT_FLAG_SET;
    return program_record(&slot, CHBOOT_TRAILER_IMG_OK_OFF_FROM_END, &record);
}

bool chboot_app_is_confirmed(void)
{
    app_slot_t slot;
    uint8_t value;

    return get_slot0(&slot) == CHBOOT_OK && read_image_ok(&slot, &value) == CHBOOT_OK &&
           value == CHBOOT_FLAG_SET;
}

chboot_err_t chboot_app_set_pending(bool permanent)
{
    app_slot_t slot;
    flash_record_t record;
    chboot_err_t err = get_slot1(&slot);
    size_t i;

    if (err != CHBOOT_OK) {
        return err;
    }
    memset(record.bytes, CHBOOT_FLAG_UNSET, sizeof(record.bytes));
    record.bytes[0] = permanent ? CHBOOT_SWAP_PERM : CHBOOT_SWAP_TEST;
    err = program_record(&slot, CHBOOT_TRAILER_SWAP_INFO_OFF_FROM_END, &record);
    if (err != CHBOOT_OK) {
        return err;
    }
    memset(record.bytes, CHBOOT_FLAG_UNSET, sizeof(record.bytes));
    for (i = 0; i < sizeof(uint32_t); ++i) {
        record.bytes[i] = (uint8_t)(CHBOOT_TRAILER_MAGIC >> (8U * i));
    }
    return program_record(&slot, CHBOOT_TRAILER_MAGIC_OFF_FROM_END, &record);
}

chboot_err_t chboot_app_erase_slot1(uint32_t len)
{
    app_slot_t slot;
    chboot_err_t err = get_slot1(&slot);
    const chboot_flash_ops_t *flash;
    uint32_t data_size;
    uint32_t erase_size;

    if (err != CHBOOT_OK || len == 0U) {
        return err;
    }
    if (len > slot.size) {
        return CHBOOT_ERR_SIZE;
    }
    flash = slot.flash;
    data_size = slot.size - flash->sector_size;
    err = flash->erase(flash->ctx, slot.offset + data_size, flash->sector_size);
    if (err != CHBOOT_OK || data_size == 0U) {
        return err;
    }
    if (len > data_size) {
        len = data_size;
    }
    erase_size = ((len - 1U) / flash->sector_size + 1U) * flash->sector_size;
    return flash->erase(flash->ctx, slot.offset, erase_size);
}

static chboot_err_t write_fragment(const chboot_flash_ops_t *flash, uint32_t offset,
                                   const uint8_t *data, size_t len)
{
    const uint32_t align = flash->write_align;
    const uint32_t skip = offset % align;
    flash_record_t word;
    chboot_err_t err = flash->read(flash->ctx, offset - skip, word.bytes, align);

    if (err != CHBOOT_OK) {
        return err;
    }
    memcpy(word.bytes + skip, data, len);
    return flash->write(flash->ctx, offset - skip, word.bytes, align);
}

chboot_err_t chboot_app_write_slot1(uint32_t offset, const void *data, size_t len)
{
    app_slot_t slot;
    chboot_err_t err = get_slot1(&slot);
    const chboot_flash_ops_t *flash;
    const uint8_t *src = data;
    uint32_t data_size;
    size_t span;

    if (err != CHBOOT_OK) {
        return err;
    }
    flash = slot.flash;
    data_size = slot.size - flash->sector_size;
    if (offset > data_size || len > data_size - offset) {
        return CHBOOT_ERR_SIZE;
    }
    if (len == 0U) {
        return CHBOOT_OK;
    }
    if (src == NULL) {
        return CHBOOT_ERR_PARAM;
    }

    offset += slot.offset;
    if (offset % flash->write_align != 0U) {
        span = flash->write_align - offset % flash->write_align;
        if (span > len) {
            span = len;
        }
        err = write_fragment(flash, offset, src, span);
        if (err != CHBOOT_OK) {
            return err;
        }
        offset += (uint32_t)span;
        src += span;
        len -= span;
    }
    span = len - len % flash->write_align;
    if (span > 0U) {
        err = flash->write(flash->ctx, offset, src, span);
        if (err != CHBOOT_OK) {
            return err;
        }
        offset += (uint32_t)span;
        src += span;
        len -= span;
    }
    return len == 0U ? CHBOOT_OK : write_fragment(flash, offset, src, len);
}

void chboot_app_reboot_to_dfu(uint8_t preferred_channel)
{
    chboot_port_write_dfu_request(preferred_channel);
    chboot_port_system_reset();
}

chboot_err_t chboot_app_get_running_version(chboot_img_version_t *out_ver)
{
    app_slot_t slot;
    chboot_image_header_t hdr;
    chboot_err_t err;

    if (out_ver == NULL) {
        return CHBOOT_ERR_PARAM;
    }
    err = get_slot0(&slot);
    if (err != CHBOOT_OK) {
        return err;
    }
    err = slot.flash->read(slot.flash->ctx, slot.offset, &hdr, sizeof(hdr));
    if (err != CHBOOT_OK) {
        return err;
    }
    if (hdr.magic != CHBOOT_IMAGE_MAGIC || hdr.hdr_size != CHBOOT_HEADER_SIZE ||
        hdr.hdr_version != CHBOOT_HEADER_VERSION || (hdr.flags & CHBOOT_IMG_FLAG_CONTAINER) != 0U) {
        return CHBOOT_ERR_MAGIC;
    }
    memcpy(out_ver, &hdr.version, sizeof(*out_ver));
    return CHBOOT_OK;
}
