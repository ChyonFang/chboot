#ifndef CHBOOT_COMPRESS_INTERNAL_H
#define CHBOOT_COMPRESS_INTERNAL_H

#include "chboot_compress.h"

enum {
    DECOMP_ERR_PARAM = -1,
    DECOMP_ERR_STREAM = -12
};

static inline uint32_t read_le32(const uint8_t *data)
{
    return data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16)
           | ((uint32_t)data[3] << 24);
}

#endif
