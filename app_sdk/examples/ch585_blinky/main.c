#include <stdio.h>
#include <string.h>

#include "CH58x_common.h"
#include "chboot_app.h"
#include "chboot_config.h"
#include "chboot_port.h"
#include "chboot_types.h"
#include "usb_cdc.h"

#ifdef CHBOOT_APP_CONSOLE_EXTENSION
#include "console_extension.h"
#pragma weak chboot_example_console_cmd
#pragma weak chboot_example_console_help
#pragma weak chboot_example_info_extra
#endif

#ifndef CHBOOT_APP_BUILD_TAG
#define CHBOOT_APP_BUILD_TAG "blinky"
#endif
#ifndef CHBOOT_APP_AUTO_CONFIRM
#define CHBOOT_APP_AUTO_CONFIRM 1
#endif

#define BLINK_MS 500U
#define DEBOUNCE_MS 20U
#define TX_FLUSH_MS 30U
#define USB_DETACH_MS 50U
#define RX_BUFFER_SIZE 1024U
#define TX_BUFFER_SIZE 1024U
#define CLI_REPLY_SIZE 320U
#define CLI_LINE_SIZE 64U
#define RX_EMPTY (-1)
#define RX_ERROR (-2)

typedef struct {
    uint8_t data[TX_BUFFER_SIZE];
    size_t head;
    size_t count;
} tx_queue_t;

typedef struct {
    char text[CLI_LINE_SIZE];
    size_t len;
    const char *error;
} cli_line_t;

typedef struct {
    bool blink;
    uint32_t last_toggle;
} led_state_t;

static uint8_t uart_rx[RX_BUFFER_SIZE];
static volatile uint16_t uart_rx_head;
static volatile uint16_t uart_rx_tail;
static volatile bool uart_rx_error;
static tx_queue_t uart_tx;
static tx_queue_t cdc_tx;
static cli_line_t uart_line;
static cli_line_t cdc_line;
static bool cdc_open;

static const uint32_t led_pins[] = {GPIO_Pin_0, GPIO_Pin_1};
static led_state_t leds[] = {{.blink = true}, {.blink = false}};
static uint8_t reset_status;
static char version_text[32] = "unknown";
static char sec_cnt_text[11] = "unknown";
static char boot_message[160];

__HIGH_CODE __INTERRUPT void UART1_IRQHandler(void)
{
    for (;;) {
        uint8_t status = R8_UART1_LSR;
        uint8_t byte;
        uint16_t next;

        if ((status & (RB_LSR_OVER_ERR | RB_LSR_PAR_ERR | RB_LSR_FRAME_ERR |
                       RB_LSR_BREAK_ERR | RB_LSR_ERR_RX_FIFO)) != 0U) {
            uart_rx_error = true;
        }
        if (R8_UART1_RFC == 0U) {
            break;
        }
        byte = R8_UART1_RBR;
        next = (uart_rx_head + 1U) & (RX_BUFFER_SIZE - 1U);
        if (next == uart_rx_tail) {
            uart_rx_error = true;
        }
        if (!uart_rx_error) {
            uart_rx[uart_rx_head] = byte;
            __asm__ volatile("" ::: "memory");
            uart_rx_head = next;
        }
    }
}

static void uart1_init(void)
{
    PWR_PeriphClkCfg(ENABLE, BIT_SLP_CLK_UART1);
    UART1_Reset();
    GPIOPinRemap(DISABLE, RB_PIN_UART1);
    GPIOA_SetBits(GPIO_Pin_9);
    GPIOA_ModeCfg(GPIO_Pin_9, GPIO_ModeOut_PP_5mA);
    GPIOA_ModeCfg(GPIO_Pin_8, GPIO_ModeIN_PU);
    UART1_DefInit();
    UART1_ByteTrigCfg(UART_1BYTE_TRIG);
    UART1_INTCfg(ENABLE, RB_IER_RECV_RDY | RB_IER_LINE_STAT);
    PFIC_ClearPendingIRQ(UART1_IRQn);
    PFIC_EnableIRQ(UART1_IRQn);
}

