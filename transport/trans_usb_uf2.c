#include <string.h>

#include "chboot_config.h"
#include "chboot_dfu_sink.h"
#include "chboot_image.h"
#include "chboot_port.h"
#include "chboot_types.h"
#include "chboot_uf2.h"

#ifndef CHBOOT_UF2_FAMILY_ID
#define CHBOOT_UF2_FAMILY_ID CHBOOT_MCU_ID
#endif
#ifndef CHBOOT_UF2_BOARD_ID
#define CHBOOT_UF2_BOARD_ID CHBOOT_TARGET_MCU_NAME
#endif
#ifndef CHBOOT_VERSION_STRING
#define CHBOOT_VERSION_STRING "0.1.0"
#endif

#define SECTOR_SIZE CHBOOT_UF2_SECTOR_SIZE
#define SECTOR_COUNT CHBOOT_UF2_SECTOR_COUNT
#define FAT_COUNT 2U
#define FAT_SECTORS 64U
#define ROOT_ENTRIES 64U
#define ROOT_LBA (1U + FAT_COUNT * FAT_SECTORS)
#define DATA_LBA (ROOT_LBA + ROOT_ENTRIES * 32U / SECTOR_SIZE)
#define INFO_CLUSTER 2U
#define INDEX_CLUSTER 3U
#define CURRENT_CLUSTER 4U
#define UF2_MAGIC0 0x0A324655UL
#define UF2_MAGIC1 0x9E5D5157UL
#define UF2_MAGIC_END 0x0AB16F30UL
#define UF2_NOFLASH 0x00000001UL
#define UF2_CONTAINER 0x00001000UL
#define UF2_FAMILY 0x00002000UL
#define UF2_HEADER 32U
#define UF2_PAYLOAD_MAX (SECTOR_SIZE - UF2_HEADER - 4U)
#define CURRENT_PAYLOAD 256U
#define RX_WINDOW 8U
#define RX_TIMEOUT_MS 30000U

#if CHBOOT_ENCRYPT_MODE == CHBOOT_ENC_NONE && defined(CHBOOT_UF2_ALLOW_READBACK) && \
    CHBOOT_UF2_ALLOW_READBACK == 1
#define UF2_READBACK 1
#else
#define UF2_READBACK 0
#endif

static const char info_text[] =
    "UF2 Bootloader\r\n"
    "CHBoot " CHBOOT_VERSION_STRING "\r\n"
    "Model: " CHBOOT_TARGET_MCU_NAME "\r\n"
    "Board-ID: " CHBOOT_UF2_BOARD_ID "\r\n";
static const char index_html[] =
    "<!doctype html><meta charset=utf-8><title>CHBoot</title>"
    "<p>Copy a .chb or .uf2 firmware file to the CHBOOT drive.</p>\r\n";
static const char volume_label[11] = { 'C', 'H', 'B', 'O', 'O', 'T', ' ', ' ', ' ', ' ', ' ' };

typedef enum {
    TRANSFER_NONE,
    TRANSFER_UF2,
    TRANSFER_RAW,
    TRANSFER_DONE
} transfer_mode_t;

typedef struct {
    uint32_t addr;
    uint16_t len;
    bool present;
    uint8_t data[SECTOR_SIZE];
} pending_block_t;

#if UF2_READBACK
static struct {
    const chboot_flash_ops_t *flash;
    uint32_t image_size;
    uint32_t blocks;
} current;
#endif

static struct {
    transfer_mode_t mode;
    bool sink_open;
    uint16_t header_used;
    uint32_t total;
    uint32_t written;
    uint32_t next;
    uint32_t end;
    uint32_t next_addr;
    uint32_t last_ms;
    uint8_t header[CHBOOT_HEADER_SIZE];
    pending_block_t pending[RX_WINDOW];
} rx;

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | (uint16_t)p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put32(uint8_t *p, uint32_t value)
{
    put16(p, (uint16_t)value);
    put16(p + 2U, (uint16_t)(value >> 16));
}

static uint32_t image_size(const uint8_t *header, uint32_t limit)
{
    uint32_t payload = le32(header + offsetof(chboot_image_header_t, payload_size));
    uint32_t tlv = le32(header + offsetof(chboot_image_header_t, tlv_tot_size));

    if (le32(header) != CHBOOT_IMAGE_MAGIC ||
        le16(header + offsetof(chboot_image_header_t, hdr_size)) != CHBOOT_HEADER_SIZE ||
        le16(header + offsetof(chboot_image_header_t, hdr_version)) != CHBOOT_HEADER_VERSION ||
        limit < CHBOOT_HEADER_SIZE || payload == 0U ||
        payload > limit - CHBOOT_HEADER_SIZE || tlv > limit - CHBOOT_HEADER_SIZE - payload) {
        return 0U;
    }
    return CHBOOT_HEADER_SIZE + payload + tlv;
}

