#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chboot_w25qxx.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

enum {
    SPI_READ = 0x03,
    SPI_STATUS = 0x05,
    SPI_WRITE_ENABLE = 0x06,
    SPI_SECTOR_ERASE = 0x20,
    SPI_JEDEC = 0x9F,
    SPI_WAKE = 0xAB,
    SPI_BUSY = 0x01,
    SPI_WEL = 0x02,
    SECTOR_SIZE = 4096,
    ERASE_TIME_MS = 400
};

static struct {
    uint8_t id[3];
    uint8_t command;
    uint32_t address;
    uint32_t dirty_at;
    uint32_t bytes_read;
    uint32_t wake_at;
    uint32_t busy_until;
    uint32_t erase_ms;
    uint32_t tick;
    uint32_t feeds;
    uint32_t last_feed;
    bool asleep;
    bool selected;
    bool wel;
    bool ignore_erase;
} flash;

void chboot_port_delay_ms(uint32_t ms)
{
    flash.tick += ms;
    if (flash.busy_until != 0U) {
        CHECK(flash.tick - flash.last_feed <= 1U);
    }
}

void chboot_port_wdg_feed(void)
{
    flash.last_feed = flash.tick;
    ++flash.feeds;
}

static void spi_select(void *ctx, bool selected)
{
    (void)ctx;
    if (selected) {
        CHECK(!flash.selected);
        flash.command = 0U;
    } else if (flash.selected) {
        switch (flash.command) {
        case SPI_WAKE:
            flash.asleep = false;
            flash.wake_at = flash.tick;
            break;
        case SPI_WRITE_ENABLE:
            flash.wel = true;
            break;
        case SPI_SECTOR_ERASE:
            CHECK(flash.wel && flash.address % SECTOR_SIZE == 0U);
            if (!flash.ignore_erase) {
                flash.wel = false;
                flash.busy_until = flash.tick + flash.erase_ms;
                if (flash.dirty_at >= flash.address && flash.dirty_at - flash.address < SECTOR_SIZE) {
                    flash.dirty_at = UINT32_MAX;
                }
            }
            break;
        }
    }
    flash.selected = selected;
}

static int spi_transfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    bool busy = flash.tick < flash.busy_until;

    (void)ctx;
    CHECK(flash.selected);
    if (flash.command == 0U) {
        CHECK(tx != NULL && rx == NULL && len != 0U);
        flash.command = tx[0];
        if (flash.command != SPI_WAKE) {
            CHECK(!flash.asleep && flash.tick - flash.wake_at >= 2U);
        }
        CHECK(!busy || flash.command == SPI_STATUS);
        if (flash.command == SPI_READ || flash.command == SPI_SECTOR_ERASE) {
            CHECK(len == 4U);
            flash.address = (uint32_t)tx[1] << 16 | (uint32_t)tx[2] << 8 | tx[3];
        } else {
            CHECK(len == 1U);
        }
        return 0;
    }
    CHECK(tx == NULL && rx != NULL);
    switch (flash.command) {
    case SPI_JEDEC:
        CHECK(len == sizeof(flash.id));
        memcpy(rx, flash.id, len);
        break;
    case SPI_STATUS:
        CHECK(len == 1U);
        rx[0] = (busy ? SPI_BUSY : 0U) | (flash.wel ? SPI_WEL : 0U);
        break;
    case SPI_READ:
        for (size_t i = 0U; i < len; ++i) {
            rx[i] = flash.address++ == flash.dirty_at ? 0x7FU : UINT8_MAX;
        }
        flash.bytes_read += (uint32_t)len;
        break;
    default:
        CHECK(false);
    }
    return 0;
}

static chboot_err_t probe(const uint8_t id[3], chboot_flash_ops_t *ops)
{
    static const chboot_spi_bus_ops_t bus = { spi_select, spi_transfer, NULL };
    static chboot_w25qxx_t dev;
    chboot_err_t err;

    memset(&flash, 0, sizeof(flash));
    memcpy(flash.id, id, sizeof(flash.id));
    flash.asleep = true;
    flash.dirty_at = UINT32_MAX;
    flash.erase_ms = ERASE_TIME_MS;
    err = chboot_w25qxx_init_flash_dev(&dev, &bus, ops);
    CHECK(!flash.selected);
    return err;
}

int main(void)
{
    static const uint8_t ids[][3] = {
        {0xEFU, 0x40U, 0x15U}, {0xEFU, 0x70U, 0x15U},
        {0xEFU, 0x40U, 0x16U}, {0xEFU, 0x70U, 0x16U},
        {0xEFU, 0x40U, 0x17U}, {0xEFU, 0x40U, 0x18U},
        {0xC8U, 0x40U, 0x15U}, {0x85U, 0x60U, 0x15U}
    };
    static const uint8_t invalid[][3] = {
        {0xEFU, 0xAAU, 0x15U}, {0xC8U, 0x40U, 0xFFU}, {0xFFU, 0xFFU, 0xFFU}
    };
    chboot_flash_ops_t ops;
    uint32_t feeds;

    for (size_t i = 0U; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        CHECK(probe(ids[i], &ops) == CHBOOT_OK);
        CHECK(ops.size == (UINT32_C(1) << ids[i][2]));
        CHECK(ops.sector_size == SECTOR_SIZE && ops.write_align == 1U);
        CHECK(chboot_flash_erased_word(&ops) == UINT32_MAX);
    }
    for (size_t i = 0U; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        CHECK(probe(invalid[i], &ops) == CHBOOT_ERR_UNSUPPORTED);
    }

    CHECK(probe(ids[0], &ops) == CHBOOT_OK);
    flash.dirty_at = SECTOR_SIZE * 2U - 1U;
    feeds = flash.feeds;
    CHECK(ops.erase(ops.ctx, SECTOR_SIZE, SECTOR_SIZE) == CHBOOT_OK);
    CHECK(flash.tick - flash.wake_at >= ERASE_TIME_MS);
    CHECK(flash.feeds - feeds >= ERASE_TIME_MS);
    CHECK(flash.bytes_read == SECTOR_SIZE && !flash.selected);

    flash.ignore_erase = true;
    flash.dirty_at = SECTOR_SIZE * 2U - 1U;
    CHECK(ops.erase(ops.ctx, SECTOR_SIZE, SECTOR_SIZE) == CHBOOT_ERR_FLASH);
    CHECK(flash.bytes_read == SECTOR_SIZE * 2U && !flash.selected);

    CHECK(probe(ids[0], &ops) == CHBOOT_OK);
    flash.erase_ms = 1000U;
    CHECK(ops.erase(ops.ctx, 0U, SECTOR_SIZE) == CHBOOT_ERR_TIMEOUT);
    CHECK(flash.bytes_read == 0U && !flash.selected);
    return 0;
}
