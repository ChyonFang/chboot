#include <string.h>

#include "chboot_dfu_sink.h"
#include "chboot_port.h"
#include "ymodem_internal.h"

enum {
    SOH = 0x01,
    STX = 0x02,
    EOT = 0x04,
    ACK = 0x06,
    NAK = 0x15,
    CAN = 0x18,
    CRC_REQUEST = 'C',
    RETRY_MS = 1000,
    TRANSFER_TIMEOUT_MS = 10000,
    END_TIMEOUT_MS = 3000,
    SEND_TIMEOUT_MS = 100
};

typedef enum {
    WAIT_HEADER,
    READ_DATA,
    WAIT_EOT,
    WAIT_END
} receive_state_t;

static struct {
    const chboot_link_ops_t *link;
    receive_state_t state;
    uint32_t remaining;
    uint32_t last_activity;
    uint32_t last_request;
    size_t frame_size;
    size_t used;
    uint8_t next_block;
    bool have_data;
    uint8_t frame[1024U + 4U];
} rx;

static uint16_t crc16_xmodem(const uint8_t *data, size_t len)
{
    uint16_t crc = 0U;
    unsigned bit;

    while (len-- != 0U) {
        crc ^= (uint16_t)*data++ << 8;
        for (bit = 0U; bit < 8U; ++bit) {
            crc = (uint16_t)((crc << 1) ^ ((crc & 0x8000U) != 0U ? 0x1021U : 0U));
        }
    }
    return crc;
}

static int control(uint8_t byte)
{
    int sent = rx.link->send(rx.link->ctx, &byte, 1U, SEND_TIMEOUT_MS);

    if (byte == CRC_REQUEST) {
        rx.last_request = chboot_port_get_tick_ms();
    } else if (byte == ACK) {
        /* Block processing can outlast the inter-block idle interval. */
        rx.last_activity = chboot_port_get_tick_ms();
    }
    if (sent < 0) {
        return sent;
    }
    return sent == 1 ? CHBOOT_OK : CHBOOT_ERR_IO;
}

static int ack_request(void)
{
    int ret = control(ACK);

    return ret == CHBOOT_OK ? control(CRC_REQUEST) : ret;
}

static void abort_file(void)
{
    if (rx.state == READ_DATA || rx.state == WAIT_EOT) {
        chboot_dfu_abort();
    }
    rx.state = WAIT_HEADER;
    rx.frame_size = 0U;
    rx.last_request = chboot_port_get_tick_ms();
}

static int cancel_file(void)
{
    int ret;

    abort_file();
    ret = control(CAN);
    return ret == CHBOOT_OK ? control(CAN) : ret;
}

static bool file_size(const uint8_t *data, size_t len, uint32_t *size)
{
    const uint8_t *end = data + len;
    const uint8_t *name_end = memchr(data, 0, len);
    uint32_t value = 0U;
    const uint8_t *p;
    uint32_t digit;

    if (name_end == NULL || name_end == data) {
        return false;
    }
    for (p = name_end + 1U; p < end && *p >= '0' && *p <= '9'; ++p) {
        digit = (uint32_t)(*p - '0');
        if (value > (UINT32_MAX - digit) / 10U) {
            return false;
        }
        value = value * 10U + digit;
    }
    if (value == 0U || (p != end && *p != ' ' && *p != 0U)) {
        return false;
    }
    *size = value;
    return true;
}

static int receive_header(uint8_t block, const uint8_t *data, size_t len)
{
    uint32_t size;
    int ret;

    if (block != 0U) {
        return control(NAK);
    }
    if (rx.state == WAIT_END) {
        ret = data[0] == 0U ? control(ACK) : cancel_file();
        return ret == CHBOOT_OK ? CHBOOT_PROTO_COMPLETE : ret;
    }
    if (data[0] == 0U) {
        return control(ACK);
    }
    if (!file_size(data, len, &size) || chboot_dfu_begin(size) != CHBOOT_OK) {
        return cancel_file();
    }
    rx.state = READ_DATA;
    rx.remaining = size;
    rx.next_block = 1U;
    rx.have_data = false;
    return ack_request();
}