void chboot_uf2_abort(void)
{
    if (rx.sink_open) {
        chboot_dfu_abort();
    }
    memset(&rx, 0, sizeof(rx));
}

void chboot_uf2_init(void)
{
    chboot_uf2_abort();
#if UF2_READBACK
    const chboot_flash_ops_t *flash = chboot_port_get_flash(CHBOOT_FLASH_DEV_INTERNAL);
    const uint32_t offset = CHBOOT_SLOT0_OFFSET;
    const uint32_t size = CHBOOT_SLOT0_SIZE;
    uint8_t header[offsetof(chboot_image_header_t, load_addr)];
    uint32_t blocks;

    memset(&current, 0, sizeof(current));
    if (flash == NULL || flash->read == NULL || offset > flash->size ||
        size > flash->size - offset || flash->sector_size >= size ||
        size - flash->sector_size < sizeof(header) ||
        flash->read(flash->ctx, offset, header, sizeof(header)) != CHBOOT_OK) {
        return;
    }
    current.image_size = image_size(header, size - flash->sector_size);
    blocks = current.image_size / CURRENT_PAYLOAD + (current.image_size % CURRENT_PAYLOAD != 0U);
    if (blocks <= SECTOR_COUNT - DATA_LBA - (CURRENT_CLUSTER - 2U)) {
        current.flash = flash;
        current.blocks = blocks;
    }
#endif
}

static void boot_sector(uint8_t *buf)
{
    memcpy(buf, "\xEB\x3C\x90" "CHBOOT  ", 11U);
    put16(buf + 11U, SECTOR_SIZE);
    buf[13] = 1U;
    put16(buf + 14U, 1U);
    buf[16] = FAT_COUNT;
    put16(buf + 17U, ROOT_ENTRIES);
    put16(buf + 19U, SECTOR_COUNT);
    buf[21] = 0xF8U;
    put16(buf + 22U, FAT_SECTORS);
    put16(buf + 24U, 32U);
    put16(buf + 26U, 64U);
    buf[36] = 0x80U;
    buf[38] = 0x29U;
    put32(buf + 39U, CHBOOT_PRODUCT_ID);
    memcpy(buf + 43U, volume_label, sizeof(volume_label));
    memcpy(buf + 54U, "FAT16   ", 8U);
    put16(buf + 510U, 0xAA55U);
}

static void fat_sector(uint8_t *buf, uint32_t lba)
{
    uint32_t cluster = ((lba - 1U) % FAT_SECTORS) * (SECTOR_SIZE / 2U);
#if UF2_READBACK
    uint32_t end = CURRENT_CLUSTER + current.blocks;
#else
    uint32_t end = INDEX_CLUSTER + 1U;
#endif
    uint32_t i;

    for (i = 0U; i < SECTOR_SIZE && cluster < end; i += 2U, ++cluster) {
        uint16_t value = 0xFFFFU;

        if (cluster == 0U) {
            value = 0xFFF8U;
#if UF2_READBACK
        } else if (cluster >= CURRENT_CLUSTER && cluster + 1U < end) {
            value = (uint16_t)(cluster + 1U);
#endif
        }
        put16(buf + i, value);
    }
}

static void dir_entry(uint8_t *buf, const char name[11], uint8_t attr,
                      uint16_t cluster, uint32_t size)
{
    memcpy(buf, name, 11U);
    buf[11] = attr;
    put16(buf + 16U, 0x0021U);
    put16(buf + 18U, 0x0021U);
    put16(buf + 24U, 0x0021U);
    put16(buf + 26U, cluster);
    put32(buf + 28U, size);
}

#if UF2_READBACK
static chboot_err_t current_block(uint32_t block, uint8_t *buf)
{
    uint32_t offset = block * CURRENT_PAYLOAD;
    uint32_t len = current.image_size - offset;
    chboot_err_t err;

    if (len > CURRENT_PAYLOAD) {
        len = CURRENT_PAYLOAD;
    }
    err = current.flash->read(current.flash->ctx, CHBOOT_SLOT0_OFFSET + offset,
                              buf + UF2_HEADER, len);
    if (err != CHBOOT_OK) {
        return err;
    }
    put32(buf, UF2_MAGIC0);
    put32(buf + 4U, UF2_MAGIC1);
    put32(buf + 8U, UF2_FAMILY);
    put32(buf + 12U, CHBOOT_FLASH_BASE + CHBOOT_SLOT0_OFFSET + offset);
    put32(buf + 16U, CURRENT_PAYLOAD);
    put32(buf + 20U, block);
    put32(buf + 24U, current.blocks);
    put32(buf + 28U, CHBOOT_UF2_FAMILY_ID);
    put32(buf + SECTOR_SIZE - 4U, UF2_MAGIC_END);
    return CHBOOT_OK;
}
#endif

chboot_err_t chboot_uf2_read_sector(uint32_t lba, uint8_t buf[SECTOR_SIZE])
{
    uint32_t cluster;

    if (buf == NULL || lba >= SECTOR_COUNT) {
        return CHBOOT_ERR_PARAM;
    }
    memset(buf, 0, SECTOR_SIZE);
    if (lba == 0U) {
        boot_sector(buf);
    } else if (lba < ROOT_LBA) {
        fat_sector(buf, lba);
    } else if (lba == ROOT_LBA) {
        dir_entry(buf, volume_label, 0x08U, 0U, 0U);
        dir_entry(buf + 32U, "INFO_UF2TXT", 0x21U, INFO_CLUSTER, sizeof(info_text) - 1U);
        dir_entry(buf + 64U, "INDEX   HTM", 0x21U, INDEX_CLUSTER, sizeof(index_html) - 1U);
#if UF2_READBACK
        if (current.blocks != 0U) {
            dir_entry(buf + 96U, "CURRENT UF2", 0x21U, CURRENT_CLUSTER,
                      current.blocks * SECTOR_SIZE);
        }
#endif
    } else if (lba >= DATA_LBA) {
        cluster = lba - DATA_LBA + 2U;
        if (cluster == INFO_CLUSTER) {
            memcpy(buf, info_text, sizeof(info_text) - 1U);
        } else if (cluster == INDEX_CLUSTER) {
            memcpy(buf, index_html, sizeof(index_html) - 1U);
#if UF2_READBACK
        } else if (cluster >= CURRENT_CLUSTER && cluster - CURRENT_CLUSTER < current.blocks) {
            return current_block(cluster - CURRENT_CLUSTER, buf);
#endif
        }
    }
    return CHBOOT_OK;
}

static chboot_err_t write_image(const uint8_t *data, size_t len)
{
    chboot_err_t err;
    size_t n;

    if (!rx.sink_open) {
        n = CHBOOT_HEADER_SIZE - rx.header_used;
        if (n > len) {
            n = len;
        }
        memcpy(rx.header + rx.header_used, data, n);
        rx.header_used += (uint16_t)n;
        if (rx.header_used < CHBOOT_HEADER_SIZE) {
            return CHBOOT_OK;
        }
        rx.total = image_size(rx.header, (SECTOR_COUNT - DATA_LBA) * SECTOR_SIZE);
        if (rx.total == 0U) {
            return CHBOOT_ERR_SIZE;
        }
        err = chboot_dfu_begin_msc(rx.total);
        if (err != CHBOOT_OK) {
            return err;
        }
        rx.sink_open = true;
        err = chboot_dfu_write(rx.header, CHBOOT_HEADER_SIZE);
        if (err != CHBOOT_OK) {
            return err;
        }
        rx.written = CHBOOT_HEADER_SIZE;
        data += n;
        len -= n;
    }
    if (len == 0U) {
        return CHBOOT_OK;
    }
    n = rx.total - rx.written;
    if (n == 0U) {
        return CHBOOT_ERR_SIZE;
    }
    if (n > len) {
        n = len;
    }
    err = chboot_dfu_write(data, n);
    if (err == CHBOOT_OK) {
        rx.written += (uint32_t)n;
    }
    return err;
}

static chboot_err_t accept_block(uint32_t number, uint32_t addr, const uint8_t *data, uint16_t len)
{
    pending_block_t *block;
    chboot_err_t err = CHBOOT_OK;

    if (number < rx.next) {
        return CHBOOT_OK;
    }
    if (number - rx.next >= RX_WINDOW) {
        return CHBOOT_ERR_STATE;
    }
    block = &rx.pending[number % RX_WINDOW];
    if (block->present) {
        return block->addr == addr && block->len == len && memcmp(block->data, data, len) == 0
            ? CHBOOT_OK : CHBOOT_ERR_STATE;
    }
    block->addr = addr;
    block->len = len;
    memcpy(block->data, data, len);
    block->present = true;
    rx.last_ms = chboot_port_get_tick_ms();
    while ((block = &rx.pending[rx.next % RX_WINDOW])->present) {
        if (block->len != 0U) {
            if (rx.mode == TRANSFER_UF2 && rx.header_used != 0U && block->addr != rx.next_addr) {
                err = CHBOOT_ERR_PARAM;
                break;
            }
            err = write_image(block->data, block->len);
            if (err != CHBOOT_OK) {
                break;
            }
            rx.next_addr = block->addr + block->len;
        }
        block->present = false;
        if (++rx.next == rx.end) {
            if (!rx.sink_open || rx.written != rx.total) {
                err = CHBOOT_ERR_SIZE;
            } else {
                rx.mode = TRANSFER_DONE;
            }
            break;
        }
    }
    if (err != CHBOOT_OK) {
        chboot_uf2_abort();
    }
    return err;
}

