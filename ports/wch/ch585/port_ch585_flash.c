#include "ch585_port_internal.h"

#if CHBOOT_TRANS_BLE_ENABLE && !defined(CHBOOT_WCH_APP_ONLY)
#include "port_ch585_ble.h"
#endif

#if CHBOOT_SLOT1_MEDIUM == CHBOOT_MEDIUM_EXT_SPI
#include "chboot_w25qxx.h"
#endif

#define FLASH_WRITE_GATES (RB_ROM_CTRL_EN | RB_ROM_DATA_WE | RB_ROM_CODE_WE)
#define CODE_FLASH_ERASED_WORD UINT32_C(0xF3F9BDA9)
#define SPI0_IRQ_FLAGS (RB_SPI_IF_CNT_END | RB_SPI_IF_BYTE_END | RB_SPI_IF_FIFO_HF | \
                        RB_SPI_IF_DMA_END | RB_SPI_IF_FIFO_OV | RB_SPI_IF_FST_BYTE)

static uint32_t s_flash_bounce[EEPROM_PAGE_SIZE / sizeof(uint32_t)];
static volatile uint32_t s_protected_prefix = CHBOOT_BOOT_WRITE_PROTECT ? CHBOOT_BOOT_SIZE : 0U;

static bool flash_range_valid(uint32_t offset, size_t len)
{
    return offset <= FLASH_ROM_MAX_SIZE && len <= FLASH_ROM_MAX_SIZE - offset;
}

static chboot_err_t flash_read(void *ctx, uint32_t offset, void *buf, size_t len)
{
    uint8_t *dst = buf;
    const volatile uint8_t *src = (const volatile uint8_t *)(uintptr_t)(CHBOOT_FLASH_BASE + offset);

    (void)ctx;
    if (!flash_range_valid(offset, len) || (dst == NULL && len != 0U)) {
        return CHBOOT_ERR_PARAM;
    }
    while (len-- != 0U) {
        *dst++ = *src++;
    }
    return CHBOOT_OK;
}

static __attribute__((section(".highcode"), noinline))
uint32_t flash_command(uint8_t cmd, uint32_t offset, void *buffer, uint32_t len)
{
    uint32_t result;

    chboot_port_wdg_feed();
    result = FLASH_EEPROM_CMD(cmd, offset, buffer, len);
    __asm__ volatile("fence.i" ::: "memory");
    chboot_port_wdg_feed();
    return result;
}

static chboot_err_t flash_write_page(uint32_t offset, uint32_t len)
{
    if (flash_command(CMD_FLASH_ROM_WRITE, offset, s_flash_bounce, len) != 0U) {
        return CHBOOT_ERR_FLASH;
    }
    return flash_command(CMD_FLASH_ROM_VERIFY, offset, s_flash_bounce, len) == 0U ?
           CHBOOT_OK : CHBOOT_ERR_VERIFY;
}

static chboot_err_t flash_write(void *ctx, uint32_t offset, const void *buf, size_t len)
{
    const uint8_t *src = buf;

    (void)ctx;
    if (!flash_range_valid(offset, len) || (buf == NULL && len != 0U) ||
        offset % FLASH_MIN_WR_SIZE != 0U || len % FLASH_MIN_WR_SIZE != 0U) {
        return CHBOOT_ERR_PARAM;
    }
    while (len != 0U) {
        size_t count = sizeof(s_flash_bounce) - offset % sizeof(s_flash_bounce);
        uint32_t irq;
        chboot_err_t err = CHBOOT_ERR_FLASH;

        if (count > len) {
            count = len;
        }
        irq = __risc_v_disable_irq();
        if (offset >= s_protected_prefix) {
            /* ISP585 reads the source from aligned SRAM while CodeFlash is busy. */
            memcpy(s_flash_bounce, src, count);
            err = flash_write_page(offset, (uint32_t)count);
        }
        __risc_v_enable_irq(irq);
        if (err != CHBOOT_OK) {
            return err;
        }
#if CHBOOT_TRANS_BLE_ENABLE && !defined(CHBOOT_WCH_APP_ONLY)
        ch585_ble_process();
#endif
        offset += (uint32_t)count;
        src += count;
        len -= count;
    }
    return CHBOOT_OK;
}

