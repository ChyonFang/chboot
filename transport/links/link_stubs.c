#include "chboot_transport.h"

#ifdef __MINGW32__
/* COFF weak symbols need separate sections with zero offsets. */
#define LINK_DEFAULT(segment, name) __attribute__((weak, section(segment "$chboot_" #name)))
#else
#define LINK_DEFAULT(segment, name) __attribute__((weak))
#endif

static int unavailable(void *ctx)
{
    (void)ctx;
    return CHBOOT_ERR_UNSUPPORTED;
}

static int send(void *ctx, const uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    (void)buf;
    (void)len;
    (void)timeout_ms;
    return unavailable(ctx);
}

static int recv(void *ctx, uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    (void)buf;
    (void)len;
    (void)timeout_ms;
    return unavailable(ctx);
}

LINK_DEFAULT(".rdata", uart) const chboot_link_ops_t g_chboot_link_uart = {
    .name = "uart",
    .channel = CHBOOT_CHANNEL_UART,
    .init = unavailable,
    .send = send,
    .recv = recv
};

LINK_DEFAULT(".rdata", usb) const chboot_link_ops_t g_chboot_link_usb_hid = {
    .name = "usb_hid",
    .channel = CHBOOT_CHANNEL_USB,
    .init = unavailable,
    .send = send,
    .recv = recv
};

/* Keep the optional descriptor name in its own data section. */
static const char ble_gatt_name[] = "ble_gatt";

LINK_DEFAULT(".rdata", ble) const chboot_link_ops_t g_chboot_link_ble_gatt = {
    .name = ble_gatt_name,
    .channel = CHBOOT_CHANNEL_BLE,
    .init = unavailable,
    .send = send,
    .recv = recv
};

const chboot_link_ops_t *chboot_builtin_link(uint8_t channel)
{
    switch (channel) {
    case CHBOOT_CHANNEL_UART:
        return &g_chboot_link_uart;
    case CHBOOT_CHANNEL_USB:
        return &g_chboot_link_usb_hid;
#if CHBOOT_TRANS_BLE_ENABLE
    case CHBOOT_CHANNEL_BLE:
        return &g_chboot_link_ble_gatt;
#endif
    default:
        return NULL;
    }
}

LINK_DEFAULT(".text", usb_proto) const chboot_proto_ops_t *chboot_builtin_usb_proto(void)
{
#if CHBOOT_TRANS_USB_CLASS != 1
    return &g_chboot_proto_dfu;
#else
    return NULL;
#endif
}
