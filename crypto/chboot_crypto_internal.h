#ifndef CHBOOT_CRYPTO_INTERNAL_H
#define CHBOOT_CRYPTO_INTERNAL_H

#include "chboot_crypto.h"

enum {
    CRYPTO_ERR_PARAM = -1,
    CRYPTO_ERR_SIGNATURE = -10,
    CRYPTO_ERR_DECRYPT = -11
};

static inline uint32_t read_be32(const uint8_t *data)
{
    return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16)
           | ((uint32_t)data[2] << 8) | data[3];
}

static inline void write_be32(uint8_t *data, uint32_t value)
{
    data[0] = (uint8_t)(value >> 24);
    data[1] = (uint8_t)(value >> 16);
    data[2] = (uint8_t)(value >> 8);
    data[3] = (uint8_t)value;
}

static inline void wipe(void *data, size_t len)
{
    volatile uint8_t *byte = data;

    while (len != 0u) {
        *byte++ = 0u;
        --len;
    }
}

#endif
