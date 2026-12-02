#ifndef CHBOOT_UF2_H
#define CHBOOT_UF2_H

#include <stdint.h>

#include "chboot_error.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CHBOOT_UF2_SECTOR_SIZE  512U
#define CHBOOT_UF2_SECTOR_COUNT 16384U

typedef enum {
    CHBOOT_UF2_IDLE = 0,
    CHBOOT_UF2_ACTIVE = 1,
    CHBOOT_UF2_COMPLETE = 2,
    CHBOOT_UF2_PENDING
} chboot_uf2_status_t;

void chboot_uf2_init(void);
void chboot_uf2_abort(void);
chboot_err_t chboot_uf2_read_sector(uint32_t lba, uint8_t buf[CHBOOT_UF2_SECTOR_SIZE]);
chboot_err_t chboot_uf2_write_sector(uint32_t lba, const uint8_t buf[CHBOOT_UF2_SECTOR_SIZE]);
chboot_uf2_status_t chboot_uf2_poll(void);
chboot_err_t chboot_uf2_finish(void);

#ifdef __cplusplus
}
#endif

#endif
