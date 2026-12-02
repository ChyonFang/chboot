#include "chboot_config.h"
#include "chboot_hooks.h"
#include "chboot_transport.h"
#include "template_custom.h"

#if defined(CHBOOT_PLATFORM_WCH) && \
    (defined(CHBOOT_USER_STATUS_LED_PIN) || defined(CHBOOT_USER_ERROR_LED_PIN))
#include "ch58x_gpio_id.h"

#ifdef CHBOOT_USER_STATUS_LED_PIN
#define CHBOOT_USER_STATUS_LED_PIN_ID CHBOOT_USER_STATUS_LED_PIN
#else
#define CHBOOT_USER_STATUS_LED_PIN_ID UINT16_MAX
#endif
#ifdef CHBOOT_USER_ERROR_LED_PIN
#define CHBOOT_USER_ERROR_LED_PIN_ID CHBOOT_USER_ERROR_LED_PIN
#else
#define CHBOOT_USER_ERROR_LED_PIN_ID UINT16_MAX
#endif
#ifndef CHBOOT_USER_STATUS_LED_ACTIVE_LOW
#define CHBOOT_USER_STATUS_LED_ACTIVE_LOW 1
#endif

static bool status_led_on;

static bool led_set(uint16_t pin, bool on)
{
    if (!ch58x_gpio_valid(pin)) {
        return false;
    }
    ch58x_gpio_write(pin, on != (CHBOOT_USER_STATUS_LED_ACTIVE_LOW != 0));
    return true;
}

static void led_output(uint16_t pin, bool on)
{
    if (led_set(pin, on)) {
        ch58x_gpio_mode(pin, GPIO_ModeOut_PP_5mA);
    }
}

static void status_led_set(bool on)
{
    status_led_on = on;
    led_set(CHBOOT_USER_STATUS_LED_PIN_ID, on);
}

void chboot_user_early_init(void)
{
    status_led_on = false;
    led_output(CHBOOT_USER_STATUS_LED_PIN_ID, false);
    led_output(CHBOOT_USER_ERROR_LED_PIN_ID, false);
}

void chboot_user_on_dfu_state(chboot_dfu_state_t state)
{
    switch (state) {
    case CHBOOT_DFU_WAITING:
    case CHBOOT_DFU_CONNECTED:
    case CHBOOT_DFU_RECEIVING:
    case CHBOOT_DFU_UPGRADING:
        status_led_set(true);
        led_set(CHBOOT_USER_ERROR_LED_PIN_ID, false);
        break;
    case CHBOOT_DFU_SUCCESS:
        status_led_set(false);
        break;
    default:
        break;
    }
}

void chboot_user_on_progress(chboot_stage_t stage, uint8_t pct)
{
    (void)stage;
    (void)pct;
    status_led_set(!status_led_on);
}

void chboot_user_on_error(chboot_err_t err)
{
    (void)err;
    led_output(CHBOOT_USER_ERROR_LED_PIN_ID, true);
}

void chboot_user_before_jump(uint32_t app_addr)
{
    (void)app_addr;
    status_led_set(false);
    led_set(CHBOOT_USER_ERROR_LED_PIN_ID, false);
}
#endif

void chboot_user_register_channels(void)
{
#if defined(CHBOOT_USER_FRAMED_UART) && CHBOOT_USER_FRAMED_UART
    chboot_err_t err = chboot_channel_bind(&g_chboot_link_uart, &g_chboot_user_framed_proto);

    if (err != CHBOOT_OK) {
        chboot_user_on_error(err);
    }
#endif
}
