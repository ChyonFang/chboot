#include "chboot_host_sim.h"

#include <stdio.h>
#include <string.h>

#include "chboot_config.h"
#include "chboot_image.h"
#include "chboot_port.h"

#define ERASED_VALUE 0xFFU
#define INTERNAL_WRITE_ALIGN 4U
#define SPI_PAGE_SIZE 256U
#define PIPE_SIZE 16384U
#define MAP_SIZE(bytes) ((bytes) / CHBOOT_SIM_SECTOR_SIZE / 8U)

enum {
    SPI_PROGRAM = 0x02,
    SPI_READ = 0x03,
    SPI_STATUS = 0x05,
    SPI_WRITE_ENABLE = 0x06,
    SPI_SECTOR_ERASE = 0x20,
    SPI_JEDEC = 0x9F,
    SPI_BUSY = 0x01,
    SPI_WEL = 0x02
};

typedef struct {
    uint8_t *data;
    uint8_t *protected_sectors;
    uint32_t size;
    uint32_t write_align;
    uint32_t data_mask;
} sim_nor_t;

typedef struct {
    bool selected;
    bool have_cmd;
    bool write_enabled;
    bool drop_program;
    uint8_t cmd;
    uint8_t address_bytes;
    uint8_t busy_reads;
    uint32_t address;
    size_t position;
    uint8_t page[SPI_PAGE_SIZE];
    chboot_err_t error;
} sim_spi_t;

typedef struct {
    uint8_t data[PIPE_SIZE];
    size_t read_pos;
    size_t length;
} sim_pipe_t;

typedef struct {
    sim_pipe_t to_boot;
    sim_pipe_t from_boot;
    bool opened;
} sim_link_t;

static uint8_t internal_data[CHBOOT_SIM_INTERNAL_SIZE];
static uint8_t external_data[CHBOOT_SIM_EXT_SPI_SIZE];
static uint8_t internal_map[MAP_SIZE(CHBOOT_SIM_INTERNAL_SIZE)];
static uint8_t external_map[MAP_SIZE(CHBOOT_SIM_EXT_SPI_SIZE)];
static sim_nor_t internal_nor = {
    internal_data, internal_map, CHBOOT_SIM_INTERNAL_SIZE, INTERNAL_WRITE_ALIGN, 0U
};
static sim_nor_t external_nor = {
    external_data, external_map, CHBOOT_SIM_EXT_SPI_SIZE, 1U, 0U
};

static const chboot_flash_ops_t *flash_devices[CHBOOT_FLASH_DEV_CUSTOM0 + 1];
static chboot_w25qxx_t w25q_device;
static chboot_flash_ops_t w25q_ops;
static chboot_flash_ops_t external_flash;
static sim_spi_t spi;
static sim_link_t loopback;
static chboot_sim_stats_t stats;
static const uint8_t default_uid[8] = {0x58U, 0x50U, 0x01U, 0x23U, 0x45U, 0x67U, 0x9EU, 0xDAU};
static uint8_t device_uid[8];
static uint32_t ticks;
static uint32_t retained_magic;
static uint8_t retained_channel;
static bool gpio_level;
static bool initialized;
static uint32_t cut_op;
static chboot_sim_cut_mode_t cut_mode;
static jmp_buf *power_env;
static jmp_buf *jump_env;

static bool valid_span(const sim_nor_t *nor, uint32_t offset, size_t len)
{
    return offset <= nor->size && len <= nor->size - offset;
}

static bool protected_sector(const sim_nor_t *nor, uint32_t sector)
{
    return (nor->protected_sectors[sector / 8U] & (1U << (sector % 8U))) != 0U;
}

static bool protected_span(const sim_nor_t *nor, uint32_t offset, size_t len)
{
    uint32_t sector = offset / CHBOOT_SIM_SECTOR_SIZE;
    uint32_t last;

    if (len == 0U) {
        return false;
    }
    last = (offset + (uint32_t)len - 1U) / CHBOOT_SIM_SECTOR_SIZE;
    for (; sector <= last; ++sector) {
        if (protected_sector(nor, sector)) {
            return true;
        }
    }
    return false;
}

