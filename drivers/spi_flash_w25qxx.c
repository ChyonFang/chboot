#include <string.h>

#include "chboot_w25qxx.h"

enum {
    CMD_JEDEC_ID = 0x9F,
    CMD_RELEASE_POWER_DOWN = 0xAB,
    CMD_STATUS1 = 0x05,
    CMD_WRITE_ENABLE = 0x06,
    CMD_READ = 0x03,
    CMD_READ_4B = 0x13,
    CMD_PROGRAM = 0x02,
    CMD_PROGRAM_4B = 0x12,
    CMD_SECTOR_ERASE = 0x20,
    CMD_SECTOR_ERASE_4B = 0x21,
    STATUS_BUSY = 0x01,
    STATUS_WEL = 0x02,
    PAGE_SIZE = 256,
    SECTOR_SIZE = 4096,
    PROGRAM_TIMEOUT_MS = 10,
    ERASE_TIMEOUT_MS = 500
};

static chboot_err_t transfer(chboot_w25qxx_t *dev, const uint8_t *cmd, size_t cmd_len,
                             const uint8_t *tx, uint8_t *rx, size_t data_len)
{
    const chboot_spi_bus_ops_t *bus = &dev->bus;
    int ret;

    bus->select(bus->ctx, true);
    ret = bus->transfer(bus->ctx, cmd, NULL, cmd_len);
    if (ret == 0 && data_len != 0U) {
        ret = bus->transfer(bus->ctx, tx, rx, data_len);
    }
    bus->select(bus->ctx, false);
    return ret == 0 ? CHBOOT_OK : CHBOOT_ERR_IO;
}

static chboot_err_t wait_ready(chboot_w25qxx_t *dev, uint32_t timeout_ms)
{
    const uint8_t cmd = CMD_STATUS1;
    uint8_t status;
    chboot_err_t err;

    for (;;) {
        err = transfer(dev, &cmd, 1U, NULL, &status, 1U);
        if (err != CHBOOT_OK || (status & STATUS_BUSY) == 0U) {
            return err;
        }
        if (timeout_ms == 0U) {
            return CHBOOT_ERR_TIMEOUT;
        }
        --timeout_ms;
        chboot_port_wdg_feed();
        chboot_port_delay_ms(1U);
    }
}

static chboot_err_t write_enable(chboot_w25qxx_t *dev)
{
    const uint8_t enable = CMD_WRITE_ENABLE;
    const uint8_t read_status = CMD_STATUS1;
    uint8_t status;
    chboot_err_t err = transfer(dev, &enable, 1U, NULL, NULL, 0U);

    if (err == CHBOOT_OK) {
        err = transfer(dev, &read_status, 1U, NULL, &status, 1U);
    }
    if (err == CHBOOT_OK && (status & (STATUS_BUSY | STATUS_WEL)) != STATUS_WEL) {
        err = CHBOOT_ERR_FLASH;
    }
    return err;
}

static size_t address_command(const chboot_w25qxx_t *dev, uint8_t cmd[5],
                              uint8_t opcode, uint8_t opcode4, uint32_t addr)
{
    size_t pos = 1U;

    cmd[0] = opcode;
    if (dev->addr4) {
        cmd[0] = opcode4;
        cmd[pos++] = (uint8_t)(addr >> 24);
    }
    cmd[pos++] = (uint8_t)(addr >> 16);
    cmd[pos++] = (uint8_t)(addr >> 8);
    cmd[pos++] = (uint8_t)addr;
    return pos;
}

static chboot_err_t read_flash(void *ctx, uint32_t offset, void *out, size_t len)
{
    chboot_w25qxx_t *dev = ctx;
    uint8_t cmd[5];
    size_t cmd_len;
    chboot_err_t err;

    if (offset > dev->size || len > dev->size - offset || (out == NULL && len != 0U)) {
        return CHBOOT_ERR_PARAM;
    }
    if (len == 0U) {
        return CHBOOT_OK;
    }
    err = wait_ready(dev, ERASE_TIMEOUT_MS);
    if (err != CHBOOT_OK) {
        return err;
    }
    cmd_len = address_command(dev, cmd, CMD_READ, CMD_READ_4B, offset);
    return transfer(dev, cmd, cmd_len, NULL, out, len);
}

static chboot_err_t verify_flash(chboot_w25qxx_t *dev, uint32_t offset,
                                 const uint8_t *data, size_t len)
{
    uint8_t actual[64];
    uint8_t cmd[5];
    size_t n;

    while (len != 0U) {
        const size_t cmd_len = address_command(dev, cmd, CMD_READ, CMD_READ_4B, offset);
        chboot_err_t err;

        n = len < sizeof(actual) ? len : sizeof(actual);
        err = transfer(dev, cmd, cmd_len, NULL, actual, n);
        if (err != CHBOOT_OK) {
            return err;
        }
        if (data != NULL) {
            if (memcmp(actual, data, n) != 0) {
                return CHBOOT_ERR_FLASH;
            }
            data += n;
        } else {
            for (size_t i = 0U; i < n; ++i) {
                if (actual[i] != UINT8_MAX) {
                    return CHBOOT_ERR_FLASH;
                }
            }
        }
        offset += (uint32_t)n;
        len -= n;
        chboot_port_wdg_feed();
    }
    return CHBOOT_OK;
}

