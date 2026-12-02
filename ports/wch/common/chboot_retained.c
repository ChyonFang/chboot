#include "chboot_config.h"
#include "chboot_crypto.h"
#include "chboot_image.h"
#include "chboot_port.h"

typedef struct {
    uint32_t magic;
    uint8_t channel;
    uint8_t reserved[23];
    uint32_t crc;
} dfu_request_t;

typedef char dfu_request_size[(sizeof(dfu_request_t) == CHBOOT_SHARED_RAM_SIZE) ? 1 : -1];

static volatile dfu_request_t s_dfu_request
    __attribute__((section(".noinit.chboot_shared"), used));

bool chboot_port_read_dfu_request(uint8_t *preferred_channel)
{
    dfu_request_t request;

    if (s_dfu_request.magic != CHBOOT_SHARED_RAM_MAGIC) {
        return false;
    }
    request = s_dfu_request;
    if (request.magic != CHBOOT_SHARED_RAM_MAGIC ||
        request.crc != chboot_crc32(&request, offsetof(dfu_request_t, crc))) {
        return false;
    }
    if (preferred_channel != NULL) {
        *preferred_channel = request.channel;
    }
    return true;
}

void chboot_port_write_dfu_request(uint8_t preferred_channel)
{
    dfu_request_t request = {
        .magic = CHBOOT_SHARED_RAM_MAGIC,
        .channel = preferred_channel
    };

    request.crc = chboot_crc32(&request, offsetof(dfu_request_t, crc));
    s_dfu_request.magic = 0U;
    request.magic = 0U;
    s_dfu_request = request;
    __asm__ volatile("fence w, w" ::: "memory");
    s_dfu_request.magic = CHBOOT_SHARED_RAM_MAGIC;
}

void chboot_port_clear_dfu_request(void)
{
    s_dfu_request.magic = 0U;
}