static chboot_err_t uf2_block(const uint8_t *buf)
{
    uint32_t flags = le32(buf + 8U);
    uint32_t addr = le32(buf + 12U);
    uint32_t len = le32(buf + 16U);
    uint32_t number = le32(buf + 20U);
    uint32_t count = le32(buf + 24U);

    if (le32(buf + SECTOR_SIZE - 4U) != UF2_MAGIC_END) {
        return CHBOOT_ERR_MAGIC;
    }
    if ((flags & UF2_CONTAINER) != 0U) {
        return CHBOOT_ERR_UNSUPPORTED;
    }
    if ((flags & UF2_FAMILY) != 0U && le32(buf + 28U) != CHBOOT_UF2_FAMILY_ID) {
        return CHBOOT_ERR_MCU_MISMATCH;
    }
    if (len > UF2_PAYLOAD_MAX || ((flags & UF2_NOFLASH) == 0U && len == 0U) ||
        count == 0U || count > SECTOR_COUNT - DATA_LBA || number >= count ||
        addr > UINT32_MAX - len) {
        return CHBOOT_ERR_PARAM;
    }
    if (rx.mode == TRANSFER_NONE && number < RX_WINDOW) {
        rx.mode = TRANSFER_UF2;
        rx.end = count;
    }
    if (rx.mode != TRANSFER_UF2 || rx.end != count) {
        return CHBOOT_ERR_STATE;
    }
    return accept_block(number, addr, buf + UF2_HEADER, (flags & UF2_NOFLASH) != 0U ? 0U : (uint16_t)len);
}

chboot_err_t chboot_uf2_write_sector(uint32_t lba, const uint8_t buf[SECTOR_SIZE])
{
    uint32_t size;

    if (buf == NULL || lba >= SECTOR_COUNT) {
        return CHBOOT_ERR_PARAM;
    }
    if (lba < DATA_LBA || rx.mode == TRANSFER_DONE) {
        return CHBOOT_OK;
    }
    if (rx.mode == TRANSFER_RAW && lba >= rx.next && lba < rx.end) {
        return accept_block(lba, 0U, buf, SECTOR_SIZE);
    }
    if (le32(buf) == UF2_MAGIC0 && le32(buf + 4U) == UF2_MAGIC1) {
        return uf2_block(buf);
    }
    if (rx.mode == TRANSFER_NONE && le32(buf) == CHBOOT_IMAGE_MAGIC) {
        size = image_size(buf, (SECTOR_COUNT - lba) * SECTOR_SIZE);
        if (size == 0U) {
            return CHBOOT_ERR_SIZE;
        }
        rx.mode = TRANSFER_RAW;
        rx.next = lba;
        rx.end = lba + (size + SECTOR_SIZE - 1U) / SECTOR_SIZE;
        return accept_block(lba, 0U, buf, SECTOR_SIZE);
    }
    return CHBOOT_OK;
}

chboot_uf2_status_t chboot_uf2_poll(void)
{
    if (rx.mode == TRANSFER_DONE) {
        return rx.sink_open ? CHBOOT_UF2_PENDING : CHBOOT_UF2_COMPLETE;
    }
    if (rx.mode != TRANSFER_NONE && chboot_port_get_tick_ms() - rx.last_ms >= RX_TIMEOUT_MS) {
        chboot_uf2_abort();
    }
    return rx.mode == TRANSFER_NONE ? CHBOOT_UF2_IDLE : CHBOOT_UF2_ACTIVE;
}

chboot_err_t chboot_uf2_finish(void)
{
    chboot_err_t err;

    if (rx.mode != TRANSFER_DONE || !rx.sink_open) {
        return CHBOOT_ERR_STATE;
    }
    err = chboot_dfu_finish();
    if (err == CHBOOT_OK) {
        rx.sink_open = false;
    } else {
        chboot_uf2_abort();
    }
    return err;
}
