#ifndef CHBOOT_USER_TEMPLATE_CUSTOM_H
#define CHBOOT_USER_TEMPLATE_CUSTOM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "chboot_transport.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int (*enable)(void *ctx);
    void (*disable)(void *ctx);
    void (*set_tx)(void *ctx, bool active);
    int (*write)(void *ctx, const uint8_t *data, size_t len, uint32_t timeout_ms);
    int (*read)(void *ctx, uint8_t *data, size_t len, uint32_t timeout_ms);
    int (*wait_tx_idle)(void *ctx, uint32_t timeout_ms);
    void *ctx;
} chboot_user_rs485_bus_t;

chboot_err_t chboot_user_rs485_link(chboot_link_ops_t *link, chboot_user_rs485_bus_t *bus,
                                   uint16_t max_mtu);

extern const chboot_proto_ops_t g_chboot_user_framed_proto;

#ifdef __cplusplus
}
#endif

#endif
