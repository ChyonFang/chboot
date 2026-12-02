#include <string.h>

#include "chboot_config.h"
#include "chboot_crypto.h"
#include "chboot_dfu_sink.h"
#include "chboot_port.h"
#include "chboot_transport.h"
#include "ymodem_internal.h"

#define FRAME_OVERHEAD 8U
#define MAX_CHUNK 1024U
#define MAX_PAYLOAD (MAX_CHUNK + 5U)
#define MAX_LINKS 8U
#define WINDOW_PIECES 32U
#define WINDOW_CAPACITY 4096U
#define SESSION_TIMEOUT_MS 30000U
#define INFO_SIZE 36U

const chboot_link_ops_t *chboot_builtin_link(uint8_t channel);

enum {
    CMD_PING = 0x01,
    CMD_BEGIN = 0x02,
    CMD_DATA = 0x03,
    CMD_WIN_SYNC = 0x04,
    CMD_SYNC_OFFSET = 0x05,
    CMD_FINISH = 0x06,
    CMD_REBOOT = 0x07,
    CMD_ABORT = 0x08,
    CMD_INFO = 0x09
};

typedef struct {
    const chboot_link_ops_t *link;
    uint8_t frame[MAX_PAYLOAD + FRAME_OVERHEAD];
    size_t used;
    size_t frame_size;
    uint32_t last_rx;
} dfu_parser_t;

typedef struct {
    uint32_t offset;
    uint16_t len;
    uint16_t at;
} dfu_piece_t;

typedef struct {
    dfu_parser_t parser[MAX_LINKS];
    const chboot_link_ops_t *owner;
    uint32_t expected;
    uint32_t crc;
    uint32_t received;
    uint32_t cached;
    dfu_piece_t piece[WINDOW_PIECES];
    uint8_t window[WINDOW_CAPACITY];
    size_t used;
    bool synced;
    bool finished;
} dfu_wire_t;

static dfu_wire_t wire;

static uint16_t crc16(const uint8_t *src, size_t len)
{
    uint16_t crc = 0xFFFFU;
    unsigned bit;

    while (len-- != 0U) {
        crc ^= (uint16_t)*src++ << 8;
        for (bit = 0U; bit < 8U; ++bit) {
            crc = (uint16_t)((crc << 1) ^ ((crc & 0x8000U) != 0U ? 0x1021U : 0U));
        }
    }
    return crc;
}

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | (uint16_t)p[1] << 8);
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static int send_response(const chboot_link_ops_t *link, uint8_t seq, uint8_t cmd,
                         chboot_err_t status, const uint8_t *data, size_t len)
{
    uint8_t frame[FRAME_OVERHEAD + 1U + INFO_SIZE];
    uint16_t crc;
    size_t size = FRAME_OVERHEAD + 1U + len;
    size_t sent = 0U;
    size_t chunk;
    int n;

    frame[0] = 0x55U;
    frame[1] = 0xAAU;
    frame[2] = seq;
    frame[3] = cmd | 0x80U;
    frame[4] = (uint8_t)(1U + len);
    frame[5] = 0U;
    frame[6] = (uint8_t)(int8_t)status;
    if (len != 0U) {
        memcpy(frame + 7U, data, len);
    }
    crc = crc16(frame + 2U, 5U + len);
    frame[7U + len] = (uint8_t)crc;
    frame[8U + len] = (uint8_t)(crc >> 8);
    while (sent < size) {
        chunk = size - sent;
        if (link->max_mtu != 0U && link->max_mtu < chunk) {
            chunk = link->max_mtu;
        }
        n = link->send(link->ctx, frame + sent, chunk, 100U);
        if (n < 0) {
            return n;
        }
        if (n == 0) {
            return CHBOOT_ERR_TIMEOUT;
        }
        if ((size_t)n > chunk) {
            return CHBOOT_ERR_IO;
        }
        sent += (size_t)n;
    }
    return CHBOOT_OK;
}