static bool next_operation(const sim_nor_t *nor)
{
    ++stats.op_counter;
    if (nor == &internal_nor) {
        ++stats.internal_op_count;
    } else {
        ++stats.spi_op_count;
    }
    return power_env != NULL && stats.op_counter == cut_op;
}

static void cut_power(void)
{
    jmp_buf *env = power_env;

    power_env = NULL;
    longjmp(*env, 1);
}

static uint8_t nor_data_mask(const sim_nor_t *nor, size_t offset)
{
    return (uint8_t)(nor->data_mask >> (8U * (offset & 3U)));
}

static chboot_err_t nor_read(void *ctx, uint32_t offset, void *data, size_t len)
{
    const sim_nor_t *nor = ctx;
    uint8_t *dst = data;

    if (!valid_span(nor, offset, len) || (len != 0U && data == NULL)) {
        return CHBOOT_ERR_PARAM;
    }
    if (len != 0U) {
        memcpy(data, nor->data + offset, len);
    }
    if (nor->data_mask != 0U) {
        for (size_t i = 0U; i < len; ++i) {
            dst[i] ^= nor_data_mask(nor, offset + i);
        }
    }
    return CHBOOT_OK;
}

static chboot_err_t nor_write(void *ctx, uint32_t offset, const void *data, size_t len)
{
    sim_nor_t *nor = ctx;
    const uint8_t *src = data;
    uint8_t *dst;
    uint8_t mask;
    bool cut;
    size_t i;

    if (!valid_span(nor, offset, len) || (len != 0U && src == NULL) ||
        offset % nor->write_align != 0U || len % nor->write_align != 0U) {
        return CHBOOT_ERR_PARAM;
    }
    if (len == 0U) {
        return CHBOOT_OK;
    }
    if (protected_span(nor, offset, len)) {
        return CHBOOT_ERR_FLASH;
    }
    dst = nor->data + offset;
    for (i = 0; i < len; ++i) {
        const uint8_t value = src[i] ^ nor_data_mask(nor, offset + i);

        if ((dst[i] & value) != value) {
            ++stats.physics_violations;
            return CHBOOT_ERR_FLASH;
        }
    }

    cut = next_operation(nor);
    if (cut && cut_mode == CHBOOT_SIM_CUT_BEFORE) {
        cut_power();
    }
    if (cut && cut_mode == CHBOOT_SIM_CUT_PARTIAL_BYTES) {
        len /= 2U;
    }
    mask = (cut && cut_mode == CHBOOT_SIM_CUT_PARTIAL_BITS) ? 0xAAU : 0U;
    for (i = 0; i < len; ++i) {
        const uint8_t value = src[i] ^ nor_data_mask(nor, offset + i);

        dst[i] &= (uint8_t)(value | mask);
    }
    if (cut) {
        cut_power();
    }
    return CHBOOT_OK;
}

static chboot_err_t nor_erase(void *ctx, uint32_t offset, size_t len)
{
    sim_nor_t *nor = ctx;

    if (!valid_span(nor, offset, len) || offset % CHBOOT_SIM_SECTOR_SIZE != 0U ||
        len % CHBOOT_SIM_SECTOR_SIZE != 0U) {
        return CHBOOT_ERR_PARAM;
    }
    if (protected_span(nor, offset, len)) {
        return CHBOOT_ERR_FLASH;
    }
    for (; len != 0U; offset += CHBOOT_SIM_SECTOR_SIZE, len -= CHBOOT_SIM_SECTOR_SIZE) {
        uint8_t *sector = nor->data + offset;
        bool cut = next_operation(nor);

        if (cut && cut_mode == CHBOOT_SIM_CUT_BEFORE) {
            cut_power();
        }
        if (cut && cut_mode == CHBOOT_SIM_CUT_PARTIAL_BITS) {
            size_t i;

            for (i = 0; i < CHBOOT_SIM_SECTOR_SIZE; ++i) {
                sector[i] |= 0x55U;
            }
        } else {
            size_t bytes = cut && cut_mode == CHBOOT_SIM_CUT_PARTIAL_BYTES ?
                           CHBOOT_SIM_SECTOR_SIZE / 2U : CHBOOT_SIM_SECTOR_SIZE;

            memset(sector, ERASED_VALUE, bytes);
        }
        if (cut) {
            cut_power();
        }
    }
    return CHBOOT_OK;
}

