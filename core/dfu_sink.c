#include <string.h>

#include "chboot_config.h"
#include "chboot_core.h"
#include "chboot_dfu_sink.h"
#include "chboot_port.h"
#include "chboot_types.h"

chboot_err_t chboot_check_slot(const chboot_flash_ops_t *flash, uint32_t offset, uint32_t size);
chboot_err_t chboot_check_image_header(const chboot_image_header_t *hdr);
chboot_err_t chboot_check_rollback(const chboot_image_header_t *hdr, bool preserve);
chboot_err_t chboot_stage_allowed(void);
void chboot_dfu_report_state(chboot_dfu_state_t next);
void chboot_notify_error(chboot_err_t err);
chboot_err_t chboot_verify_raw_signature(const chboot_image_header_t *hdr, const uint8_t digest[32]);
void chboot_outer_begin(const chboot_image_header_t *hdr, bool defer_signature);
chboot_err_t chboot_outer_write(const uint8_t *data, size_t len);
chboot_err_t chboot_outer_finish(void);
chboot_err_t chboot_store_open(const chboot_flash_ops_t *flash, uint32_t offset, uint32_t size,
                              const chboot_image_header_t *hdr, bool unpack, chboot_stage_t stage);
chboot_err_t chboot_store_write(const uint8_t *data, size_t len);
chboot_err_t chboot_store_finish(void);
chboot_err_t chboot_store_commit(void);
void chboot_store_close(void);
chboot_err_t chboot_copy_image(const chboot_flash_ops_t *src, uint32_t src_offset,
                              const chboot_flash_ops_t *dst, uint32_t dst_offset, uint32_t dst_size,
                              const chboot_image_header_t *hdr, chboot_stage_t stage);
chboot_err_t chboot_trailer_confirm(const chboot_flash_ops_t *flash, uint32_t end);
chboot_err_t chboot_trailer_pending(const chboot_flash_ops_t *flash, uint32_t end, uint8_t mode);

#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_SINGLE
#define DFU_DEV CHBOOT_FLASH_DEV_INTERNAL
#define DFU_OFFSET CHBOOT_SLOT0_OFFSET
#define DFU_SIZE CHBOOT_SLOT0_SIZE
#else
#define DFU_DEV (CHBOOT_SLOT1_MEDIUM == CHBOOT_MEDIUM_EXT_SPI ? \
                 CHBOOT_FLASH_DEV_EXT_SPI : CHBOOT_FLASH_DEV_INTERNAL)
#define DFU_OFFSET CHBOOT_SLOT1_OFFSET
#define DFU_SIZE CHBOOT_SLOT1_SIZE
#endif

static struct {
    const chboot_flash_ops_t *flash;
    chboot_image_header_t hdr __attribute__((aligned(16)));
    uint32_t expected;
    uint32_t total;
    uint32_t written;
    uint32_t payload_left;
    bool active;
    bool container;
    bool unpack;
    bool defer_signature;
} session;

void chboot_dfu_abort(void)
{
    chboot_store_close();
    session.active = false;
    session.written = 0U;
}

static chboot_err_t report_error(chboot_err_t err)
{
    chboot_dfu_abort();
    chboot_dfu_report_state(CHBOOT_DFU_ERROR);
    chboot_notify_error(err);
    return err;
}

uint32_t chboot_dfu_get_written_offset(void)
{
    return session.written;
}

static chboot_err_t begin_session(uint32_t expected_total_size, bool defer_signature)
{
    const chboot_flash_ops_t *flash;
    chboot_err_t err;

    if (session.active) {
        return CHBOOT_ERR_STATE;
    }
    flash = chboot_port_get_flash(DFU_DEV);
    err = chboot_check_slot(flash, DFU_OFFSET, DFU_SIZE);
    if (err == CHBOOT_OK) {
        err = chboot_stage_allowed();
    }
    if (err != CHBOOT_OK) {
        return err;
    }
    if (expected_total_size != 0U && expected_total_size <= CHBOOT_HEADER_SIZE) {
        return CHBOOT_ERR_SIZE;
    }
#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_OVERWRITE
    if (expected_total_size > DFU_SIZE - flash->sector_size) {
        return CHBOOT_ERR_SIZE;
    }
#endif
    chboot_dfu_abort();
    session.flash = flash;
    session.expected = expected_total_size;
    session.total = 0U;
    session.active = true;
    session.defer_signature = defer_signature;
    chboot_dfu_report_state(CHBOOT_DFU_RECEIVING);
    return CHBOOT_OK;
}

chboot_err_t chboot_dfu_begin(uint32_t expected_total_size)
{
    return begin_session(expected_total_size, false);
}

chboot_err_t chboot_dfu_begin_msc(uint32_t expected_total_size)
{
    return begin_session(expected_total_size, true);
}

