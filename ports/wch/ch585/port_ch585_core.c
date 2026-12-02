#include "ch585_port_internal.h"

#if CHBOOT_TRANS_BLE_ENABLE && !defined(CHBOOT_WCH_APP_ONLY)
#include "port_ch585_ble.h"
#endif

#define TICK_PERIOD_MS 1000U
#define WWDG_DIVISOR 131072U
#define WWDG_PERIOD_COUNTS 256U

static volatile uint32_t s_tick_epoch_ms;
static uint32_t s_cycles_per_ms;
#if CHBOOT_WATCHDOG_ENABLE
static uint8_t s_wdg_reload;
#endif

static chboot_err_t clock_init(void)
{
    SYS_CLKTypeDef source;

    switch (CH585_CLOCK_HZ) {
    case 78000000U: source = CLK_SOURCE_HSE_PLL_78MHz; break;
    case 62400000U: source = CLK_SOURCE_HSE_PLL_62_4MHz; break;
    case 52000000U: source = CLK_SOURCE_HSE_PLL_52MHz; break;
    case 39000000U: source = CLK_SOURCE_HSE_PLL_39MHz; break;
    case 32000000U: source = CLK_SOURCE_HSE_32MHz; break;
    case 26000000U: source = CLK_SOURCE_HSE_PLL_26MHz; break;
    case 24000000U: source = CLK_SOURCE_HSE_PLL_24MHz; break;
    case 19500000U: source = CLK_SOURCE_HSE_PLL_19_5MHz; break;
    case 16000000U: source = CLK_SOURCE_HSE_16MHz; break;
    case 13000000U: source = CLK_SOURCE_HSE_PLL_13MHz; break;
    case 8000000U: source = CLK_SOURCE_HSE_8MHz; break;
    case 6400000U: source = CLK_SOURCE_HSE_6_4MHz; break;
    case 4000000U: source = CLK_SOURCE_HSE_4MHz; break;
    case 2000000U: source = CLK_SOURCE_HSE_2MHz; break;
    case 1000000U: source = CLK_SOURCE_HSI_1MHz; break;
    case 32000U: source = CLK_SOURCE_32KHz; break;
    default: return CHBOOT_ERR_UNSUPPORTED;
    }
#if CHBOOT_TRANS_BLE_ENABLE && !defined(CHBOOT_WCH_APP_ONLY)
    HSECFG_Capacitance(HSECap_18p);
#endif
    SetSysClock(source);
    return CHBOOT_OK;
}

static void tick_init(void)
{
    uint32_t irq = __risc_v_disable_irq();

    SysTick->CTLR = 0U;
    SysTick->SR = 0U;
    SysTick->CNTL = 0U;
    s_tick_epoch_ms = 0U;
    s_cycles_per_ms = GetSysClock() / 1000U;
    /* A long reload interval preserves elapsed time during sector erase. */
    SysTick->CMP = s_cycles_per_ms * TICK_PERIOD_MS - 1U;
    PFIC_ClearPendingIRQ(SysTick_IRQn);
    PFIC_EnableIRQ(SysTick_IRQn);
    SysTick->CTLR = SysTick_CTLR_STRE | SysTick_CTLR_STCLK |
                   SysTick_CTLR_STIE | SysTick_CTLR_STE;
    __risc_v_enable_irq(irq);
}

__HIGH_CODE __INTERRUPT void SysTick_Handler(void)
{
    uint32_t irq = __risc_v_disable_irq();

    if ((SysTick->SR & SysTick_SR_CNTIF) != 0U) {
        s_tick_epoch_ms += TICK_PERIOD_MS;
        SysTick->SR = 0U;
    }
    __risc_v_enable_irq(irq);
}

uint32_t chboot_port_get_tick_ms(void)
{
    uint32_t irq = __risc_v_disable_irq();
    uint32_t ms = s_tick_epoch_ms;
    uint32_t cycles = SysTick->CNTL;

    if ((SysTick->SR & SysTick_SR_CNTIF) != 0U) {
        ms += TICK_PERIOD_MS;
        cycles = SysTick->CNTL;
    }
    __risc_v_enable_irq(irq);
    return s_cycles_per_ms == 0U ? 0U : ms + cycles / s_cycles_per_ms;
}

void chboot_port_delay_ms(uint32_t ms)
{
    uint32_t start = chboot_port_get_tick_ms();

    while (chboot_port_get_tick_ms() - start < ms) {
#if CHBOOT_TRANS_BLE_ENABLE && !defined(CHBOOT_WCH_APP_ONLY)
        ch585_ble_process();
#endif
    }
}

chboot_err_t chboot_port_init(void)
{
    chboot_err_t err = clock_init();

    if (err != CHBOOT_OK) {
        return err;
    }
    tick_init();
#if CHBOOT_DFU_GPIO_ENABLE
    if (!ch58x_gpio_valid(CHBOOT_DFU_GPIO_PIN)) {
        return CHBOOT_ERR_PARAM;
    }
    ch58x_gpio_mode(CHBOOT_DFU_GPIO_PIN, CHBOOT_DFU_GPIO_ACTIVE_LOW ? GPIO_ModeIN_PU : GPIO_ModeIN_PD);
#endif
    (void)ch585_uart_log_init();
    return ch585_flash_init();
}

