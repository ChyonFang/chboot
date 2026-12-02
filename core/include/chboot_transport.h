#ifndef CHBOOT_TRANSPORT_H
#define CHBOOT_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "chboot_error.h"
#include "chboot_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct chboot_link_ops {
    const char *name;
    uint16_t max_mtu;
    uint8_t channel;
    int (*init)(void *ctx);
    void (*deinit)(void *ctx);
    int (*send)(void *ctx, const uint8_t *buf, size_t len, uint32_t timeout_ms);
    int (*recv)(void *ctx, uint8_t *buf, size_t max_len, uint32_t timeout_ms);
    void *ctx;
} chboot_link_ops_t;

typedef struct chboot_proto_ops {
    const char *name;
    int (*init)(const chboot_link_ops_t *link, void *proto_ctx);
    int (*poll)(const chboot_link_ops_t *link, void *proto_ctx);
    void (*reset)(void *proto_ctx);
    void *proto_ctx;
} chboot_proto_ops_t;

chboot_err_t chboot_channel_bind(const chboot_link_ops_t *link, const chboot_proto_ops_t *proto);
chboot_err_t chboot_dfu_run(uint32_t idle_timeout_ms);
void chboot_dfu_reset_channels(void);

extern const chboot_proto_ops_t g_chboot_proto_dfu;
extern const chboot_proto_ops_t g_chboot_proto_ymodem;
extern const chboot_link_ops_t g_chboot_link_uart;
extern const chboot_link_ops_t g_chboot_link_usb_hid;
extern const chboot_link_ops_t g_chboot_link_ble_gatt;

#ifdef __cplusplus
}
#endif

#endif