static chboot_err_t flash_erase(void *ctx, uint32_t offset, size_t len)
{
    (void)ctx;
    if (!flash_range_valid(offset, len) ||
        offset % EEPROM_BLOCK_SIZE != 0U || len % EEPROM_BLOCK_SIZE != 0U) {
        return CHBOOT_ERR_PARAM;
    }
    while (len != 0U) {
        const volatile uint32_t *words =
            (const volatile uint32_t *)(uintptr_t)(CHBOOT_FLASH_BASE + offset);
        uint32_t irq = __risc_v_disable_irq();
        uint32_t result = offset >= s_protected_prefix ?
                          flash_command(CMD_FLASH_ROM_ERASE, offset, NULL, EEPROM_BLOCK_SIZE) : 1U;

        __risc_v_enable_irq(irq);
        if (result != 0U) {
            return CHBOOT_ERR_FLASH;
        }
        /* The CodeFlash scrambler maps erased cells to this word. */
        for (size_t i = 0U; i < EEPROM_BLOCK_SIZE / sizeof(*words); ++i) {
            if (words[i] != CODE_FLASH_ERASED_WORD) {
                return CHBOOT_ERR_VERIFY;
            }
        }
        chboot_port_wdg_feed();
#if CHBOOT_TRANS_BLE_ENABLE && !defined(CHBOOT_WCH_APP_ONLY)
        ch585_ble_process();
#endif
        offset += EEPROM_BLOCK_SIZE;
        len -= EEPROM_BLOCK_SIZE;
    }
    return CHBOOT_OK;
}

static chboot_err_t flash_protect(void *ctx, uint32_t offset, size_t len, bool enable)
{
    uint32_t irq;
    uint8_t config;

    (void)ctx;
    if (!flash_range_valid(offset, len) || len % EEPROM_BLOCK_SIZE != 0U) {
        return CHBOOT_ERR_PARAM;
    }
    if (offset != 0U || !enable) {
        return CHBOOT_ERR_UNSUPPORTED;
    }
    irq = __risc_v_disable_irq();
    config = R8_GLOB_ROM_CFG;
    /* ISP585 opens the write gates only for the duration of a command. */
    if ((config & FLASH_WRITE_GATES) != 0U) {
        sys_safe_access_enable();
        R8_GLOB_ROM_CFG = config & RB_ROM_CODE_OFS;
        sys_safe_access_disable();
    }
    if (len > s_protected_prefix) {
        s_protected_prefix = (uint32_t)len;
    }
    config = R8_GLOB_ROM_CFG;
    __risc_v_enable_irq(irq);
    return (config & FLASH_WRITE_GATES) == 0U ? CHBOOT_OK : CHBOOT_ERR_FLASH;
}

static const chboot_flash_ops_t internal_flash = {
    .size = FLASH_ROM_MAX_SIZE,
    .sector_size = EEPROM_BLOCK_SIZE,
    .write_align = FLASH_MIN_WR_SIZE,
    .erased_val = 0xFFU,
    .read = flash_read,
    .write = flash_write,
    .erase = flash_erase,
    .write_protect = flash_protect,
    .erased_word = CODE_FLASH_ERASED_WORD
};

static const chboot_flash_ops_t *s_flash_devices[CHBOOT_FLASH_DEV_CUSTOM0 + 1] = {
    [CHBOOT_FLASH_DEV_INTERNAL] = &internal_flash
};

const chboot_flash_ops_t *chboot_port_get_flash(int dev)
{
    return dev >= 0 && dev <= CHBOOT_FLASH_DEV_CUSTOM0 ? s_flash_devices[dev] : NULL;
}

chboot_err_t chboot_register_flash_dev(int dev, const chboot_flash_ops_t *ops)
{
    if (dev < 0 || dev > CHBOOT_FLASH_DEV_CUSTOM0 || ops == NULL ||
        ops->read == NULL || ops->write == NULL || ops->erase == NULL ||
        ops->size == 0U || ops->sector_size == 0U || ops->write_align == 0U) {
        return CHBOOT_ERR_PARAM;
    }
    s_flash_devices[dev] = ops;
    return CHBOOT_OK;
}

#if CHBOOT_SLOT1_MEDIUM == CHBOOT_MEDIUM_EXT_SPI
#define SPI_BYTE_POLLS 4096U
#define SPI_BYTE_COMPLETE (RB_SPI_IF_BYTE_END | RB_SPI_FREE)

static chboot_w25qxx_t s_w25qxx;
static chboot_flash_ops_t s_spi_flash;
static bool s_spi0_open;

static void spi0_select(void *ctx, bool selected)
{
    (void)ctx;
    ch58x_gpio_write(CHBOOT_EXT_FLASH_CS_PIN, !selected);
}