static chboot_err_t nor_protect(void *ctx, uint32_t offset, size_t len, bool enable)
{
    sim_nor_t *nor = ctx;

    if (!valid_span(nor, offset, len) || offset % CHBOOT_SIM_SECTOR_SIZE != 0U ||
        len % CHBOOT_SIM_SECTOR_SIZE != 0U) {
        return CHBOOT_ERR_PARAM;
    }
    for (; len != 0U; offset += CHBOOT_SIM_SECTOR_SIZE, len -= CHBOOT_SIM_SECTOR_SIZE) {
        uint32_t sector = offset / CHBOOT_SIM_SECTOR_SIZE;
        uint8_t bit = (uint8_t)(1U << (sector % 8U));
        uint8_t *byte = &nor->protected_sectors[sector / 8U];

        if (enable) {
            *byte |= bit;
        } else {
            *byte &= (uint8_t)~bit;
        }
    }
    return CHBOOT_OK;
}

static chboot_flash_ops_t internal_flash = {
    .size = CHBOOT_SIM_INTERNAL_SIZE,
    .sector_size = CHBOOT_SIM_SECTOR_SIZE,
    .write_align = INTERNAL_WRITE_ALIGN,
    .erased_val = ERASED_VALUE,
    .read = nor_read,
    .write = nor_write,
    .erase = nor_erase,
    .write_protect = nor_protect,
    .ctx = &internal_nor
};

static void spi_select(void *ctx, bool selected)
{
    sim_spi_t *bus = ctx;

    if (selected) {
        bus->selected = true;
        bus->have_cmd = false;
        bus->address_bytes = 0;
        bus->address = 0;
        bus->position = 0;
        return;
    }
    if (!bus->selected) {
        return;
    }
    bus->selected = false;
    if (!bus->have_cmd || bus->error != CHBOOT_OK) {
        return;
    }
    if (bus->cmd == SPI_WRITE_ENABLE) {
        bus->write_enabled = true;
    } else if (bus->cmd == SPI_PROGRAM || bus->cmd == SPI_SECTOR_ERASE) {
        if (!bus->write_enabled || bus->address_bytes != 3U) {
            bus->error = CHBOOT_ERR_FLASH;
            return;
        }
        bus->write_enabled = false;
        if (bus->cmd == SPI_PROGRAM) {
            if (!bus->drop_program) {
                bus->error = nor_write(&external_nor, bus->address, bus->page, bus->position);
            }
            bus->drop_program = false;
        } else {
            bus->error = nor_erase(&external_nor, bus->address, CHBOOT_SIM_SECTOR_SIZE);
        }
        if (bus->error == CHBOOT_OK) {
            bus->busy_reads = 1U;
        }
    }
}

static chboot_err_t spi_byte(sim_spi_t *bus, uint8_t tx, uint8_t *rx)
{
    static const uint8_t jedec_id[] = { 0xEFU, 0x40U, 0x15U };

    *rx = ERASED_VALUE;
    if (!bus->have_cmd) {
        if (bus->busy_reads != 0U && tx != SPI_STATUS) {
            return CHBOOT_ERR_FLASH;
        }
        bus->have_cmd = true;
        bus->cmd = tx;
        return CHBOOT_OK;
    }

    switch (bus->cmd) {
    case SPI_JEDEC:
        if (bus->position < sizeof(jedec_id)) {
            *rx = jedec_id[bus->position++];
        }
        return CHBOOT_OK;
    case SPI_STATUS:
        *rx = bus->write_enabled ? SPI_WEL : 0U;
        if (bus->busy_reads != 0U) {
            *rx |= SPI_BUSY;
            --bus->busy_reads;
        }
        return CHBOOT_OK;
    case SPI_READ:
    case SPI_PROGRAM:
    case SPI_SECTOR_ERASE:
        if (bus->address_bytes != 3U) {
            bus->address = (bus->address << 8) | tx;
            ++bus->address_bytes;
            return CHBOOT_OK;
        }
        if (bus->cmd == SPI_READ && bus->address < CHBOOT_SIM_EXT_SPI_SIZE) {
            *rx = external_data[bus->address++];
            return CHBOOT_OK;
        }
        if (bus->cmd == SPI_PROGRAM &&
            bus->position < SPI_PAGE_SIZE - bus->address % SPI_PAGE_SIZE) {
            bus->page[bus->position++] = tx;
            return CHBOOT_OK;
        }
        return CHBOOT_ERR_PARAM;
    default:
        return CHBOOT_ERR_UNSUPPORTED;
    }
}