static int uart1_read(void)
{
    uint16_t tail = uart_rx_tail;
    uint8_t byte;

    if (uart_rx_error) {
        uint32_t irq = __risc_v_disable_irq();

        uart_rx_tail = uart_rx_head;
        uart_rx_error = false;
        __risc_v_enable_irq(irq);
        return RX_ERROR;
    }
    if (tail == uart_rx_head) {
        return RX_EMPTY;
    }
    byte = uart_rx[tail];
    __asm__ volatile("" ::: "memory");
    uart_rx_tail = (tail + 1U) & (RX_BUFFER_SIZE - 1U);
    return byte;
}

static void tx_consume(tx_queue_t *queue, size_t count)
{
    queue->head = (queue->head + count) & (TX_BUFFER_SIZE - 1U);
    queue->count -= count;
}

static void tx_append(tx_queue_t *queue, const char *s)
{
    size_t len = strlen(s);
    size_t tail = (queue->head + queue->count) & (TX_BUFFER_SIZE - 1U);
    size_t first = TX_BUFFER_SIZE - tail;

    if (len > TX_BUFFER_SIZE - queue->count) {
        return;
    }
    if (first > len) {
        first = len;
    }
    memcpy(queue->data + tail, s, first);
    memcpy(queue->data, s + first, len - first);
    queue->count += len;
}

static void console_write(const char *s)
{
    tx_append(&uart_tx, s);
    if (cdc_open) {
        tx_append(&cdc_tx, s);
    }
}

static void console_poll(void)
{
    bool open;
    size_t count;

    usb_cdc_poll();
    open = usb_cdc_active();
    if (open != cdc_open) {
        cdc_open = open;
        cdc_line.len = 0U;
        cdc_line.error = NULL;
        cdc_tx.head = 0U;
        cdc_tx.count = 0U;
        if (open) {
            tx_append(&cdc_tx, boot_message);
        }
    }
    while (uart_tx.count != 0U && R8_UART1_TFC < UART_FIFO_SIZE) {
        R8_UART1_THR = uart_tx.data[uart_tx.head];
        tx_consume(&uart_tx, 1U);
    }
    count = TX_BUFFER_SIZE - cdc_tx.head;
    if (count > cdc_tx.count) {
        count = cdc_tx.count;
    }
    tx_consume(&cdc_tx, usb_cdc_write(cdc_tx.data + cdc_tx.head, count));
}

#if CHBOOT_APP_AUTO_CONFIRM
static void console_wait(uint32_t ms)
{
    uint32_t start = chboot_port_get_tick_ms();

    do {
        chboot_port_wdg_feed();
        console_poll();
    } while (chboot_port_get_tick_ms() - start < ms);
}
#endif

static void console_flush(void)
{
    uint32_t start = chboot_port_get_tick_ms();

    do {
        chboot_port_wdg_feed();
        console_poll();
        if (uart_tx.count == 0U && (R8_UART1_LSR & RB_LSR_TX_ALL_EMP) != 0U &&
            (!cdc_open || (cdc_tx.count == 0U && usb_cdc_tx_idle()))) {
            break;
        }
    } while (chboot_port_get_tick_ms() - start < TX_FLUSH_MS);
}

static void reset_prepare(uint32_t detach_ms)
{
    uint32_t start;

    console_flush();
    usb_cdc_detach();
    start = chboot_port_get_tick_ms();
    while (chboot_port_get_tick_ms() - start < detach_ms) {
        chboot_port_wdg_feed();
    }
    WWDG_ResetCfg(DISABLE);
}

#ifdef CHBOOT_APP_CONSOLE_EXTENSION
static void reset_cancel(void)
{
    chboot_port_wdg_init(CHBOOT_WATCHDOG_TIMEOUT_MS);
    usb_cdc_init();
    console_poll();
}