static int spi0_transfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    size_t i;

    chboot_port_wdg_feed();
    for (i = 0U; i < len; ++i) {
        uint32_t polls = SPI_BYTE_POLLS;
        uint8_t byte;

        R16_SPI0_TOTAL_CNT = 1U;
        R8_SPI0_INT_FLAG = RB_SPI_IF_BYTE_END | RB_SPI_IF_CNT_END;
        R8_SPI0_FIFO = tx == NULL ? 0xFFU : tx[i];
        /* Keep CS low until the final SCK edge has completed. */
        while ((R8_SPI0_INT_FLAG & SPI_BYTE_COMPLETE) != SPI_BYTE_COMPLETE) {
            if (--polls == 0U) {
                spi0_select(ctx, false);
                R8_SPI0_CTRL_MOD = RB_SPI_ALL_CLEAR;
                R8_SPI0_CTRL_MOD = RB_SPI_MOSI_OE | RB_SPI_SCK_OE;
                R8_SPI0_INT_FLAG = SPI0_IRQ_FLAGS;
                return -1;
            }
        }
        byte = R8_SPI0_BUFFER;
        if (rx != NULL) {
            rx[i] = byte;
        }
        chboot_port_wdg_feed();
    }
    return 0;
}
#endif

void ch585_spi0_shutdown(void)
{
#if CHBOOT_SLOT1_MEDIUM == CHBOOT_MEDIUM_EXT_SPI
    if (s_spi0_open) {
        spi0_select(NULL, false);
        s_spi0_open = false;
    }
    if (s_flash_devices[CHBOOT_FLASH_DEV_EXT_SPI] == &s_spi_flash) {
        s_flash_devices[CHBOOT_FLASH_DEV_EXT_SPI] = NULL;
    }
#endif
    if ((R8_SLP_CLK_OFF1 & RB_SLP_CLK_SPI0) == 0U) {
        R8_SPI0_INTER_EN = 0U;
        R8_SPI0_CTRL_CFG = 0U;
        R8_SPI0_CTRL_MOD = RB_SPI_ALL_CLEAR;
        R8_SPI0_CTRL_MOD = 0U;
        R8_SPI0_INT_FLAG = SPI0_IRQ_FLAGS;
    }
}

chboot_err_t ch585_flash_init(void)
{
#if CHBOOT_SLOT1_MEDIUM == CHBOOT_MEDIUM_EXT_SPI
    static const chboot_spi_bus_ops_t bus = {
        .select = spi0_select,
        .transfer = spi0_transfer
    };
    uint32_t clock = GetSysClock();
    uint32_t divisor = clock / CHBOOT_EXT_FLASH_CLK_HZ + (clock % CHBOOT_EXT_FLASH_CLK_HZ != 0U);
    chboot_err_t err;

    if (s_flash_devices[CHBOOT_FLASH_DEV_EXT_SPI] != NULL) {
        return CHBOOT_OK;
    }
    if (CHBOOT_EXT_FLASH_SPI_BUS != 0U || divisor > UINT8_MAX) {
        return CHBOOT_ERR_UNSUPPORTED;
    }
    if (!ch58x_gpio_valid(CHBOOT_EXT_FLASH_CS_PIN) ||
        (CHBOOT_EXT_FLASH_CS_PIN >= CH58X_PA(13) && CHBOOT_EXT_FLASH_CS_PIN <= CH58X_PA(15))) {
        return CHBOOT_ERR_PARAM;
    }
    spi0_select(NULL, false);
    ch58x_gpio_mode(CHBOOT_EXT_FLASH_CS_PIN, GPIO_ModeOut_PP_5mA);
    GPIOPinRemap(DISABLE, RB_PIN_SPI0);
    GPIOA_ResetBits(GPIO_Pin_13 | GPIO_Pin_14);
    GPIOA_ModeCfg(GPIO_Pin_13 | GPIO_Pin_14, GPIO_ModeOut_PP_5mA);
    ch58x_gpio_mode(CH58X_PA(15), GPIO_ModeIN_PU);
    PWR_PeriphClkCfg(ENABLE, BIT_SLP_CLK_SPI0);
    PFIC_DisableIRQ(SPI0_IRQn);
    R8_SPI0_INTER_EN = 0U;
    R8_SPI0_CTRL_CFG = 0U;
    SPI0_MasterDefInit();
    SPI0_DataMode(Mode0_HighBitINFront);
    SPI0_CLKCfg((uint8_t)(divisor < 2U ? 2U : divisor));
    R8_SPI0_INT_FLAG = SPI0_IRQ_FLAGS;
    PFIC_ClearPendingIRQ(SPI0_IRQn);
    s_spi0_open = true;

    err = chboot_w25qxx_init_flash_dev(&s_w25qxx, &bus, &s_spi_flash);
    if (err == CHBOOT_OK) {
        err = s_spi_flash.size < CHBOOT_EXT_FLASH_SIZE ? CHBOOT_ERR_SIZE :
              chboot_register_flash_dev(CHBOOT_FLASH_DEV_EXT_SPI, &s_spi_flash);
    }
    if (err != CHBOOT_OK) {
        ch585_spi0_shutdown();
        PWR_PeriphClkCfg(DISABLE, BIT_SLP_CLK_SPI0);
    }
    return err;
#else
    return CHBOOT_OK;
#endif
}