static void clear_window(dfu_wire_t *dfu)
{
    dfu->received = 0U;
    dfu->cached = 0U;
    dfu->used = 0U;
    dfu->synced = false;
}

static void release_session(dfu_wire_t *dfu)
{
    dfu->owner = NULL;
    dfu->finished = false;
    clear_window(dfu);
}

static chboot_err_t write_data(dfu_wire_t *dfu, const uint8_t *src, size_t len)
{
    chboot_err_t err = chboot_dfu_write(src, len);

    if (err == CHBOOT_OK) {
        dfu->crc = chboot_crc32_update(dfu->crc, src, len);
    } else {
        release_session(dfu);
    }
    return err;
}

static chboot_err_t drain_window(dfu_wire_t *dfu)
{
    dfu_piece_t current;
    uint32_t bit;
    uint32_t written;
    unsigned i;
    unsigned j;
    chboot_err_t err;

    while (dfu->cached != 0U) {
        written = chboot_dfu_get_written_offset();
        for (i = 0U; i < WINDOW_PIECES; ++i) {
            bit = UINT32_C(1) << i;
            if ((dfu->cached & bit) != 0U && dfu->piece[i].offset == written) {
                break;
            }
        }
        if (i == WINDOW_PIECES) {
            break;
        }
        current = dfu->piece[i];
        err = write_data(dfu, dfu->window + current.at, current.len);
        if (err != CHBOOT_OK) {
            return err;
        }
        dfu->cached &= ~(UINT32_C(1) << i);
        dfu->used -= current.len;
        memmove(dfu->window + current.at, dfu->window + current.at + current.len,
                dfu->used - current.at);
        for (j = 0U; j < WINDOW_PIECES; ++j) {
            if ((dfu->cached & (UINT32_C(1) << j)) != 0U && dfu->piece[j].at > current.at) {
                dfu->piece[j].at -= current.len;
            }
        }
    }
    return CHBOOT_OK;
}

static chboot_err_t receive_data(dfu_wire_t *dfu, const uint8_t *data, size_t len)
{
    const uint32_t written = chboot_dfu_get_written_offset();
    uint32_t offset;
    uint32_t end;
    uint32_t bit;
    unsigned index;
    unsigned i;
    chboot_err_t err;

    if (len <= 5U) {
        return CHBOOT_ERR_SIZE;
    }
    offset = get_le32(data);
    index = data[4];
    data += 5U;
    len -= 5U;
    if (index >= WINDOW_PIECES || offset > dfu->expected || len > dfu->expected - offset) {
        return CHBOOT_ERR_SIZE;
    }
    end = offset + (uint32_t)len;
    bit = UINT32_C(1) << index;
    if (dfu->synced && dfu->cached == 0U && offset >= written &&
        (index == 0U || (dfu->received & bit) != 0U)) {
        clear_window(dfu);
    }
    if ((dfu->received & bit) != 0U) {
        if (dfu->piece[index].offset != offset || dfu->piece[index].len != len ||
            ((dfu->cached & bit) != 0U && memcmp(dfu->window + dfu->piece[index].at, data, len) != 0)) {
            return CHBOOT_ERR_STATE;
        }
        return CHBOOT_OK;
    }
    if (offset < written && end > written) {
        return CHBOOT_ERR_STATE;
    }
    for (i = 0U; i < WINDOW_PIECES; ++i) {
        if ((dfu->cached & (UINT32_C(1) << i)) != 0U &&
            offset < dfu->piece[i].offset + dfu->piece[i].len && end > dfu->piece[i].offset) {
            return CHBOOT_ERR_STATE;
        }
    }
    dfu->piece[index] = (dfu_piece_t){offset, (uint16_t)len, (uint16_t)dfu->used};
    if (end <= written) {
        dfu->received |= bit;
        return CHBOOT_OK;
    }
    /* Receive the sync request before starting flash or signature work on UART and BLE. */
    if (offset == written && dfu->owner->channel != CHBOOT_CHANNEL_UART &&
        (!CHBOOT_TRANS_BLE_ENABLE || dfu->owner->channel != CHBOOT_CHANNEL_BLE)) {
        err = write_data(dfu, data, len);
        if (err == CHBOOT_OK) {
            dfu->received |= bit;
            err = drain_window(dfu);
        }
        return err;
    }
    if (len > sizeof(dfu->window) - dfu->used) {
        return CHBOOT_ERR_NO_MEM;
    }
    memcpy(dfu->window + dfu->used, data, len);
    dfu->used += len;
    dfu->cached |= bit;
    dfu->received |= bit;
    return CHBOOT_OK;
}

