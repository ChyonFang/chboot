#ifndef CHBOOT_W25QXX_H
#define CHBOOT_W25QXX_H

#include "chboot_port.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void (*select)(void *ctx, bool selected);
    /* A null TX buffer clocks 0xFF. A null RX buffer discards input. */
    int (*transfer)(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len);
    void *ctx;
} chboot_spi_bus_ops_t;

typedef struct {
    chboot_spi_bus_ops_t bus;
    uint32_t size;
    bool addr4;
} chboot_w25qxx_t;

chboot_err_t chboot_w25qxx_init_flash_dev(chboot_w25qxx_t *dev,
                                         const chboot_spi_bus_ops_t *bus,
                                         chboot_flash_ops_t *out);

#ifdef __cplusplus
}
#endif

#endif