static chboot_err_t accept_header(void)
{
    const chboot_image_header_t *hdr = &session.hdr;
    const chboot_flash_ops_t *f0 = chboot_port_get_flash(CHBOOT_FLASH_DEV_INTERNAL);
    chboot_err_t err = chboot_check_image_header(hdr);

    if (err == CHBOOT_OK) {
        err = chboot_check_slot(f0, CHBOOT_SLOT0_OFFSET, CHBOOT_SLOT0_SIZE);
    }
    if (err != CHBOOT_OK) {
        return err;
    }
    if (hdr->raw_size > CHBOOT_SLOT0_SIZE - f0->sector_size - CHBOOT_HEADER_SIZE ||
        hdr->payload_size > UINT32_MAX - CHBOOT_HEADER_SIZE - hdr->tlv_tot_size) {
        return CHBOOT_ERR_SIZE;
    }
    session.total = CHBOOT_HEADER_SIZE + hdr->payload_size + hdr->tlv_tot_size;
    if (session.expected != 0U && session.total != session.expected) {
        return CHBOOT_ERR_SIZE;
    }
    err = chboot_verify_raw_signature(hdr, hdr->raw_sha256);
#if CHBOOT_UPGRADE_MODE != CHBOOT_MODE_SINGLE
    if (err == CHBOOT_OK) {
        err = chboot_check_rollback(hdr, false);
    }
#endif
    if (err != CHBOOT_OK) {
        return err;
    }
    session.container = (hdr->flags & CHBOOT_IMG_FLAG_CONTAINER) != 0U;
    session.unpack = CHBOOT_UPGRADE_MODE != CHBOOT_MODE_OVERWRITE || !session.container;
    session.payload_left = hdr->payload_size;
    err = chboot_store_open(session.flash, DFU_OFFSET, DFU_SIZE, hdr, session.unpack, CHBOOT_STAGE_DOWNLOAD);
    if (err == CHBOOT_OK && session.unpack && session.container) {
        chboot_outer_begin(hdr, session.defer_signature);
    }
    return err;
}

chboot_err_t chboot_dfu_write(const uint8_t *data, size_t len)
{
    uint32_t bound;
    size_t n;
    size_t payload;
    chboot_err_t err;

    if (!session.active) {
        return CHBOOT_ERR_STATE;
    }
    if (data == NULL && len != 0U) {
        return report_error(CHBOOT_ERR_PARAM);
    }
    bound = session.total != 0U ? session.total : session.expected;
    if (len > (bound != 0U ? bound : UINT32_MAX) - session.written) {
        return report_error(CHBOOT_ERR_SIZE);
    }
    if (session.written < CHBOOT_HEADER_SIZE && len != 0U) {
        n = CHBOOT_HEADER_SIZE - session.written;
        if (n > len) {
            n = len;
        }
        memcpy((uint8_t *)&session.hdr + session.written, data, n);
        session.written += (uint32_t)n;
        data += n;
        len -= n;
        if (session.written == CHBOOT_HEADER_SIZE) {
            err = accept_header();
            if (err != CHBOOT_OK) {
                return report_error(err);
            }
        }
    }
    if (len == 0U) {
        chboot_port_wdg_feed();
        return CHBOOT_OK;
    }
    if (len > session.total - session.written) {
        return report_error(CHBOOT_ERR_SIZE);
    }
    while (len != 0U) {
        n = len < 256U ? len : 256U;
        payload = n;
        if (session.unpack && session.container) {
            err = chboot_outer_write(data, n);
            if (err != CHBOOT_OK) {
                return report_error(err);
            }
            if (payload > session.payload_left) {
                payload = session.payload_left;
            }
            session.payload_left -= (uint32_t)payload;
        }
        if (payload != 0U) {
            err = chboot_store_write(data, payload);
            if (err != CHBOOT_OK) {
                return report_error(err);
            }
        }
        data += n;
        len -= n;
        session.written += (uint32_t)n;
        chboot_port_wdg_feed();
    }
    return CHBOOT_OK;
}

chboot_err_t chboot_dfu_finish(void)
{
    chboot_err_t err = CHBOOT_OK;

    if (!session.active) {
        return CHBOOT_ERR_STATE;
    }
    if (session.total == 0U || session.written != session.total) {
        return CHBOOT_ERR_SIZE;
    }
    chboot_dfu_report_state(CHBOOT_DFU_UPGRADING);
    if (session.unpack && session.container) {
        err = chboot_outer_finish();
    }
    if (err == CHBOOT_OK) {
        err = chboot_store_finish();
    }
    if (err == CHBOOT_OK) {
        err = chboot_store_commit();
    }
    chboot_store_close();
    if (err == CHBOOT_OK && !session.unpack) {
        err = chboot_verify_container_image(DFU_DEV, DFU_OFFSET, DFU_SIZE, &session.hdr);
        if (err == CHBOOT_OK) {
            err = chboot_copy_image(session.flash, DFU_OFFSET, NULL, 0U, 0U, &session.hdr, CHBOOT_STAGE_VERIFY);
        }
    }
    if (err == CHBOOT_OK) {
#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_SINGLE
        err = chboot_trailer_confirm(session.flash, DFU_OFFSET + DFU_SIZE);
#else
        uint8_t type = CHBOOT_UPGRADE_MODE == CHBOOT_MODE_SWAP ? CHBOOT_SWAP_TEST : CHBOOT_SWAP_PERM;

        err = chboot_trailer_pending(session.flash, DFU_OFFSET + DFU_SIZE, type);
#endif
    }
    if (err != CHBOOT_OK) {
        return report_error(err);
    }
    session.active = false;
    chboot_dfu_report_state(CHBOOT_DFU_SUCCESS);
    return CHBOOT_OK;
}
