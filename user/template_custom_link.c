#include "chboot_port.h"
#include "template_custom.h"

static int rs485_init(void *ctx)
{
    chboot_user_rs485_bus_t *bus = ctx;
    int ret = bus->enable(bus->ctx);

    if (ret == CHBOOT_OK) {
        bus->set_tx(bus->ctx, false);
    }
    return ret;
}

static void rs485_deinit(void *ctx)
{
    chboot_user_rs485_bus_t *bus = ctx;

    bus->set_tx(bus->ctx, false);
    bus->disable(bus->ctx);
}

static int rs485_send(void *ctx, const uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    chboot_user_rs485_bus_t *bus = ctx;
    uint32_t start;
    uint32_t elapsed;
    int sent;
    int drained;

    if (len == 0U) {
        return 0;
    }
    if (buf == NULL) {
        return CHBOOT_ERR_PARAM;
    }
    start = chboot_port_get_tick_ms();
    bus->set_tx(bus->ctx, true);
    sent = bus->write(bus->ctx, buf, len, timeout_ms);
    elapsed = chboot_port_get_tick_ms() - start;
    /* The final stop bit must leave the shift register before releasing DE. */
    drained = bus->wait_tx_idle(bus->ctx, elapsed < timeout_ms ? timeout_ms - elapsed : 0U);
    bus->set_tx(bus->ctx, false);
    return sent < 0 || drained == CHBOOT_OK ? sent : drained;
}

static int rs485_recv(void *ctx, uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    chboot_user_rs485_bus_t *bus = ctx;

    return bus->read(bus->ctx, buf, len, timeout_ms);
}

chboot_err_t chboot_user_rs485_link(chboot_link_ops_t *link, chboot_user_rs485_bus_t *bus,
                                   uint16_t max_mtu)
{
    if (link == NULL || bus == NULL || max_mtu == 0U || bus->enable == NULL ||
        bus->disable == NULL || bus->set_tx == NULL || bus->write == NULL ||
        bus->read == NULL || bus->wait_tx_idle == NULL) {
        return CHBOOT_ERR_PARAM;
    }
    *link = (chboot_link_ops_t){
        .name = "rs485",
        .max_mtu = max_mtu,
        .channel = CHBOOT_CHANNEL_CUSTOM,
        .init = rs485_init,
        .deinit = rs485_deinit,
        .send = rs485_send,
        .recv = rs485_recv,
        .ctx = bus,
    };
    return CHBOOT_OK;
}
