#ifndef CHBOOT_CORE_H
#define CHBOOT_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "chboot_error.h"
#include "chboot_image.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const uint8_t g_chboot_sign_pubkey[64];
extern const uint8_t g_chboot_enc_key[32];

chboot_err_t chboot_verify_slot_image(int flash_dev, uint32_t slot_offset, uint32_t slot_size,
                                     chboot_image_header_t *out_hdr);
chboot_err_t chboot_verify_container_image(int flash_dev, uint32_t slot_offset, uint32_t slot_size,
                                          chboot_image_header_t *out_hdr);
chboot_err_t chboot_run_upgrade_engine(void);
chboot_err_t chboot_main(void);

#ifdef __cplusplus
}
#endif

#endif