static const chboot_example_console_t extension_console = {
    .write = console_write,
    .flush = console_flush,
    .prepare_reset = reset_prepare,
    .cancel_reset = reset_cancel,
};
#endif

static void reboot(void)
{
    reset_prepare(USB_DETACH_MS);
    chboot_port_system_reset();
}

static void reboot_dfu(uint8_t channel)
{
    console_write("OK rebooting to CHBoot DFU\r\n");
    reset_prepare(USB_DETACH_MS);
    chboot_app_reboot_to_dfu(channel);
}

static void hang(void)
{
#if CHBOOT_WATCHDOG_ENABLE
    console_write("OK waiting for watchdog\r\n");
    console_flush();
    for (;;) {
    }
#else
    console_write("ERR watchdog_disabled\r\n");
#endif
}

static void read_image_metadata(void)
{
    const chboot_flash_ops_t *flash = chboot_port_get_flash(CHBOOT_FLASH_DEV_INTERNAL);
    chboot_img_version_t version;
    uint32_t sec_cnt;

    if (chboot_app_get_running_version(&version) != CHBOOT_OK) {
        return;
    }
    snprintf(version_text, sizeof(version_text), "%u.%u.%u+%lu", (unsigned)version.major,
             (unsigned)version.minor, (unsigned)version.revision, (unsigned long)version.build_num);
    if (flash != NULL && flash->read != NULL &&
        flash->read(flash->ctx, CHBOOT_SLOT0_OFFSET + offsetof(chboot_image_header_t, sec_cnt),
                    &sec_cnt, sizeof(sec_cnt)) == CHBOOT_OK) {
        snprintf(sec_cnt_text, sizeof(sec_cnt_text), "%lu", (unsigned long)sec_cnt);
    }
}

static unsigned led_on(unsigned led)
{
    return (R32_PA_OUT & led_pins[led]) == 0U;
}

static void print_info(void)
{
    char reply[CLI_REPLY_SIZE];
    const char *extra = "";

#ifdef CHBOOT_APP_CONSOLE_EXTENSION
    if (chboot_example_info_extra != NULL) {
        const char *fields = chboot_example_info_extra();

        if (fields != NULL) {
            extra = fields;
        }
    }
#endif
    snprintf(reply, sizeof(reply),
             "version=%s build_tag=%s confirmed=%u active_slot=0 slot_addr=0x%08lx "
             "app_addr=0x%08lx reset_cause=0x%02x reset_status=0x%02x sec_cnt=%s "
             "uptime_ms=%lu led0=%u led1=%u%.64s\r\nOK\r\n",
             version_text, CHBOOT_APP_BUILD_TAG, (unsigned)chboot_app_is_confirmed(),
             (unsigned long)(CHBOOT_FLASH_BASE + CHBOOT_SLOT0_OFFSET),
             (unsigned long)CHBOOT_APP_LOAD_ADDR, (unsigned)(reset_status & RB_RESET_FLAG),
             (unsigned)reset_status, sec_cnt_text, (unsigned long)chboot_port_get_tick_ms(),
             led_on(0U), led_on(1U), extra);
    console_write(reply);
}

static void print_help(void)
{
    console_write("commands=help info confirm boot dfu led reset hang\r\n"
                  "boot=[any|usb|uart|ble] default=usb\r\n"
                  "led=<0|1> <on|off|toggle|blink>\r\n");
#ifdef CHBOOT_APP_CONSOLE_EXTENSION
    if (chboot_example_console_help != NULL) {
        chboot_example_console_help(&extension_console);
    }
#endif
    console_write("OK\r\n");
}

static void confirm(void)
{
    chboot_err_t err = chboot_app_confirm();
    char reply[40];

    if (err == CHBOOT_OK) {
        console_write("OK\r\n");
    } else {
        snprintf(reply, sizeof(reply), "ERR confirm=%d\r\n", (int)err);
        console_write(reply);
    }
}

