#ifndef CHBOOT_TYPES_H
#define CHBOOT_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__has_include)
#if __has_include("chboot_config.h")
#include "chboot_config.h"
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define CHBOOT_MODE_SINGLE    0
#define CHBOOT_MODE_OVERWRITE 1
#define CHBOOT_MODE_SWAP      2

#define CHBOOT_MEDIUM_INTERNAL 0
#define CHBOOT_MEDIUM_EXT_SPI  1

#define CHBOOT_VERIFY_NONE       0
#define CHBOOT_VERIFY_CRC32      1
#define CHBOOT_VERIFY_SHA256     2
#define CHBOOT_VERIFY_ECDSA_P256 3

#define CHBOOT_ENC_NONE       0
#define CHBOOT_ENC_AES128_PSK 1
#define CHBOOT_ENC_ECIES_P256 2

#define CHBOOT_EXT_SWAP_ENCRYPT (CHBOOT_UPGRADE_MODE == CHBOOT_MODE_SWAP && \
                                 CHBOOT_SLOT1_MEDIUM == CHBOOT_MEDIUM_EXT_SPI && \
                                 CHBOOT_ENCRYPT_MODE != CHBOOT_ENC_NONE)

#define CHBOOT_COMP_NONE 0
#define CHBOOT_COMP_LZ4  1
#define CHBOOT_COMP_LZMA 2

#define CHBOOT_CHANNEL_ANY    0
#define CHBOOT_CHANNEL_UART   1
#define CHBOOT_CHANNEL_USB    2
#define CHBOOT_CHANNEL_BLE    3
#define CHBOOT_CHANNEL_CUSTOM 4

typedef enum {
    CHBOOT_DFU_IDLE = 0,
    CHBOOT_DFU_WAITING,
    CHBOOT_DFU_CONNECTED,
    CHBOOT_DFU_RECEIVING,
    CHBOOT_DFU_UPGRADING,
    CHBOOT_DFU_SUCCESS,
    CHBOOT_DFU_ERROR
} chboot_dfu_state_t;

typedef enum {
    CHBOOT_STAGE_DOWNLOAD = 0,
    CHBOOT_STAGE_VERIFY = 1,
    CHBOOT_STAGE_SWAP = 2,
    CHBOOT_STAGE_ROLLBACK = 3
} chboot_stage_t;

void chboot_log_printf(int level, const char *fmt, ...);

#ifndef CHBOOT_LOG_LEVEL
#define CHBOOT_LOG_LEVEL 0
#endif

#if CHBOOT_LOG_LEVEL >= 1
#define CHBOOT_LOG_ERR(...) chboot_log_printf(1, __VA_ARGS__)
#else
#define CHBOOT_LOG_ERR(...) ((void)0)
#endif

#if CHBOOT_LOG_LEVEL >= 2
#define CHBOOT_LOG_INFO(...) chboot_log_printf(2, __VA_ARGS__)
#else
#define CHBOOT_LOG_INFO(...) ((void)0)
#endif

#if CHBOOT_LOG_LEVEL >= 3
#define CHBOOT_LOG_DBG(...) chboot_log_printf(3, __VA_ARGS__)
#else
#define CHBOOT_LOG_DBG(...) ((void)0)
#endif

#ifdef __cplusplus
}
#endif

#endif
