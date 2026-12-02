#ifndef CHBOOT_ERROR_H
#define CHBOOT_ERROR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CHBOOT_OK = 0,
    CHBOOT_ERR_PARAM = -1,
    CHBOOT_ERR_IO = -2,
    CHBOOT_ERR_FLASH = -3,
    CHBOOT_ERR_MAGIC = -4,
    CHBOOT_ERR_MCU_MISMATCH = -5,
    CHBOOT_ERR_PRODUCT_MISMATCH = -6,
    CHBOOT_ERR_ROLLBACK = -7,
    CHBOOT_ERR_SIZE = -8,
    CHBOOT_ERR_VERIFY = -9,
    CHBOOT_ERR_SIGNATURE = -10,
    CHBOOT_ERR_DECRYPT = -11,
    CHBOOT_ERR_DECOMPRESS = -12,
    CHBOOT_ERR_STATE = -13,
    CHBOOT_ERR_TIMEOUT = -14,
    CHBOOT_ERR_NO_MEM = -15,
    CHBOOT_ERR_UNSUPPORTED = -16,
    CHBOOT_ERR_POWER_LOSS = -100
} chboot_err_t;

#ifdef __cplusplus
}
#endif

#endif
