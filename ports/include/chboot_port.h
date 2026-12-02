#ifndef CHBOOT_PORT_H
#define CHBOOT_PORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "chboot_config.h"
#include "chboot_error.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CHBOOT_FLASH_DEV_INTERNAL 0
#define CHBOOT_FLASH_DEV_EXT_SPI  1
#define CHBOOT_FLASH_DEV_CUSTOM0  2

typedef struct chboot_flash_ops {
    uint32_t size;
    uint32_t sector_size;
    uint32_t write_align;
    uint8_t erased_val;
    chboot_err_t (*read)(void *ctx, uint32_t offset, void *buf, size_t len);
    chboot_err_t (*write)(void *ctx, uint32_t offset, const void *buf, size_t len);
    chboot_err_t (*erase)(void *ctx, uint32_t offset, size_t len);
    chboot_err_t (*write_protect)(void *ctx, uint32_t offset, size_t len, bool enable);
    void *ctx;
    /* Native little-endian erase pattern, or zero for repeated erased_val. */
    uint32_t erased_word;
} chboot_flash_ops_t;

static inline uint32_t chboot_flash_erased_word(const chboot_flash_ops_t *flash)
{
    return flash->erased_word != 0U ? flash->erased_word :
           UINT32_C(0x01010101) * flash->erased_val;
}

/* Check a program transition in a word-aligned range. */
static inline bool chboot_flash_can_program(const chboot_flash_ops_t *flash,
                                           const uint8_t *current, const uint8_t *target, size_t len)
{
    const uint32_t erased_word = chboot_flash_erased_word(flash);

    for (size_t i = 0U; i < len; ++i) {
        const uint8_t erased = (uint8_t)(erased_word >> (8U * (i & 3U)));

        if (((current[i] ^ erased) & (current[i] ^ target[i])) != 0U) {
            return false;
        }
    }
    return true;
}

const chboot_flash_ops_t *chboot_port_get_flash(int dev);
chboot_err_t chboot_register_flash_dev(int dev, const chboot_flash_ops_t *ops);
chboot_err_t chboot_port_init(void);
chboot_err_t chboot_port_get_device_uid(uint8_t uid[8]);
void chboot_port_deinit_before_jump(void);
uint32_t chboot_port_get_tick_ms(void);
void chboot_port_delay_ms(uint32_t ms);
void chboot_port_system_reset(void);
void chboot_port_jump_to_app(uint32_t app_addr);
void chboot_port_wdg_init(uint32_t timeout_ms);
void chboot_port_wdg_feed(void);
#if CHBOOT_TRANS_BLE_ENABLE
/* Foreground work between interruptible operations. */
void chboot_port_service(void);
#else
#define chboot_port_service chboot_port_wdg_feed
#endif
bool chboot_port_gpio_read_trigger(void);
void chboot_port_log_write(const char *buf, size_t len);
int chboot_port_hw_aes128_ecb(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
bool chboot_port_read_dfu_request(uint8_t *preferred_channel);
void chboot_port_write_dfu_request(uint8_t preferred_channel);
void chboot_port_clear_dfu_request(void);

#ifdef __cplusplus
}
#endif

#endif