static int spi_transfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    sim_spi_t *bus = ctx;
    size_t i;

    if (!bus->selected || bus->error != CHBOOT_OK) {
        return -1;
    }
    for (i = 0; i < len; ++i) {
        uint8_t value;

        bus->error = spi_byte(bus, tx != NULL ? tx[i] : ERASED_VALUE, &value);
        if (bus->error != CHBOOT_OK) {
            return -1;
        }
        if (rx != NULL) {
            rx[i] = value;
        }
    }
    return 0;
}

static const chboot_spi_bus_ops_t spi_bus = { spi_select, spi_transfer, &spi };

static chboot_err_t external_write(void *ctx, uint32_t offset, const void *data, size_t len)
{
    chboot_err_t err;

    spi.error = CHBOOT_OK;
    err = w25q_ops.write(ctx, offset, data, len);
    return spi.error == CHBOOT_OK ? err : spi.error;
}

static chboot_err_t external_erase(void *ctx, uint32_t offset, size_t len)
{
    chboot_err_t err;

    spi.error = CHBOOT_OK;
    err = w25q_ops.erase(ctx, offset, len);
    return spi.error == CHBOOT_OK ? err : spi.error;
}

static chboot_err_t external_read(void *ctx, uint32_t offset, void *data, size_t len)
{
    spi.error = CHBOOT_OK;
    return w25q_ops.read(ctx, offset, data, len);
}

static chboot_err_t external_protect(void *ctx, uint32_t offset, size_t len, bool enable)
{
    (void)ctx;
    return nor_protect(&external_nor, offset, len, enable);
}

static void reset_peripherals(void)
{
    memset(&stats, 0, sizeof(stats));
    memset(&spi, 0, sizeof(spi));
    memset(&loopback, 0, sizeof(loopback));
    memset(flash_devices, 0, sizeof(flash_devices));
    flash_devices[CHBOOT_FLASH_DEV_INTERNAL] = &internal_flash;
    ticks = 0U;
    cut_op = 0U;
    cut_mode = CHBOOT_SIM_CUT_BEFORE;
    power_env = NULL;
    jump_env = NULL;
}

void chboot_sim_factory_reset(void)
{
    memset(internal_data, ERASED_VALUE, sizeof(internal_data));
    memset(external_data, ERASED_VALUE, sizeof(external_data));
    memset(internal_map, 0, sizeof(internal_map));
    memset(external_map, 0, sizeof(external_map));
    memcpy(device_uid, default_uid, sizeof(device_uid));
    retained_magic = 0;
    retained_channel = 0;
    gpio_level = CHBOOT_DFU_GPIO_ACTIVE_LOW != 0;
    initialized = true;
    reset_peripherals();
}

void chboot_sim_set_internal_erased_word(uint32_t word)
{
    internal_flash.erased_word = word;
    internal_nor.data_mask = chboot_flash_erased_word(&internal_flash) ^ UINT32_MAX;
    chboot_sim_factory_reset();
}

static void ensure_initialized(void)
{
    if (!initialized) {
        chboot_sim_factory_reset();
    }
}

void chboot_sim_set_device_uid(const uint8_t uid[8])
{
    ensure_initialized();
    memcpy(device_uid, uid, sizeof(device_uid));
}

