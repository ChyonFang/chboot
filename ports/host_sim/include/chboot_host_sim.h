#ifndef CHBOOT_HOST_SIM_H
#define CHBOOT_HOST_SIM_H

#include <setjmp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "chboot_transport.h"
#include "chboot_w25qxx.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CHBOOT_SIM_INTERNAL_SIZE (512U * 1024U)
#define CHBOOT_SIM_EXT_SPI_SIZE  (2U * 1024U * 1024U)
#define CHBOOT_SIM_SECTOR_SIZE   4096U

typedef enum {
    CHBOOT_SIM_CUT_BEFORE,
    CHBOOT_SIM_CUT_PARTIAL_BYTES,
    CHBOOT_SIM_CUT_PARTIAL_BITS,
    CHBOOT_SIM_CUT_AFTER
} chboot_sim_cut_mode_t;

typedef struct {
    uint32_t op_counter;
    uint32_t internal_op_count;
    uint32_t spi_op_count;
    uint32_t physics_violations;
    uint32_t jumped_addr;
    uint32_t wdg_init_count;
    uint32_t wdg_feed_count;
    uint32_t wdg_timeout_ms;
    uint32_t reset_count;
    bool jumped;
    bool deinit_called;
    bool wdg_active;
    bool jump_deinit_called;
    bool jump_wdg_active;
} chboot_sim_stats_t;

void chboot_sim_factory_reset(void);
void chboot_sim_set_internal_erased_word(uint32_t word);
void chboot_sim_set_device_uid(const uint8_t uid[8]);
/* Reset peripherals and observations while preserving flash and retained RAM. */
void chboot_sim_reboot(void);
void chboot_sim_drop_next_spi_program(void);
const chboot_sim_stats_t *chboot_sim_get_stats(void);
void chboot_sim_set_cut_mode(chboot_sim_cut_mode_t mode);
/* Arm an index relative to this call. Each SPI page program is one operation. */
void chboot_sim_arm_power_loss(uint32_t cut_at_op, jmp_buf *env);
void chboot_sim_arm_jump_intercept(jmp_buf *env);
void chboot_sim_set_gpio_trigger(bool level);

const chboot_spi_bus_ops_t *chboot_sim_get_spi_bus(void);
const chboot_link_ops_t *chboot_sim_get_loopback_link(void);
size_t chboot_sim_link_write(const void *data, size_t len);
size_t chboot_sim_link_read(void *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif
