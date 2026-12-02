#include "test_support.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chboot_hooks.h"

const chboot_sim_cut_mode_t test_cut_modes[TEST_CUT_MODE_COUNT] = {
    CHBOOT_SIM_CUT_BEFORE, CHBOOT_SIM_CUT_PARTIAL_BYTES,
    CHBOOT_SIM_CUT_PARTIAL_BITS, CHBOOT_SIM_CUT_AFTER
};

chboot_err_t test_boot_error;
static const char *test_phase;
static chboot_sim_cut_mode_t test_mode;
static uint32_t test_op;
static jmp_buf *dfu_env;
static void (*host_feed)(void);
static const chboot_proto_ops_t *host_proto;
static chboot_link_ops_t host_link;

void test_check_failed(const char *expr, const char *file, int line)
{
    fprintf(stderr, "%s:%d: %s\n", file, line, expr);
    if (test_phase != NULL) {
        fprintf(stderr, "%s, cut mode %d, operation %" PRIu32 ", boot error %d\n",
                test_phase, (int)test_mode, test_op, (int)test_boot_error);
    }
    exit(EXIT_FAILURE);
}

void test_context(const char *phase, chboot_sim_cut_mode_t mode, uint32_t op)
{
    test_phase = phase;
    test_mode = mode;
    test_op = op;
}

void chboot_user_on_error(chboot_err_t err)
{
    test_boot_error = err;
}

void chboot_user_on_dfu_state(chboot_dfu_state_t state)
{
    if (state == CHBOOT_DFU_WAITING && dfu_env != NULL) {
        longjmp(*dfu_env, 1);
    }
}

static int link_recv(void *ctx, uint8_t *data, size_t len, uint32_t timeout_ms)
{
    const chboot_link_ops_t *loop = chboot_sim_get_loopback_link();
    int ret = loop->recv(ctx, data, len, 0U);

    if (ret == 0) {
        host_feed();
        ret = loop->recv(ctx, data, len, timeout_ms);
    }
    return ret;
}

void chboot_user_register_channels(void)
{
    const chboot_link_ops_t *link = chboot_sim_get_loopback_link();

    if (host_feed != NULL) {
        host_link = *link;
        host_link.recv = link_recv;
        link = &host_link;
    }
    if (host_proto != NULL) {
        CHECK(chboot_channel_bind(link, host_proto) == CHBOOT_OK);
    }
}

fixture_t test_load(const char *dir, const char *name)
{
    char path[1024];
    int chars = snprintf(path, sizeof(path), "%s/%s", dir, name);
    fixture_t fixture;
    long file_size;
    FILE *file;

    CHECK(chars > 0 && (size_t)chars < sizeof(path));
    file = fopen(path, "rb");
    CHECK(file != NULL);
    CHECK(fseek(file, 0L, SEEK_END) == 0);
    file_size = ftell(file);
    CHECK(file_size > 0L);
    CHECK(fseek(file, 0L, SEEK_SET) == 0);
    fixture.len = (size_t)file_size;
    fixture.data = malloc(fixture.len);
    CHECK(fixture.data != NULL);
    CHECK(fread(fixture.data, 1U, fixture.len, file) == fixture.len);
    CHECK(fclose(file) == 0);
    return fixture;
}

void test_unload(fixture_t fixture)
{
    free(fixture.data);
}

const chboot_flash_ops_t *test_flash(int dev)
{
    const chboot_flash_ops_t *flash = chboot_port_get_flash(dev);

    CHECK(flash != NULL);
    return flash;
}

void test_assert_erased_word(int dev, uint32_t offset, uint32_t expected)
{
    const chboot_flash_ops_t *flash = test_flash(dev);
    uint32_t word;

    CHECK(chboot_flash_erased_word(flash) == expected);
    CHECK(flash->read(flash->ctx, offset, &word, sizeof(word)) == CHBOOT_OK);
    CHECK(word == expected);
}

void test_write(const chboot_flash_ops_t *flash, uint32_t offset, const void *data, size_t len)
{
    const uint8_t *bytes = data;
    size_t bulk = len - len % flash->write_align;
    union {
        uint32_t words[4];
        uint8_t bytes[16];
    } tail;

    CHECK(flash->write(flash->ctx, offset, bytes, bulk) == CHBOOT_OK);
    if (bulk != len) {
        CHECK(flash->write_align <= sizeof(tail.bytes));
        memset(tail.bytes, flash->erased_val, sizeof(tail.bytes));
        memcpy(tail.bytes, bytes + bulk, len - bulk);
        CHECK(flash->write(flash->ctx, offset + (uint32_t)bulk, tail.bytes,
                           flash->write_align) == CHBOOT_OK);
    }
}

