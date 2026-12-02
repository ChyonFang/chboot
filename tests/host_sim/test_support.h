#ifndef CHBOOT_TEST_SUPPORT_H
#define CHBOOT_TEST_SUPPORT_H

#include "chboot_app.h"
#include "chboot_config.h"
#include "chboot_core.h"
#include "chboot_host_sim.h"
#include "chboot_port.h"

#define TEST_CODEFLASH_ERASED_WORD UINT32_C(0xF3F9BDA9)

typedef struct {
    uint8_t *data;
    size_t len;
} fixture_t;

typedef enum {
    BOOT_RETURNED,
    BOOT_JUMPED,
    BOOT_CUT,
    BOOT_DFU
} boot_result_t;

enum { TEST_CUT_MODE_COUNT = 4 };

extern const chboot_sim_cut_mode_t test_cut_modes[TEST_CUT_MODE_COUNT];
extern chboot_err_t test_boot_error;

#define CHECK(expr) do { if (!(expr)) test_check_failed(#expr, __FILE__, __LINE__); } while (0)

void test_check_failed(const char *expr, const char *file, int line);
void test_context(const char *phase, chboot_sim_cut_mode_t mode, uint32_t op);
fixture_t test_load(const char *dir, const char *name);
void test_unload(fixture_t fixture);
const chboot_flash_ops_t *test_flash(int dev);
void test_assert_erased_word(int dev, uint32_t offset, uint32_t expected);
void test_write(const chboot_flash_ops_t *flash, uint32_t offset, const void *data, size_t len);
void test_seed_primary(fixture_t image);
void test_assert_primary(fixture_t raw, uint8_t version);
void test_assert_jump(void);
void test_assert_cut(boot_result_t result, uint32_t op);
boot_result_t test_boot(uint32_t cut_at, chboot_sim_cut_mode_t mode);
boot_result_t test_boot_with_dfu(uint32_t cut_at, chboot_sim_cut_mode_t mode,
                                 const chboot_proto_ops_t *proto, void (*feed)(void));

#endif