static int receive_frame(size_t size)
{
    const uint8_t *data = rx.frame + 2U;
    const size_t len = size - 4U;
    const uint8_t block = rx.frame[0];
    const uint16_t crc = (uint16_t)((uint16_t)data[len] << 8 | data[len + 1U]);
    size_t bytes;

    if ((block ^ rx.frame[1]) != 0xFFU || crc16_xmodem(data, len) != crc) {
        return control(NAK);
    }
    if (rx.state == WAIT_HEADER || rx.state == WAIT_END) {
        return receive_header(block, data, len);
    }
    if (block == (uint8_t)(rx.next_block - 1U)) {
        return rx.have_data ? control(ACK) : ack_request();
    }
    if (block != rx.next_block || rx.remaining == 0U) {
        return control(NAK);
    }
    bytes = len < rx.remaining ? len : rx.remaining;
    if (chboot_dfu_write(data, bytes) != CHBOOT_OK) {
        return cancel_file();
    }
    rx.remaining -= (uint32_t)bytes;
    ++rx.next_block;
    rx.have_data = true;
    return control(ACK);
}

static int receive_eot(void)
{
    if (rx.state == WAIT_END) {
        return ack_request();
    }
    if (rx.state == WAIT_EOT) {
        if (chboot_dfu_finish() != CHBOOT_OK) {
            return cancel_file();
        }
        rx.state = WAIT_END;
        return ack_request();
    }
    if (rx.state == READ_DATA && rx.remaining == 0U) {
        rx.state = WAIT_EOT;
    }
    return control(NAK);
}

bool chboot_ymodem_busy(void)
{
    return rx.state != WAIT_HEADER || rx.frame_size != 0U;
}

int chboot_ymodem_input(uint8_t byte)
{
    size_t size;

    rx.last_activity = chboot_port_get_tick_ms();
    if (rx.frame_size != 0U) {
        rx.frame[rx.used++] = byte;
        if (rx.used == rx.frame_size) {
            size = rx.frame_size;
            rx.frame_size = 0U;
            return receive_frame(size);
        }
    } else if (byte == SOH || byte == STX) {
        rx.frame_size = (byte == SOH ? 128U : 1024U) + 4U;
        rx.used = 0U;
    } else if (byte == EOT) {
        return receive_eot();
    } else if (byte == CAN && rx.state != WAIT_HEADER) {
        bool committed = rx.state == WAIT_END;
        int ret;

        abort_file();
        ret = control(ACK);
        return committed && ret == CHBOOT_OK ? CHBOOT_PROTO_COMPLETE : ret;
    }
    return CHBOOT_OK;
}

int chboot_ymodem_tick(void)
{
    const uint32_t now = chboot_port_get_tick_ms();
    const uint32_t idle = now - rx.last_activity;

    if (rx.state == WAIT_END && idle >= END_TIMEOUT_MS) {
        return CHBOOT_PROTO_COMPLETE;
    }
    if ((rx.state == READ_DATA || rx.state == WAIT_EOT) && idle >= TRANSFER_TIMEOUT_MS) {
        return cancel_file();
    }
    if (rx.frame_size != 0U) {
        if (idle >= RETRY_MS) {
            rx.frame_size = 0U;
            return control(NAK);
        }
    } else if ((rx.state == WAIT_HEADER || rx.state == WAIT_END) && now - rx.last_request >= RETRY_MS) {
        return control(CRC_REQUEST);
    }
    return CHBOOT_OK;
}

static int init(const chboot_link_ops_t *link, void *ctx)
{
    (void)ctx;
    if (rx.link != NULL && rx.link != link) {
        return CHBOOT_ERR_STATE;
    }
    rx.link = link;
    rx.last_activity = chboot_port_get_tick_ms();
    rx.last_request = rx.last_activity - RETRY_MS;
    return CHBOOT_OK;
}

static int poll(const chboot_link_ops_t *link, void *ctx)
{
    uint8_t buf[128];
    size_t cap = sizeof(buf);
    int count;
    int i;
    int ret;

    (void)ctx;
    if (rx.link != link) {
        return CHBOOT_ERR_STATE;
    }
    ret = chboot_ymodem_tick();
    if (ret != CHBOOT_OK) {
        return ret;
    }
    if (link->max_mtu != 0U && link->max_mtu < cap) {
        cap = link->max_mtu;
    }
    count = link->recv(link->ctx, buf, cap, 0U);
    if (count <= 0) {
        return count;
    }
    if ((size_t)count > cap) {
        return CHBOOT_ERR_IO;
    }
    for (i = 0; i < count; ++i) {
        ret = chboot_ymodem_input(buf[i]);
        if (ret != CHBOOT_OK) {
            return ret;
        }
    }
    return 1;
}

static void reset(void *ctx)
{
    (void)ctx;
    abort_file();
    rx.link = NULL;
}

const chboot_proto_ops_t g_chboot_proto_ymodem = {
    .name = "ymodem",
    .init = init,
    .poll = poll,
    .reset = reset
};