chboot_err_t chboot_port_get_device_uid(uint8_t uid[8])
{
    uint8_t id[8] __attribute__((aligned(4))) = {0};
    uint32_t irq = __risc_v_disable_irq();

    GET_UNIQUE_ID(id);
    __risc_v_enable_irq(irq);
    if ((id[0] | id[1] | id[2] | id[3] | id[4] | id[5]) == 0U ||
        (id[0] & id[1] & id[2] & id[3] & id[4] & id[5]) == 0xFFU) {
        return CHBOOT_ERR_IO;
    }
    memcpy(uid, id, sizeof(id));
    return CHBOOT_OK;
}

bool chboot_port_gpio_read_trigger(void)
{
#if CHBOOT_DFU_GPIO_ENABLE
    return ch58x_gpio_read(CHBOOT_DFU_GPIO_PIN);
#else
    return CHBOOT_DFU_GPIO_ACTIVE_LOW != 0;
#endif
}

void chboot_port_wdg_init(uint32_t timeout_ms)
{
#if CHBOOT_WATCHDOG_ENABLE
    const uint32_t count_ms = WWDG_DIVISOR * 1000U;
    uint64_t counts = ((uint64_t)timeout_ms * GetSysClock() + count_ms - 1U) / count_ms;

    if (counts == 0U) {
        counts = 1U;
    } else if (counts > WWDG_PERIOD_COUNTS) {
        counts = WWDG_PERIOD_COUNTS;
    }
    s_wdg_reload = (uint8_t)(WWDG_PERIOD_COUNTS - counts);
    WWDG_ITCfg(DISABLE);
    R8_WDOG_COUNT = s_wdg_reload;
    WWDG_ResetCfg(ENABLE);
#else
    (void)timeout_ms;
#endif
}

void chboot_port_wdg_feed(void)
{
#if CHBOOT_WATCHDOG_ENABLE
    R8_WDOG_COUNT = s_wdg_reload;
#endif
}

#if CHBOOT_TRANS_BLE_ENABLE && !defined(CHBOOT_WCH_APP_ONLY)
void chboot_port_service(void)
{
    chboot_port_wdg_feed();
    if (ch585_ble_is_active()) {
        chboot_port_delay_ms(1U);
    }
}
#endif

void chboot_port_system_reset(void)
{
    (void)__risc_v_disable_irq();
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    SYS_ResetExecute();
    for (;;) {
    }
}

void chboot_port_deinit_before_jump(void)
{
    uint16_t clocks = BIT_SLP_CLK_UART0 | BIT_SLP_CLK_UART1 | BIT_SLP_CLK_UART2 |
                      BIT_SLP_CLK_UART3 | BIT_SLP_CLK_SPI0 | BIT_SLP_CLK_USB | BIT_SLP_CLK_BLE;
    (void)__risc_v_disable_irq();
    PFIC->IRER[0] = UINT32_MAX;
    PFIC->IRER[1] = UINT32_MAX;
    for (unsigned int i = 0U; i < 4U; ++i) {
        PFIC->VTFADDR[i] = 0U;
    }
    SysTick->CTLR = 0U;
    SysTick->SR = 0U;
    SysTick->CNTL = 0U;
    ch585_uart_shutdown();
    ch585_spi0_shutdown();

    if ((R8_SLP_CLK_OFF1 & RB_SLP_CLK_USB) == 0U) {
        R8_USB_INT_EN = 0U;
        R8_USB_CTRL = RB_UC_RESET_SIE | RB_UC_CLR_ALL;
        R8_USB_CTRL = 0U;
        R8_UDEV_CTRL = 0U;
    }
    R16_PIN_CONFIG &= (uint16_t)~(RB_PIN_USB_EN | RB_UDP_PU_EN);
#if CHBOOT_MCU_HAS_USBHS
    if ((R8_SLP_CLK_OFF1 & RB_SLP_CLK_USB2) == 0U) {
        R8_USB2_INT_EN = 0U;
        R8_USB2_CTRL = USBHS_UD_RST_LINK | USBHS_UD_RST_SIE;
        R8_USB2_CTRL = 0U;
        R8_USBHS_PLL_CTRL &= (uint8_t)~USBHS_PLL_EN;
    }
    R16_PIN_CONFIG &= (uint16_t)~RB_PIN_USB2_EN;
    clocks |= RB_SLP_CLK_USB2 << 8;
#endif
    PWR_PeriphClkCfg(DISABLE, clocks);
    PFIC->IPRR[0] = UINT32_MAX;
    PFIC->IPRR[1] = UINT32_MAX;
}

void chboot_port_jump_to_app(uint32_t app_addr)
{
    (void)__risc_v_disable_irq();
    chboot_port_wdg_feed();
    /* jr preserves M-mode at the application entry. */
    __asm__ volatile("fence iorw, iorw\n\tfence.i\n\tjr %0" :: "r"(app_addr) : "memory");
    __builtin_unreachable();
}
