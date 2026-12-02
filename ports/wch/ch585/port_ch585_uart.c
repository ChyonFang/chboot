#include <limits.h>

#include "ch585_port_internal.h"
#include "chboot_transport.h"

#define UART_RX_CAPACITY 512U
#define UART_RX_MASK (UART_RX_CAPACITY - 1U)
#define UART_RX_ERRORS (RB_LSR_OVER_ERR | RB_LSR_PAR_ERR | RB_LSR_FRAME_ERR | \
                        RB_LSR_BREAK_ERR | RB_LSR_ERR_RX_FIFO)
#define UART_DRAIN_MS 20U
#define UART_LOG_TIMEOUT_MS 100U

typedef struct {
    volatile uint8_t *reg;
    IRQn_Type irq;
    uint16_t clock;
    uint16_t remap;
    uint16_t rx[2];
    uint16_t tx[2];
} uart_t;

static const uart_t uart_ports[] = {
    {BA_UART0, UART0_IRQn, BIT_SLP_CLK_UART0, RB_PIN_UART0,
     {CH58X_PB(4), CH58X_PA(15)}, {CH58X_PB(7), CH58X_PA(14)}},
    {BA_UART1, UART1_IRQn, BIT_SLP_CLK_UART1, RB_PIN_UART1,
     {CH58X_PA(8), CH58X_PB(12)}, {CH58X_PA(9), CH58X_PB(13)}},
    {BA_UART2, UART2_IRQn, BIT_SLP_CLK_UART2, RB_PIN_UART2,
     {CH58X_PA(6), CH58X_PB(22)}, {CH58X_PA(7), CH58X_PB(23)}},
    {BA_UART3, UART3_IRQn, BIT_SLP_CLK_UART3, RB_PIN_UART3,
     {CH58X_PA(4), CH58X_PB(20)}, {CH58X_PA(5), CH58X_PB(21)}}
};

static const uart_t *s_log_uart;
static const uart_t *s_dfu_uart;

static const uart_t *uart_port(unsigned int index)
{
    return index < sizeof(uart_ports) / sizeof(uart_ports[0]) ? &uart_ports[index] : NULL;
}

static chboot_err_t uart_open(const uart_t *uart, unsigned int alternate, uint32_t baud)
{
    uint32_t clock = GetSysClock() / 8U;
    uint32_t prescale;
    uint32_t divisor;
    uint32_t target_clock;
    uint32_t error;

    if (baud == 0U || baud > clock) {
        return CHBOOT_ERR_UNSUPPORTED;
    }
    prescale = ((clock + baud - 1U) / baud - 1U) / UINT16_MAX + 1U;
    if (prescale > 127U) {
        return CHBOOT_ERR_UNSUPPORTED;
    }
    target_clock = prescale * baud;
    divisor = (clock + target_clock / 2U) / target_clock;
    target_clock *= divisor;
    error = target_clock > clock ? target_clock - clock : clock - target_clock;
    if (baud == 921600U ? error * 100U >= target_clock : error * 100U > target_clock * 3U) {
        return CHBOOT_ERR_UNSUPPORTED;
    }

    PFIC_DisableIRQ(uart->irq);
    PWR_PeriphClkCfg(ENABLE, uart->clock);
    uart->reg[UART_IER] = RB_IER_RESET;
    GPIOPinRemap(alternate != 0U ? ENABLE : DISABLE, uart->remap);
    ch58x_gpio_write(uart->tx[alternate], true);
    ch58x_gpio_mode(uart->tx[alternate], GPIO_ModeOut_PP_5mA);
    ch58x_gpio_mode(uart->rx[alternate], GPIO_ModeIN_PU);
    uart->reg[UART_LCR] = RB_LCR_WORD_SZ;
    *(volatile uint16_t *)(uart->reg + UART_DLL) = (uint16_t)divisor;
    uart->reg[UART_DIV] = (uint8_t)prescale;
    uart->reg[UART_FCR] = (2U << 6) | RB_FCR_TX_FIFO_CLR | RB_FCR_RX_FIFO_CLR | RB_FCR_FIFO_EN;
    uart->reg[UART_IER] = RB_IER_TXD_EN;
    PFIC_ClearPendingIRQ(uart->irq);
    return CHBOOT_OK;
}