#if CHBOOT_APP_AUTO_CONFIRM
static void confirm_on_boot(void)
{
    unsigned attempt;

    for (attempt = 1U; attempt <= 3U; ++attempt) {
        chboot_err_t err = chboot_app_confirm();
        char reply[64];

        if (err == CHBOOT_OK) {
            GPIOA_SetBits(led_pins[1]);
            return;
        }
        GPIOA_ResetBits(led_pins[1]);
        snprintf(reply, sizeof(reply), "ERR auto_confirm=%d attempt=%u\r\n", (int)err, attempt);
        console_write(reply);
        console_wait(10U);
    }
    reboot();
}
#endif

static void led_command(const char *index, const char *mode)
{
    unsigned led;
    uint32_t pin;
    char reply[48];

    if ((strcmp(index, "0") != 0 && strcmp(index, "1") != 0) ||
        (strcmp(mode, "on") != 0 && strcmp(mode, "off") != 0 &&
         strcmp(mode, "toggle") != 0 && strcmp(mode, "blink") != 0)) {
        console_write("ERR usage=led <0|1> <on|off|toggle|blink>\r\n");
        return;
    }
    led = (unsigned)(index[0] - '0');
    pin = led_pins[led];
    leds[led].blink = strcmp(mode, "blink") == 0;
    if (strcmp(mode, "on") == 0) {
        GPIOA_ResetBits(pin);
    } else if (strcmp(mode, "off") == 0) {
        GPIOA_SetBits(pin);
    } else if (strcmp(mode, "toggle") == 0) {
        GPIOA_InverseBits(pin);
    } else {
        leds[led].last_toggle = chboot_port_get_tick_ms();
    }
    snprintf(reply, sizeof(reply), "OK led%u=%u blink=%u\r\n",
             led, led_on(led), (unsigned)leds[led].blink);
    console_write(reply);
}

static unsigned split_args(char *line, char *args[3])
{
    unsigned count = 0U;

    while (*line != '\0') {
        if (*line == ' ' || *line == '\t') {
            *line++ = '\0';
            continue;
        }
        if (count == 3U) {
            console_write("ERR arguments\r\n");
            return 0U;
        }
        args[count++] = line;
        while (*line != '\0' && *line != ' ' && *line != '\t') {
            ++line;
        }
    }
    return count;
}

static void boot_command(char *const args[3], unsigned count)
{
    static const char *const channels[] = {
        [CHBOOT_CHANNEL_ANY] = "any",
        [CHBOOT_CHANNEL_UART] = "uart",
        [CHBOOT_CHANNEL_USB] = "usb",
        [CHBOOT_CHANNEL_BLE] = "ble"
    };
    uint8_t channel;

    if (count == 1U) {
        reboot_dfu(CHBOOT_CHANNEL_USB);
        return;
    }
    if (count == 2U) {
        for (channel = 0U; channel < sizeof(channels) / sizeof(channels[0]); ++channel) {
            if (strcmp(args[1], channels[channel]) == 0) {
                reboot_dfu(channel);
                return;
            }
        }
    }
    console_write("ERR usage=boot [any|usb|uart|ble]\r\n");
}

static void execute(char *line)
{
    char *args[3];
    unsigned count = split_args(line, args);
    const char *cmd;

    if (count == 0U) {
        return;
    }
    cmd = args[0];
    if (strcmp(cmd, "led") == 0 && count == 3U) {
        led_command(args[1], args[2]);
        return;
    }
    if (strcmp(cmd, "boot") == 0 || strcmp(cmd, "dfu") == 0) {
        boot_command(args, count);
        return;
    }
#ifdef CHBOOT_APP_CONSOLE_EXTENSION
    if (chboot_example_console_cmd != NULL &&
        chboot_example_console_cmd(&extension_console, count, args)) {
        return;
    }
#endif
    if (count != 1U) {
        console_write("ERR arguments\r\n");
    } else if (strcmp(cmd, "help") == 0) {
        print_help();
    } else if (strcmp(cmd, "info") == 0) {
        print_info();
    } else if (strcmp(cmd, "confirm") == 0) {
        confirm();
    } else if (strcmp(cmd, "reset") == 0) {
        console_write("OK rebooting\r\n");
        reboot();
    } else if (strcmp(cmd, "hang") == 0) {
        hang();
    } else {
        console_write("ERR command\r\n");
    }
}