chboot_err_t chboot_port_get_device_uid(uint8_t uid[8])
{
    ensure_initialized();
    memcpy(uid, device_uid, sizeof(device_uid));
    return CHBOOT_OK;
}

void chboot_sim_reboot(void)
{
    ensure_initialized();
    reset_peripherals();
}

void chboot_sim_drop_next_spi_program(void)
{
    ensure_initialized();
    spi.drop_program = true;
}

const chboot_sim_stats_t *chboot_sim_get_stats(void)
{
    ensure_initialized();
    return &stats;
}

void chboot_sim_set_cut_mode(chboot_sim_cut_mode_t mode)
{
    ensure_initialized();
    cut_mode = mode;
}

void chboot_sim_arm_power_loss(uint32_t cut_at_op, jmp_buf *env)
{
    ensure_initialized();
    if (cut_at_op != 0U) {
        stats.op_counter = 0U;
        stats.internal_op_count = 0U;
        stats.spi_op_count = 0U;
    }
    cut_op = cut_at_op;
    power_env = cut_at_op != 0U ? env : NULL;
}

void chboot_sim_arm_jump_intercept(jmp_buf *env)
{
    ensure_initialized();
    jump_env = env;
}

void chboot_sim_set_gpio_trigger(bool level)
{
    ensure_initialized();
    gpio_level = level;
}

const chboot_spi_bus_ops_t *chboot_sim_get_spi_bus(void)
{
    ensure_initialized();
    return &spi_bus;
}

const chboot_flash_ops_t *chboot_port_get_flash(int dev)
{
    ensure_initialized();
    if (dev < 0 || dev > CHBOOT_FLASH_DEV_CUSTOM0) {
        return NULL;
    }
    if (dev == CHBOOT_FLASH_DEV_EXT_SPI && flash_devices[dev] == NULL) {
        (void)chboot_port_init();
    }
    return flash_devices[dev];
}

chboot_err_t chboot_register_flash_dev(int dev, const chboot_flash_ops_t *ops)
{
    ensure_initialized();
    if (dev < 0 || dev > CHBOOT_FLASH_DEV_CUSTOM0 || ops == NULL ||
        ops->read == NULL || ops->write == NULL || ops->erase == NULL ||
        ops->size == 0U || ops->sector_size == 0U || ops->write_align == 0U) {
        return CHBOOT_ERR_PARAM;
    }
    flash_devices[dev] = ops;
    return CHBOOT_OK;
}

chboot_err_t chboot_port_init(void)
{
    chboot_err_t err;

    ensure_initialized();
    if (flash_devices[CHBOOT_FLASH_DEV_EXT_SPI] != NULL) {
        return CHBOOT_OK;
    }
    err = chboot_w25qxx_init_flash_dev(&w25q_device, &spi_bus, &w25q_ops);
    if (err != CHBOOT_OK) {
        return err;
    }
    external_flash = w25q_ops;
    external_flash.read = external_read;
    external_flash.write = external_write;
    external_flash.erase = external_erase;
    external_flash.write_protect = external_protect;
    return chboot_register_flash_dev(CHBOOT_FLASH_DEV_EXT_SPI, &external_flash);
}

void chboot_port_deinit_before_jump(void)
{
    stats.deinit_called = true;
}

uint32_t chboot_port_get_tick_ms(void)
{
    return ticks;
}

void chboot_port_delay_ms(uint32_t ms)
{
    ticks += ms;
}

void chboot_port_system_reset(void)
{
    ensure_initialized();
    ++stats.reset_count;
}

void chboot_port_jump_to_app(uint32_t app_addr)
{
    stats.jumped = true;
    stats.jumped_addr = app_addr;
    stats.jump_deinit_called = stats.deinit_called;
    stats.jump_wdg_active = stats.wdg_active;
    if (jump_env != NULL) {
        jmp_buf *env = jump_env;

        jump_env = NULL;
        longjmp(*env, 1);
    }
}

void chboot_port_wdg_init(uint32_t timeout_ms)
{
    stats.wdg_active = timeout_ms != 0U;
    stats.wdg_timeout_ms = timeout_ms;
    ++stats.wdg_init_count;
}