static void uart_wait_idle(const uart_t *uart)
{
    uint32_t start = chboot_port_get_tick_ms();

    while ((uart->reg[UART_LSR] & RB_LSR_TX_ALL_EMP) == 0U &&
           chboot_port_get_tick_ms() - start < UART_DRAIN_MS) {
    }
}

static void uart_close(const uart_t *uart)
{
    if (uart != NULL) {
        PFIC_DisableIRQ(uart->irq);
        uart->reg[UART_IER] = RB_IER_TXD_EN;
        uart_wait_idle(uart);
        uart->reg[UART_IER] = RB_IER_RESET;
        PFIC_ClearPendingIRQ(uart->irq);
        PWR_PeriphClkCfg(DISABLE, uart->clock);
    }
}

static int uart_send(const uart_t *uart, const uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    uint32_t start = chboot_port_get_tick_ms();
    size_t sent = 0U;

    while (sent < len) {
        if (uart->reg[UART_TFC] < UART_FIFO_SIZE) {
            uart->reg[UART_THR] = buf[sent++];
        } else if (chboot_port_get_tick_ms() - start >= timeout_ms) {
            return sent == 0U ? CHBOOT_ERR_TIMEOUT : (int)sent;
        }
    }
    return (int)sent;
}

chboot_err_t ch585_uart_log_init(void)
{
    const uart_t *uart;
    chboot_err_t err;

    if (CHBOOT_LOG_LEVEL == 0) {
        return CHBOOT_OK;
    }
    uart = uart_port(CHBOOT_LOG_UART_PORT);
    if (uart == NULL) {
        return CHBOOT_ERR_PARAM;
    }
    err = uart_open(uart, 0U, CHBOOT_LOG_UART_BAUD);
    if (err == CHBOOT_OK) {
        s_log_uart = uart;
    }
    return err;
}

void chboot_port_log_write(const char *buf, size_t len)
{
    /* The DFU channel owns TX and its baud rate until link teardown. */
    if (s_log_uart != NULL && s_log_uart != s_dfu_uart && buf != NULL && len <= INT_MAX) {
        (void)uart_send(s_log_uart, (const uint8_t *)buf, len, UART_LOG_TIMEOUT_MS);
    }
}

void ch585_uart_shutdown(void)
{
    if (s_dfu_uart != s_log_uart) {
        uart_close(s_dfu_uart);
    }
    uart_close(s_log_uart);
    s_dfu_uart = NULL;
    s_log_uart = NULL;
}

#ifndef CHBOOT_WCH_APP_ONLY
static uint8_t s_rx[UART_RX_CAPACITY];
static volatile uint16_t s_rx_head;
static volatile uint16_t s_rx_tail;
static volatile bool s_rx_error;

static __HIGH_CODE void uart_rx_drain(volatile uint8_t *reg)
{
    uint16_t head = s_rx_head;

    for (;;) {
        uint8_t status = reg[UART_LSR];
        uint8_t byte;

        if ((status & UART_RX_ERRORS) != 0U) {
            s_rx_error = true;
        }
        if (reg[UART_RFC] == 0U) {
            break;
        }
        byte = reg[UART_RBR];
        if ((uint16_t)(head - s_rx_tail) < UART_RX_CAPACITY) {
            s_rx[head & UART_RX_MASK] = byte;
            ++head;
        } else {
            s_rx_error = true;
        }
    }
    s_rx_head = head;
}