static int command(dfu_wire_t *dfu, const chboot_link_ops_t *link, const uint8_t *frame)
{
    const uint8_t cmd = frame[3];
    const size_t len = get_le16(frame + 4U);
    const bool owned = dfu->owner == link;
    uint8_t response[INFO_SIZE];
    size_t response_len = 0U;
    uint32_t total;
    chboot_err_t err = CHBOOT_OK;
    int sent;

    if (owned && len == 0U && (cmd == CMD_WIN_SYNC || cmd == CMD_SYNC_OFFSET || cmd == CMD_FINISH)) {
        err = drain_window(dfu);
        if (err != CHBOOT_OK) {
            goto reply;
        }
    }
    switch (cmd) {
    case CMD_PING:
        if (len != 0U) {
            err = CHBOOT_ERR_SIZE;
        }
        break;
    case CMD_REBOOT:
        if (len != 0U) {
            err = CHBOOT_ERR_SIZE;
        } else if (dfu->owner != NULL && (!owned || !dfu->finished)) {
            err = CHBOOT_ERR_STATE;
        }
        break;
    case CMD_INFO:
        if (len != 0U) {
            err = CHBOOT_ERR_SIZE;
            break;
        }
        put_le32(response, CHBOOT_PRODUCT_ID);
        put_le32(response + 4U, CHBOOT_BOOT_OFFSET);
        put_le32(response + 8U, CHBOOT_BOOT_SIZE);
        put_le32(response + 12U, CHBOOT_SLOT0_OFFSET);
        put_le32(response + 16U, CHBOOT_SLOT0_SIZE);
        put_le32(response + 20U, CHBOOT_SLOT1_OFFSET);
        put_le32(response + 24U, CHBOOT_SLOT1_SIZE);
        put_le32(response + 28U, CHBOOT_SCRATCH_OFFSET);
        put_le32(response + 32U, CHBOOT_SCRATCH_SIZE);
        response_len = INFO_SIZE;
        break;
    case CMD_BEGIN:
        if (len != 4U) {
            err = CHBOOT_ERR_SIZE;
            break;
        }
        if (dfu->owner != NULL && !owned && !dfu->finished) {
            err = CHBOOT_ERR_STATE;
            break;
        }
        total = get_le32(frame + 6U);
        if (total == 0U) {
            err = CHBOOT_ERR_SIZE;
            break;
        }
        if (owned && !dfu->finished && dfu->expected == total) {
            break;
        }
        if (owned && !dfu->finished) {
            chboot_dfu_abort();
            release_session(dfu);
        }
        err = chboot_dfu_begin(total);
        if (err == CHBOOT_OK) {
            dfu->owner = link;
            dfu->expected = total;
            dfu->finished = false;
            dfu->crc = chboot_crc32_init();
            clear_window(dfu);
        }
        break;
    case CMD_DATA:
        err = owned && !dfu->finished ? receive_data(dfu, frame + 6U, len) : CHBOOT_ERR_STATE;
        if (err == CHBOOT_OK) {
            return 1;
        }
        break;
    case CMD_WIN_SYNC:
        if (len != 0U) {
            err = CHBOOT_ERR_SIZE;
            break;
        }
        if (!owned) {
            err = CHBOOT_ERR_STATE;
            break;
        }
        dfu->synced = true;
        put_le32(response, dfu->received);
        put_le32(response + 4U, chboot_dfu_get_written_offset());
        response_len = 8U;
        break;
    case CMD_SYNC_OFFSET:
        if (len != 0U) {
            err = CHBOOT_ERR_SIZE;
            break;
        }
        put_le32(response, owned ? chboot_dfu_get_written_offset() : 0U);
        put_le32(response + 4U, owned ? chboot_crc32_final(dfu->crc) : 0U);
        response_len = 8U;
        break;
    case CMD_FINISH:
        if (len != 0U) {
            err = CHBOOT_ERR_SIZE;
        } else if (!owned) {
            err = CHBOOT_ERR_STATE;
        } else if (!dfu->finished) {
            if (chboot_dfu_get_written_offset() != dfu->expected) {
                err = CHBOOT_ERR_SIZE;
            } else {
                err = chboot_dfu_finish();
                if (err == CHBOOT_OK) {
                    dfu->finished = true;
                } else {
                    release_session(dfu);
                }
            }
        }
        break;
    case CMD_ABORT:
        if (len != 0U) {
            err = CHBOOT_ERR_SIZE;
        } else if (owned) {
            if (!dfu->finished) {
                chboot_dfu_abort();
            }
            release_session(dfu);
        } else if (dfu->owner != NULL && !dfu->finished) {
            err = CHBOOT_ERR_STATE;
        }
        break;
    default:
        err = CHBOOT_ERR_UNSUPPORTED;
        break;
    }
reply:
    sent = send_response(link, frame[2], cmd, err, response, response_len);
    if (sent < 0) {
        return sent;
    }
    return cmd == CMD_REBOOT && err == CHBOOT_OK ? CHBOOT_PROTO_COMPLETE : 1;
}