void chboot_port_wdg_feed(void)
{
    ++stats.wdg_feed_count;
}

#if CHBOOT_TRANS_BLE_ENABLE
void chboot_port_service(void)
{
    chboot_port_wdg_feed();
}
#endif

bool chboot_port_gpio_read_trigger(void)
{
    ensure_initialized();
    return gpio_level;
}

void chboot_port_log_write(const char *buf, size_t len)
{
    if (buf != NULL && len != 0U) {
        (void)fwrite(buf, 1U, len, stderr);
    }
}

bool chboot_port_read_dfu_request(uint8_t *preferred_channel)
{
    ensure_initialized();
    if (retained_magic != CHBOOT_SHARED_RAM_MAGIC) {
        return false;
    }
    if (preferred_channel != NULL) {
        *preferred_channel = retained_channel;
    }
    return true;
}

void chboot_port_write_dfu_request(uint8_t preferred_channel)
{
    ensure_initialized();
    retained_channel = preferred_channel;
    retained_magic = CHBOOT_SHARED_RAM_MAGIC;
}

void chboot_port_clear_dfu_request(void)
{
    ensure_initialized();
    retained_magic = 0U;
    retained_channel = 0U;
}

static size_t pipe_write(sim_pipe_t *pipe, const uint8_t *src, size_t len)
{
    size_t pos = (pipe->read_pos + pipe->length) % PIPE_SIZE;
    size_t i;

    if (len > PIPE_SIZE - pipe->length) {
        len = PIPE_SIZE - pipe->length;
    }
    for (i = 0; i < len; ++i) {
        pipe->data[pos] = src[i];
        pos = (pos + 1U) % PIPE_SIZE;
    }
    pipe->length += len;
    return len;
}

static size_t pipe_read(sim_pipe_t *pipe, uint8_t *dst, size_t len)
{
    size_t i;

    if (len > pipe->length) {
        len = pipe->length;
    }
    for (i = 0; i < len; ++i) {
        dst[i] = pipe->data[pipe->read_pos];
        pipe->read_pos = (pipe->read_pos + 1U) % PIPE_SIZE;
    }
    pipe->length -= len;
    return len;
}

static int loop_init(void *ctx)
{
    sim_link_t *link = ctx;

    link->opened = true;
    return 0;
}

static void loop_deinit(void *ctx)
{
    sim_link_t *link = ctx;

    link->opened = false;
}

static int loop_send(void *ctx, const uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    sim_link_t *link = ctx;

    if (!link->opened || (buf == NULL && len != 0U)) {
        return CHBOOT_ERR_PARAM;
    }
    if (len > PIPE_SIZE - link->from_boot.length) {
        chboot_port_delay_ms(timeout_ms);
        return CHBOOT_ERR_TIMEOUT;
    }
    return (int)pipe_write(&link->from_boot, buf, len);
}

static int loop_recv(void *ctx, uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    sim_link_t *link = ctx;
    size_t received;

    if (!link->opened || (buf == NULL && len != 0U)) {
        return CHBOOT_ERR_PARAM;
    }
    received = pipe_read(&link->to_boot, buf, len);
    if (received == 0U) {
        chboot_port_delay_ms(timeout_ms);
    }
    return (int)received;
}

const chboot_link_ops_t *chboot_sim_get_loopback_link(void)
{
    static const chboot_link_ops_t ops = {
        .name = "loopback",
        .max_mtu = 1024U,
        .channel = CHBOOT_CHANNEL_CUSTOM,
        .init = loop_init,
        .deinit = loop_deinit,
        .send = loop_send,
        .recv = loop_recv,
        .ctx = &loopback
    };

    ensure_initialized();
    return &ops;
}

size_t chboot_sim_link_write(const void *data, size_t len)
{
    ensure_initialized();
    return data == NULL ? 0U : pipe_write(&loopback.to_boot, data, len);
}

size_t chboot_sim_link_read(void *data, size_t len)
{
    ensure_initialized();
    return data == NULL ? 0U : pipe_read(&loopback.from_boot, data, len);
}
