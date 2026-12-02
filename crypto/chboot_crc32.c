#include "chboot_crypto.h"

static const uint32_t crc32_nibble[16] = {
    0x00000000u, 0x1db71064u, 0x3b6e20c8u, 0x26d930acu,
    0x76dc4190u, 0x6b6b51f4u, 0x4db26158u, 0x5005713cu,
    0xedb88320u, 0xf00f9344u, 0xd6d6a3e8u, 0xcb61b38cu,
    0x9b64c2b0u, 0x86d3d2d4u, 0xa00ae278u, 0xbdbdf21cu
};

uint32_t chboot_crc32_init(void)
{
    return 0xffffffffu;
}

uint32_t chboot_crc32_update(uint32_t state, const void *data, size_t len)
{
    const uint8_t *byte = data;

    while (len != 0u) {
        state ^= *byte++;
        state = (state >> 4) ^ crc32_nibble[state & 15u];
        state = (state >> 4) ^ crc32_nibble[state & 15u];
        --len;
    }
    return state;
}

uint32_t chboot_crc32_final(uint32_t state)
{
    return state ^ 0xffffffffu;
}

uint32_t chboot_crc32(const void *data, size_t len)
{
    return chboot_crc32_final(chboot_crc32_update(chboot_crc32_init(), data, len));
}