static dfu_parser_t *get_parser(dfu_wire_t *dfu, const chboot_link_ops_t *link)
{
    dfu_parser_t *empty = NULL;
    size_t i;

    for (i = 0U; i < MAX_LINKS; ++i) {
        if (dfu->parser[i].link == link) {
            return &dfu->parser[i];
        }
        if (empty == NULL && dfu->parser[i].link == NULL) {
            empty = &dfu->parser[i];
        }
    }
    return empty;
}

static int init(const chboot_link_ops_t *link, void *ctx)
{
    dfu_parser_t *parser = get_parser(ctx, link);

    if (parser == NULL) {
        return CHBOOT_ERR_NO_MEM;
    }
#if CHBOOT_TRANS_UART_ENABLE && CHBOOT_TRANS_UART_PROTOCOL == 2
    if (link == chboot_builtin_link(CHBOOT_CHANNEL_UART)) {
        int ret = g_chboot_proto_ymodem.init(link, g_chboot_proto_ymodem.proto_ctx);

        if (ret != CHBOOT_OK) {
            return ret;
        }
    }
#endif
    parser->link = link;
    parser->used = 0U;
    return CHBOOT_OK;
}

static int ingest(dfu_wire_t *dfu, dfu_parser_t *parser, uint8_t byte)
{
    uint8_t *frame = parser->frame;
    size_t len;

    if (parser->used == 0U) {
        if (byte == 0x55U) {
            frame[parser->used++] = byte;
        }
        return 0;
    }
    if (parser->used == 1U && byte != 0xAAU) {
        parser->used = byte == 0x55U ? 1U : 0U;
        return 0;
    }
    frame[parser->used++] = byte;
    if (parser->used == 6U) {
        len = get_le16(frame + 4U);
        if (len > MAX_PAYLOAD) {
            parser->used = 0U;
            return 0;
        }
        parser->frame_size = len + FRAME_OVERHEAD;
    }
    if (parser->used < FRAME_OVERHEAD || parser->used != parser->frame_size) {
        return 0;
    }
    parser->used = 0U;
    len = parser->frame_size - 2U;
    if (get_le16(frame + len) != crc16(frame + 2U, len - 2U)) {
        return 0;
    }
    return command(dfu, parser->link, frame);
}