static chboot_err_t write_flash(void *ctx, uint32_t offset, const void *data, size_t len)
{
    chboot_w25qxx_t *dev = ctx;
    const uint8_t *src = data;
    uint8_t cmd[5];
    size_t n;
    size_t cmd_len;
    chboot_err_t err;

    if (offset > dev->size || len > dev->size - offset || (data == NULL && len != 0U)) {
        return CHBOOT_ERR_PARAM;
    }
    if (len == 0U) {
        return CHBOOT_OK;
    }
    err = wait_ready(dev, ERASE_TIMEOUT_MS);
    while (err == CHBOOT_OK && len != 0U) {
        n = PAGE_SIZE - (offset % PAGE_SIZE);
        if (n > len) {
            n = len;
        }
        err = write_enable(dev);
        if (err == CHBOOT_OK) {
            cmd_len = address_command(dev, cmd, CMD_PROGRAM, CMD_PROGRAM_4B, offset);
            err = transfer(dev, cmd, cmd_len, src, NULL, n);
        }
        if (err == CHBOOT_OK) {
            err = wait_ready(dev, PROGRAM_TIMEOUT_MS);
        }
        if (err == CHBOOT_OK) {
            err = verify_flash(dev, offset, src, n);
        }
        offset += (uint32_t)n;
        src += n;
        len -= n;
        chboot_port_wdg_feed();
    }
    return err;
}

static chboot_err_t erase_flash(void *ctx, uint32_t offset, size_t len)
{
    chboot_w25qxx_t *dev = ctx;
    uint8_t cmd[5];
    size_t cmd_len;
    chboot_err_t err;

    if (offset > dev->size || len > dev->size - offset ||
        (offset % SECTOR_SIZE) != 0U || (len % SECTOR_SIZE) != 0U) {
        return CHBOOT_ERR_PARAM;
    }
    if (len == 0U) {
        return CHBOOT_OK;
    }
    err = wait_ready(dev, ERASE_TIMEOUT_MS);
    while (err == CHBOOT_OK && len != 0U) {
        err = write_enable(dev);
        if (err == CHBOOT_OK) {
            cmd_len = address_command(dev, cmd, CMD_SECTOR_ERASE, CMD_SECTOR_ERASE_4B, offset);
            err = transfer(dev, cmd, cmd_len, NULL, NULL, 0U);
        }
        if (err == CHBOOT_OK) {
            err = wait_ready(dev, ERASE_TIMEOUT_MS);
        }
        if (err == CHBOOT_OK) {
            err = verify_flash(dev, offset, NULL, SECTOR_SIZE);
        }
        offset += SECTOR_SIZE;
        len -= SECTOR_SIZE;
        chboot_port_wdg_feed();
    }
    return err;
}

static bool supported_id(const uint8_t id[3])
{
    const uint8_t type = id[1];
    const uint8_t capacity = id[2];

    if (capacity < 0x10U || capacity > 0x1AU) {
        return false;
    }
    switch (id[0]) {
    case 0xEFU:
        return type >= 0x30U && type <= 0x80U && (type & 0x0FU) == 0U;
    case 0xC8U:
        return type == 0x40U && capacity <= 0x19U;
    case 0x85U:
        return type == 0x60U && capacity <= 0x18U;
    default:
        return false;
    }
}

chboot_err_t chboot_w25qxx_init_flash_dev(chboot_w25qxx_t *dev,
                                         const chboot_spi_bus_ops_t *bus,
                                         chboot_flash_ops_t *out)
{
    const uint8_t wake = CMD_RELEASE_POWER_DOWN;
    const uint8_t cmd = CMD_JEDEC_ID;
    uint8_t id[3];
    chboot_err_t err;

    if (dev == NULL || bus == NULL || out == NULL || bus->select == NULL || bus->transfer == NULL) {
        return CHBOOT_ERR_PARAM;
    }
    dev->bus = *bus;
    dev->bus.select(dev->bus.ctx, false);
    err = transfer(dev, &wake, 1U, NULL, NULL, 0U);
    if (err == CHBOOT_OK) {
        /* tRES1 is 3 us. Allow for SysTick quantization. */
        chboot_port_wdg_feed();
        chboot_port_delay_ms(2U);
        err = wait_ready(dev, ERASE_TIMEOUT_MS);
    }
    if (err == CHBOOT_OK) {
        err = transfer(dev, &cmd, 1U, NULL, id, sizeof(id));
    }
    if (err != CHBOOT_OK) {
        return err;
    }
    if (!supported_id(id)) {
        return CHBOOT_ERR_UNSUPPORTED;
    }
    dev->size = UINT32_C(1) << id[2];
    dev->addr4 = dev->size > (UINT32_C(1) << 24);
    *out = (chboot_flash_ops_t){
        .size = dev->size,
        .sector_size = SECTOR_SIZE,
        .write_align = 1U,
        .erased_val = 0xFFU,
        .read = read_flash,
        .write = write_flash,
        .erase = erase_flash,
        .ctx = dev
    };
    return CHBOOT_OK;
}