#if CHBOOT_TRANS_UART_PORT == 0U
__HIGH_CODE __INTERRUPT void UART0_IRQHandler(void)
{
    uart_rx_drain(BA_UART0);
}
#elif CHBOOT_TRANS_UART_PORT == 1U
__HIGH_CODE __INTERRUPT void UART1_IRQHandler(void)
{
    uart_rx_drain(BA_UART1);
}
#elif CHBOOT_TRANS_UART_PORT == 2U
__HIGH_CODE __INTERRUPT void UART2_IRQHandler(void)
{
    uart_rx_drain(BA_UART2);
}
#elif CHBOOT_TRANS_UART_PORT == 3U
__HIGH_CODE __INTERRUPT void UART3_IRQHandler(void)
{
    uart_rx_drain(BA_UART3);
}
#endif

static int link_init(void *ctx)
{
    const uart_t *uart = uart_port(CHBOOT_TRANS_UART_PORT);
    unsigned int alternate;
    chboot_err_t err;

    (void)ctx;
    if (s_dfu_uart != NULL) {
        return CHBOOT_OK;
    }
    if (uart == NULL) {
        return CHBOOT_ERR_PARAM;
    }
    for (alternate = 0U; alternate < 2U; ++alternate) {
        if (uart->rx[alternate] == CHBOOT_TRANS_UART_RX_PIN &&
            uart->tx[alternate] == CHBOOT_TRANS_UART_TX_PIN) {
            break;
        }
    }
    if (alternate == 2U) {
        return CHBOOT_ERR_PARAM;
    }
    if (s_log_uart == uart) {
        uart_wait_idle(uart);
    }
    err = uart_open(uart, alternate, CHBOOT_TRANS_UART_BAUDRATE);
    if (err != CHBOOT_OK) {
        return err;
    }

    s_rx_head = 0U;
    s_rx_tail = 0U;
    s_rx_error = false;
    s_dfu_uart = uart;
    uart->reg[UART_MCR] = RB_MCR_INT_OE;
    uart->reg[UART_IER] = RB_IER_TXD_EN | RB_IER_RECV_RDY | RB_IER_LINE_STAT;
    PFIC_EnableIRQ(uart->irq);
    return CHBOOT_OK;
}

static void link_deinit(void *ctx)
{
    const uart_t *uart = s_dfu_uart;

    (void)ctx;
    uart_close(uart);
    s_dfu_uart = NULL;
    if (uart != NULL && uart == s_log_uart) {
        s_log_uart = NULL;
        (void)ch585_uart_log_init();
    }
}

static int link_send(void *ctx, const uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    (void)ctx;
    if (s_dfu_uart == NULL || len > INT_MAX || (buf == NULL && len != 0U)) {
        return CHBOOT_ERR_PARAM;
    }
    return uart_send(s_dfu_uart, buf, len, timeout_ms);
}

static int link_recv(void *ctx, uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    uint32_t start = chboot_port_get_tick_ms();

    (void)ctx;
    if (s_dfu_uart == NULL || (buf == NULL && len != 0U)) {
        return CHBOOT_ERR_PARAM;
    }
    if (len == 0U) {
        return 0;
    }
    do {
        uint32_t irq = __risc_v_disable_irq();
        uint16_t tail = s_rx_tail;
        size_t count;
        size_t i;

        uart_rx_drain(s_dfu_uart->reg);
        if (s_rx_error) {
            s_rx_tail = s_rx_head;
            s_rx_error = false;
            __risc_v_enable_irq(irq);
            return CHBOOT_ERR_IO;
        }
        count = (uint16_t)(s_rx_head - tail);
        if (count > len) {
            count = len;
        }
        for (i = 0U; i < count; ++i) {
            buf[i] = s_rx[tail++ & UART_RX_MASK];
        }
        s_rx_tail = tail;
        __risc_v_enable_irq(irq);
        if (count != 0U) {
            return (int)count;
        }
    } while (chboot_port_get_tick_ms() - start < timeout_ms);

    return 0;
}

const chboot_link_ops_t g_chboot_link_uart = {
    .name = "uart",
    .max_mtu = UART_RX_CAPACITY,
    .channel = CHBOOT_CHANNEL_UART,
    .init = link_init,
    .deinit = link_deinit,
    .send = link_send,
    .recv = link_recv
};
#endif