static int poll(const chboot_link_ops_t *link, void *ctx)
{
    dfu_wire_t *dfu = ctx;
    dfu_parser_t *parser = get_parser(dfu, link);
    uint8_t buf[256];
    size_t cap = sizeof(buf);
    uint32_t now = chboot_port_get_tick_ms();
#if CHBOOT_TRANS_UART_ENABLE && CHBOOT_TRANS_UART_PROTOCOL == 2
    const bool ymodem = link == chboot_builtin_link(CHBOOT_CHANNEL_UART);
#endif
    int n;
    int i;
    int ret;

    if (parser == NULL || parser->link != link) {
        return CHBOOT_ERR_STATE;
    }
    if (dfu->owner == link && !dfu->finished && now - parser->last_rx >= SESSION_TIMEOUT_MS) {
        chboot_dfu_abort();
        release_session(dfu);
    }
    if (parser->used != 0U && now - parser->last_rx >= 1000U) {
        parser->used = 0U;
    }
#if CHBOOT_TRANS_UART_ENABLE && CHBOOT_TRANS_UART_PROTOCOL == 2
    if (ymodem && dfu->owner != link && chboot_ymodem_busy()) {
        ret = chboot_ymodem_tick();
        if (ret != CHBOOT_OK) {
            return ret;
        }
    }
#endif
    if (link->max_mtu != 0U && link->max_mtu < cap) {
        cap = link->max_mtu;
    }
    n = link->recv(link->ctx, buf, cap, 0U);
#if CHBOOT_TRANS_UART_ENABLE && CHBOOT_TRANS_UART_PROTOCOL == 2
    if ((n == 0 || n == CHBOOT_ERR_TIMEOUT) && ymodem && dfu->owner != link && parser->used == 0U) {
        return chboot_ymodem_tick();
    }
#endif
    if (n <= 0) {
        return n;
    }
    if ((size_t)n > cap) {
        return CHBOOT_ERR_IO;
    }
    for (i = 0; i < n; ++i) {
#if CHBOOT_TRANS_UART_ENABLE && CHBOOT_TRANS_UART_PROTOCOL == 2
        if (ymodem && dfu->owner != link &&
            (chboot_ymodem_busy() || (parser->used == 0U && buf[i] != 0x55U))) {
            ret = chboot_ymodem_input(buf[i]);
        } else
#endif
        {
            ret = ingest(dfu, parser, buf[i]);
        }
        if (ret < 0 || ret == CHBOOT_PROTO_COMPLETE) {
            return ret;
        }
    }
    parser->last_rx = chboot_port_get_tick_ms();
    return 1;
}

static void reset(void *ctx)
{
    dfu_wire_t *dfu = ctx;

#if CHBOOT_TRANS_UART_ENABLE && CHBOOT_TRANS_UART_PROTOCOL == 2
    const chboot_link_ops_t *uart = chboot_builtin_link(CHBOOT_CHANNEL_UART);
    dfu_parser_t *parser = get_parser(dfu, uart);

    if (parser != NULL && parser->link == uart) {
        g_chboot_proto_ymodem.reset(g_chboot_proto_ymodem.proto_ctx);
    }
#endif
    if (dfu->owner != NULL && !dfu->finished) {
        chboot_dfu_abort();
    }
    memset(dfu, 0, sizeof(*dfu));
}

const chboot_proto_ops_t g_chboot_proto_dfu = {
    .name = "chboot_dfu",
    .init = init,
    .poll = poll,
    .reset = reset,
    .proto_ctx = &wire
};
