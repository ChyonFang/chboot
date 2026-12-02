#include <stdarg.h>
#include <stdio.h>

#include "chboot_config.h"
#include "chboot_core.h"
#include "chboot_dfu_sink.h"
#include "chboot_hooks.h"
#include "chboot_port.h"
#include "chboot_transport.h"

chboot_err_t chboot_prepare_upgrade(chboot_image_header_t *out_hdr);
chboot_err_t chboot_arm_trial_boot(void);
chboot_err_t chboot_dfu_run_preferred(uint32_t idle_timeout_ms, uint8_t preferred);

__attribute__((weak)) void chboot_user_early_init(void)
{
}

__attribute__((weak)) bool chboot_user_should_enter_dfu(void)
{
    return false;
}

__attribute__((weak)) void chboot_user_on_dfu_state(chboot_dfu_state_t state)
{
    (void)state;
}

__attribute__((weak)) void chboot_user_on_progress(chboot_stage_t stage, uint8_t pct)
{
    (void)stage;
    (void)pct;
}

__attribute__((weak)) chboot_err_t chboot_user_verify_hook(const chboot_image_header_t *hdr)
{
    (void)hdr;
    return CHBOOT_OK;
}

__attribute__((weak)) void chboot_user_on_error(chboot_err_t err)
{
    (void)err;
}

__attribute__((weak)) void chboot_user_before_jump(uint32_t app_addr)
{
    (void)app_addr;
}

__attribute__((weak)) void chboot_user_register_channels(void)
{
}

/* Keep weak references with their defaults for PE/COFF linkers. */
void chboot_notify_dfu_state(chboot_dfu_state_t state)
{
    chboot_user_on_dfu_state(state);
}

void chboot_notify_progress(chboot_stage_t stage, uint8_t pct)
{
    chboot_user_on_progress(stage, pct);
}

chboot_err_t chboot_check_board_image(const chboot_image_header_t *hdr)
{
    return chboot_user_verify_hook(hdr);
}

void chboot_notify_error(chboot_err_t err)
{
    chboot_user_on_error(err);
}

void chboot_register_board_channels(void)
{
    chboot_user_register_channels();
}

void chboot_log_printf(int level, const char *fmt, ...)
{
    char buf[256];
    va_list args;
    int len;

    if (level <= 0 || (unsigned)level > CHBOOT_LOG_LEVEL || fmt == NULL) {
        return;
    }
    va_start(args, fmt);
    len = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (len > 0) {
        chboot_port_log_write(buf, (size_t)len < sizeof(buf) ? (size_t)len : sizeof(buf) - 1U);
    }
}

static bool gpio_triggered(void)
{
#if CHBOOT_DFU_GPIO_ENABLE
    const bool active = CHBOOT_DFU_GPIO_ACTIVE_LOW == 0;
    const uint32_t start = chboot_port_get_tick_ms();
    const uint32_t hold_ms = CHBOOT_DFU_GPIO_HOLD_MS;

    while (chboot_port_gpio_read_trigger() == active) {
        if (chboot_port_get_tick_ms() - start >= hold_ms) {
            return true;
        }
        chboot_port_wdg_feed();
        chboot_port_delay_ms(1U);
    }
#endif
    return false;
}

static chboot_err_t protect_boot(void)
{
#if CHBOOT_BOOT_WRITE_PROTECT
    const chboot_flash_ops_t *flash = chboot_port_get_flash(CHBOOT_FLASH_DEV_INTERNAL);

    if (flash == NULL || flash->write_protect == NULL) {
        return CHBOOT_ERR_UNSUPPORTED;
    }
    return flash->write_protect(flash->ctx, CHBOOT_BOOT_OFFSET, CHBOOT_BOOT_SIZE, true);
#else
    return CHBOOT_OK;
#endif
}

chboot_err_t chboot_main(void)
{
    chboot_image_header_t hdr;
    uint8_t preferred = CHBOOT_CHANNEL_ANY;
    bool forced;
    bool recovery;
    chboot_err_t err = chboot_port_init();

    if (err != CHBOOT_OK) {
        chboot_user_on_error(err);
        return err;
    }
    chboot_dfu_reset_channels();
    chboot_dfu_abort();
    chboot_user_early_init();
#if CHBOOT_WATCHDOG_ENABLE
    chboot_port_wdg_init(CHBOOT_WATCHDOG_TIMEOUT_MS);
#endif

    forced = chboot_port_read_dfu_request(&preferred);
    if (forced) {
        chboot_port_clear_dfu_request();
    }
    forced = forced || gpio_triggered() || chboot_user_should_enter_dfu();
    if (!forced) {
        err = chboot_prepare_upgrade(&hdr);
    }
    recovery = CHBOOT_DFU_AUTO_ENTER_ON_INVALID_APP && err != CHBOOT_OK;
    if (forced || recovery || CHBOOT_DFU_WAIT_WINDOW_MS != 0U) {
        (void)chboot_dfu_run_preferred(recovery ? 0U : CHBOOT_DFU_WAIT_WINDOW_MS, preferred);
        err = chboot_prepare_upgrade(&hdr);
    }
    if (err == CHBOOT_OK) {
        err = protect_boot();
    }
    if (err == CHBOOT_OK) {
        err = chboot_arm_trial_boot();
    }
    if (err != CHBOOT_OK) {
        chboot_user_on_error(err);
        return err;
    }

    chboot_port_wdg_feed();
    chboot_user_before_jump(hdr.load_addr);
    chboot_port_deinit_before_jump();
    chboot_port_jump_to_app(hdr.load_addr);
    return CHBOOT_OK;
}
