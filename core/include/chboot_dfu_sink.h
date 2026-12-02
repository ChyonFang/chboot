#ifndef CHBOOT_DFU_SINK_H
#define CHBOOT_DFU_SINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "chboot_error.h"

#ifdef __cplusplus
extern "C" {
#endif

chboot_err_t chboot_dfu_begin(uint32_t expected_total_size);
/* Finish MSC container authentication outside the bulk write command. */
chboot_err_t chboot_dfu_begin_msc(uint32_t expected_total_size);
chboot_err_t chboot_dfu_write(const uint8_t *data, size_t len);
chboot_err_t chboot_dfu_finish(void);
void chboot_dfu_abort(void);
uint32_t chboot_dfu_get_written_offset(void);

#ifdef __cplusplus
}
#endif

#endif
