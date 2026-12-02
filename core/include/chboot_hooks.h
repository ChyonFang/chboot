#ifndef CHBOOT_HOOKS_H
#define CHBOOT_HOOKS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "chboot_error.h"
#include "chboot_image.h"
#include "chboot_types.h"

#ifdef __cplusplus
extern "C" {
#endif

void chboot_user_early_init(void);
bool chboot_user_should_enter_dfu(void);
void chboot_user_on_dfu_state(chboot_dfu_state_t state);
void chboot_user_on_progress(chboot_stage_t stage, uint8_t pct);
chboot_err_t chboot_user_verify_hook(const chboot_image_header_t *hdr);
void chboot_user_on_error(chboot_err_t err);
void chboot_user_before_jump(uint32_t app_addr);
void chboot_user_register_channels(void);

#ifdef __cplusplus
}
#endif

#endif
