#include "chboot_dfu_sink.h"
#include "template_custom.h"

#define FRAME_HEADER_SIZE 3U
#define FRAME_MAX_PAYLOAD 256U
#define FRAME_REPLY_MS    250U

enum {
    FRAME_BEGIN = 1U,
    FRAME_DATA = 2U,
    FRAME_FINISH = 3U,
    FRAME_ABORT = 4U,
};

typedef struct {
    const chboot_link_ops_t *link;
    uint8_t bytes[FRAME_HEADER_SIZE + FRAME_MAX_PAYLOAD];
    size_t used;
    bool active;
} frame_rx_t;

static frame_rx_t frame_rx;

static void framed_abort(frame_rx_t *rx)
{
    if (rx->active) {
        chboot_dfu_abort();
    }
    rx->active = false;
    rx->used = 0U;
}

static void framed_reset(void *ctx)
{
    frame_rx_t *rx = ctx;

    framed_abort(rx);
    rx->link = NULL;
}

static int framed_init(const chboot_link_ops_t *link, void *ctx)
{
    frame_rx_t *rx = ctx;

    if (link == NULL || link->send == NULL || link->recv == NULL ||
        link->max_mtu < 2U || rx == NULL) {
        return CHBOOT_ERR_PARAM;
    }
    if (rx->link != NULL && rx->link != link) {
        return CHBOOT_ERR_STATE;
    }
    framed_abort(rx);
    rx->link = link;
    return CHBOOT_OK;
}

static uint32_t get_le32(const uint8_t *data)
{
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static chboot_err_t framed_command(frame_rx_t *rx, uint8_t command, size_t size)
{
    const uint8_t *data = rx->bytes + FRAME_HEADER_SIZE;
    chboot_err_t err;

    switch (command) {
    case FRAME_BEGIN:
        if (size != 4U || get_le32(data) == 0U) {
            return CHBOOT_ERR_PARAM;
        }
        if (rx->active) {
            return CHBOOT_ERR_STATE;
        }
        err = chboot_dfu_begin(get_le32(data));
        rx->active = (err == CHBOOT_OK);
        return err;
    case FRAME_DATA:
        if (size == 0U) {
            return CHBOOT_ERR_SIZE;
        }
        if (!rx->active) {
            return CHBOOT_ERR_STATE;
        }
        return chboot_dfu_write(data, size);
    case FRAME_FINISH:
        if (size != 0U || !rx->active) {
            return CHBOOT_ERR_STATE;
        }
        err = chboot_dfu_finish();
        if (err == CHBOOT_OK) {
            rx->active = false;
        }
        return err;
    case FRAME_ABORT:
        if (size != 0U) {
            return CHBOOT_ERR_SIZE;
        }
        framed_abort(rx);
        return CHBOOT_OK;
    default:
        return CHBOOT_ERR_UNSUPPORTED;
    }
}

static int framed_reply(const chboot_link_ops_t *link, uint8_t command, chboot_err_t err)
{
    const uint8_t reply[] = {(uint8_t)(command | 0x80U), (uint8_t)(int8_t)err};
    int sent = link->send(link->ctx, reply, sizeof(reply), FRAME_REPLY_MS);

    if (sent < 0) {
        return sent;
    }
    return (size_t)sent == sizeof(reply) ? CHBOOT_OK : CHBOOT_ERR_IO;
}

static int framed_poll(const chboot_link_ops_t *link, void *ctx)
{
    frame_rx_t *rx = ctx;
    size_t size = 0U;
    size_t goal = FRAME_HEADER_SIZE;
    size_t want;
    uint8_t command;
    chboot_err_t err;
    int received;
    int sent;

    if (rx->link != link) {
        return CHBOOT_ERR_STATE;
    }
    if (rx->used >= FRAME_HEADER_SIZE) {
        size = rx->bytes[1] | ((size_t)rx->bytes[2] << 8);
        goal += size;
    }
    want = goal - rx->used;
    if (want > link->max_mtu) {
        want = link->max_mtu;
    }
    received = link->recv(link->ctx, rx->bytes + rx->used, want, 0U);
    if (received == 0 || received == CHBOOT_ERR_TIMEOUT) {
        return 0;
    }
    if (received < 0 || (size_t)received > want) {
        framed_abort(rx);
        return received < 0 ? received : CHBOOT_ERR_IO;
    }
    rx->used += (size_t)received;
    if (rx->used < goal) {
        return 1;
    }
    command = rx->bytes[0];
    if (goal == FRAME_HEADER_SIZE) {
        size = rx->bytes[1] | ((size_t)rx->bytes[2] << 8);
        if (size > FRAME_MAX_PAYLOAD) {
            rx->used = 0U;
            sent = framed_reply(link, command, CHBOOT_ERR_SIZE);
            return sent == CHBOOT_OK ? 1 : sent;
        }
        if (size != 0U) {
            return 1;
        }
    }
    err = framed_command(rx, command, size);
    rx->used = 0U;
    if (err != CHBOOT_OK && (command == FRAME_DATA || command == FRAME_FINISH)) {
        framed_abort(rx);
    }
    sent = framed_reply(link, command, err);
    if (sent != CHBOOT_OK) {
        framed_abort(rx);
        return sent;
    }
    return command == FRAME_FINISH && err == CHBOOT_OK ? 2 : 1;
}

const chboot_proto_ops_t g_chboot_user_framed_proto = {
    .name = "framed",
    .init = framed_init,
    .poll = framed_poll,
    .reset = framed_reset,
    .proto_ctx = &frame_rx,
};