void test_seed_primary(fixture_t image)
{
    const chboot_flash_ops_t *flash = test_flash(CHBOOT_FLASH_DEV_INTERNAL);
    const uint32_t slot_end = CHBOOT_SLOT0_OFFSET + CHBOOT_SLOT0_SIZE;
    uint8_t record[16];
    size_t i;

    test_write(flash, CHBOOT_SLOT0_OFFSET, image.data, image.len);
    memset(record, 0xFF, sizeof(record));
    record[0] = CHBOOT_FLAG_SET;
    test_write(flash, slot_end - CHBOOT_TRAILER_COPY_DONE_OFF_FROM_END, record, sizeof(record));
    for (i = 0; i < sizeof(uint32_t); ++i) {
        record[i] = (uint8_t)(CHBOOT_TRAILER_MAGIC >> (8U * i));
    }
    test_write(flash, slot_end - CHBOOT_TRAILER_MAGIC_OFF_FROM_END, record, sizeof(record));
    CHECK(chboot_app_confirm() == CHBOOT_OK);
}

void test_assert_primary(fixture_t raw, uint8_t version)
{
    const chboot_flash_ops_t *flash = test_flash(CHBOOT_FLASH_DEV_INTERNAL);
    chboot_img_version_t current;
    chboot_image_header_t hdr;
    uint8_t data[256];
    size_t pos = 0;

    CHECK(chboot_app_get_running_version(&current) == CHBOOT_OK);
    CHECK(current.major == version && current.minor == 2U && current.revision == 3U &&
          current.build_num == 100U + version);
    CHECK(flash->read(flash->ctx, CHBOOT_SLOT0_OFFSET, &hdr, sizeof(hdr)) == CHBOOT_OK);
    CHECK(hdr.raw_size == raw.len && hdr.sec_cnt == version);
    while (pos < raw.len) {
        size_t n = raw.len - pos;

        if (n > sizeof(data)) {
            n = sizeof(data);
        }
        CHECK(flash->read(flash->ctx, CHBOOT_SLOT0_OFFSET + CHBOOT_HEADER_SIZE + (uint32_t)pos,
                          data, n) == CHBOOT_OK);
        CHECK(memcmp(data, raw.data + pos, n) == 0);
        pos += n;
    }
}

void test_assert_jump(void)
{
    const chboot_sim_stats_t *stats = chboot_sim_get_stats();

    CHECK(stats->jumped && stats->jump_deinit_called);
    CHECK(stats->jumped_addr == CHBOOT_APP_LOAD_ADDR);
    CHECK(stats->wdg_feed_count != 0U);
    CHECK(stats->physics_violations == 0U);
}

void test_assert_cut(boot_result_t result, uint32_t op)
{
    const chboot_sim_stats_t *stats = chboot_sim_get_stats();

    CHECK(result == BOOT_CUT);
    CHECK(stats->op_counter == op);
    CHECK(stats->internal_op_count + stats->spi_op_count == op);
    CHECK(!stats->jumped && stats->physics_violations == 0U);
}

static boot_result_t finish_boot(boot_result_t result)
{
    dfu_env = NULL;
    host_feed = NULL;
    host_proto = NULL;
    chboot_sim_arm_jump_intercept(NULL);
    chboot_sim_arm_power_loss(0U, NULL);
    return result;
}

boot_result_t test_boot_with_dfu(uint32_t cut_at, chboot_sim_cut_mode_t mode,
                                 const chboot_proto_ops_t *proto, void (*feed)(void))
{
    jmp_buf power;
    jmp_buf jump;
    jmp_buf dfu;

    test_boot_error = CHBOOT_OK;
    if (setjmp(power) != 0) {
        return finish_boot(BOOT_CUT);
    }
    if (setjmp(jump) != 0) {
        return finish_boot(BOOT_JUMPED);
    }
    if (setjmp(dfu) != 0) {
        return finish_boot(BOOT_DFU);
    }
    dfu_env = feed == NULL ? &dfu : NULL;
    host_feed = feed;
    host_proto = proto;
    chboot_sim_set_cut_mode(mode);
    chboot_sim_arm_power_loss(cut_at, &power);
    chboot_sim_arm_jump_intercept(&jump);
    (void)chboot_main();
    return finish_boot(BOOT_RETURNED);
}

boot_result_t test_boot(uint32_t cut_at, chboot_sim_cut_mode_t mode)
{
    return test_boot_with_dfu(cut_at, mode, &g_chboot_proto_dfu, NULL);
}
