#ifndef CHBOOT_APP_H
#define CHBOOT_APP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "chboot_error.h"
#include "chboot_image.h"

#ifdef __cplusplus
extern "C" {
#endif

chboot_err_t chboot_app_confirm(void);
bool chboot_app_is_confirmed(void);
chboot_err_t chboot_app_set_pending(bool permanent);

/* A nonzero erase clears the pending trailer before erasing image sectors. */
chboot_err_t chboot_app_erase_slot1(uint32_t len);
chboot_err_t chboot_app_write_slot1(uint32_t offset, const void *data, size_t len);

void chboot_app_reboot_to_dfu(uint8_t preferred_channel);
chboot_err_t chboot_app_get_running_version(chboot_img_version_t *out_ver);

#ifdef __cplusplus
}
#endif

#endif