static void console_receive(cli_line_t *line, int (*read_byte)(void))
{
    unsigned i;

    for (i = 0U; i < CLI_LINE_SIZE; ++i) {
        int byte;

        if (uart_tx.count > TX_BUFFER_SIZE - CLI_REPLY_SIZE ||
            (line == &cdc_line && cdc_tx.count > TX_BUFFER_SIZE - CLI_REPLY_SIZE)) {
            break;
        }
        byte = read_byte();
        if (byte == RX_EMPTY) {
            break;
        }
        if (byte == RX_ERROR) {
            line->error = "ERR uart_rx_overrun\r\n";
        } else if (byte == '\r' || byte == '\n') {
            if (line->error != NULL) {
                console_write(line->error);
            } else if (line->len != 0U) {
                line->text[line->len] = '\0';
                execute(line->text);
            }
            line->len = 0U;
            line->error = NULL;
        } else if (line->error == NULL) {
            if (line->len == sizeof(line->text) - 1U ||
                (byte != '\t' && (byte < ' ' || byte > '~'))) {
                line->error = "ERR line\r\n";
            } else {
                line->text[line->len++] = (char)byte;
            }
        }
    }
}

static void led_poll(uint32_t now)
{
    unsigned i;

    for (i = 0U; i < sizeof(leds) / sizeof(leds[0]); ++i) {
        if (leds[i].blink && now - leds[i].last_toggle >= BLINK_MS) {
            GPIOA_InverseBits(led_pins[i]);
            leds[i].last_toggle = now;
        }
    }
}

static void trigger_poll(uint32_t now)
{
#if CHBOOT_DFU_GPIO_ENABLE
    static uint32_t pressed_at;
    static bool pressed;

    if (chboot_port_gpio_read_trigger() != (CHBOOT_DFU_GPIO_ACTIVE_LOW == 0)) {
        pressed = false;
    } else if (!pressed) {
        pressed = true;
        pressed_at = now;
    } else if (now - pressed_at >= DEBOUNCE_MS) {
        reboot_dfu(CHBOOT_CHANNEL_ANY);
    }
#else
    (void)now;
#endif
}

int main(void)
{
    reset_status = R8_RESET_STATUS;
    if (chboot_port_init() != CHBOOT_OK) {
        chboot_port_system_reset();
    }
    chboot_port_wdg_init(CHBOOT_WATCHDOG_TIMEOUT_MS);
    chboot_port_wdg_feed();
    uart1_init();
    GPIOA_SetBits(led_pins[0] | led_pins[1]);
    GPIOA_ModeCfg(led_pins[0] | led_pins[1], GPIO_ModeOut_PP_5mA);
    usb_cdc_init();
    read_image_metadata();
#if CHBOOT_APP_AUTO_CONFIRM
    confirm_on_boot();
#endif
    snprintf(boot_message, sizeof(boot_message),
             "boot version=%s build_tag=%s confirmed=%u reset_cause=0x%02x\r\n",
             version_text, CHBOOT_APP_BUILD_TAG, (unsigned)chboot_app_is_confirmed(),
             (unsigned)(reset_status & RB_RESET_FLAG));
    console_write(boot_message);

    for (;;) {
        uint32_t now = chboot_port_get_tick_ms();

        chboot_port_wdg_feed();
        console_poll();
        console_receive(&uart_line, uart1_read);
        console_receive(&cdc_line, usb_cdc_read);
        led_poll(now);
        trigger_poll(now);
    }
}
