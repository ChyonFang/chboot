#include "test_support.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "chboot_crypto.h"
#include "chboot_dfu_sink.h"

static const int slot1_device = CHBOOT_SLOT1_MEDIUM == CHBOOT_MEDIUM_EXT_SPI ?
                                CHBOOT_FLASH_DEV_EXT_SPI : CHBOOT_FLASH_DEV_INTERNAL;
static bool inspect_slot1;

chboot_err_t chboot_user_verify_hook(const chboot_image_header_t *hdr)
{
    if (inspect_slot1) {
        CHECK(chboot_verify_container_image(slot1_device, CHBOOT_SLOT1_OFFSET,
                                            CHBOOT_SLOT1_SIZE, NULL) == CHBOOT_ERR_MAGIC);
        CHECK(hdr->magic == CHBOOT_IMAGE_MAGIC && hdr->load_addr == CHBOOT_APP_LOAD_ADDR);
    }
    return CHBOOT_OK;
}

static void test_nor_physics(void)
{
    uint8_t data[300];
    uint8_t output[sizeof(data)];
    const chboot_flash_ops_t *internal;
    const chboot_flash_ops_t *external;

    chboot_sim_factory_reset();
    internal = test_flash(CHBOOT_FLASH_DEV_INTERNAL);
    external = test_flash(CHBOOT_FLASH_DEV_EXT_SPI);
    CHECK(internal->size == CHBOOT_SIM_INTERNAL_SIZE && internal->write_align == 4U);
    CHECK(external->size == CHBOOT_SIM_EXT_SPI_SIZE && external->sector_size == 4096U);
    memset(data, 0x35, sizeof(data));
    CHECK(internal->write(internal->ctx, 1U, data, 4U) == CHBOOT_ERR_PARAM);
    CHECK(internal->write(internal->ctx, 0U, data, 3U) == CHBOOT_ERR_PARAM);
    CHECK(internal->erase(internal->ctx, 1U, internal->sector_size) == CHBOOT_ERR_PARAM);
    CHECK(internal->write(internal->ctx, 0U, data, 4U) == CHBOOT_OK);
    CHECK(external->write(external->ctx, 250U, data, sizeof(data)) == CHBOOT_OK);
    CHECK(chboot_sim_get_stats()->op_counter == 4U);
    CHECK(chboot_sim_get_stats()->internal_op_count == 1U);
    CHECK(chboot_sim_get_stats()->spi_op_count == 3U);
    CHECK(external->read(external->ctx, 250U, output, sizeof(output)) == CHBOOT_OK);
    CHECK(memcmp(data, output, sizeof(data)) == 0);
    CHECK(external->write_protect(external->ctx, 0U, external->sector_size, true) == CHBOOT_OK);
    CHECK(external->erase(external->ctx, 0U, external->sector_size) == CHBOOT_ERR_FLASH);
    CHECK(external->write(external->ctx, 0U, data, sizeof(data)) == CHBOOT_ERR_FLASH);
    CHECK(external->write_protect(external->ctx, 0U, external->sector_size, false) == CHBOOT_OK);
    memset(data, 0xFF, sizeof(data));
    CHECK(internal->write(internal->ctx, 0U, data, 4U) == CHBOOT_ERR_FLASH);
    CHECK(external->write(external->ctx, 250U, data, sizeof(data)) == CHBOOT_ERR_FLASH);
    CHECK(chboot_sim_get_stats()->physics_violations == 2U);
    CHECK(external->erase(external->ctx, 0U, external->sector_size * 2U) == CHBOOT_OK);
    CHECK(chboot_sim_get_stats()->op_counter == 6U);
    CHECK(external->read(external->ctx, 250U, output, sizeof(output)) == CHBOOT_OK);
    CHECK(memcmp(data, output, sizeof(data)) == 0);
    data[0] = 0x35U;
    chboot_sim_drop_next_spi_program();
    CHECK(external->write(external->ctx, 250U, data, 1U) == CHBOOT_ERR_FLASH);
}

static void test_p256_zero_x(void)
{
    static const uint8_t private_key[32] = { [31] = 1U };
    static const uint8_t iv[16] = { 0 };
    static const uint8_t expected[16] = {
        0x5DU, 0xE8U, 0x05U, 0xB8U, 0xFEU, 0x95U, 0xB1U, 0x0FU,
        0x53U, 0x8FU, 0xDCU, 0x2DU, 0x0FU, 0x0BU, 0xD6U, 0xCFU
    };
    static const uint8_t public_key[64] = {
        [32] = 0x66U, 0x48U, 0x5CU, 0x78U, 0x0EU, 0x2FU, 0x83U, 0xD7U,
        0x24U, 0x33U, 0xBDU, 0x5DU, 0x84U, 0xA0U, 0x6BU, 0xB6U,
        0x54U, 0x1CU, 0x2AU, 0xF3U, 0x1DU, 0xAEU, 0x87U, 0x17U,
        0x28U, 0xBFU, 0x85U, 0x6AU, 0x17U, 0x4FU, 0x93U, 0xF4U
    };
    uint8_t key[16];

    CHECK(chboot_ecies_p256_derive_key(private_key, public_key, iv, key) == CHBOOT_OK);
    CHECK(memcmp(key, expected, sizeof(key)) == 0);
}

static void test_cold_boot(fixture_t image, fixture_t raw)
{
    const chboot_flash_ops_t *flash;
    chboot_img_version_t version;
    uint8_t channel;
    const uint8_t zeroes[4] = { 0 };
    uint32_t offset;

    chboot_sim_factory_reset();
    CHECK(!chboot_app_is_confirmed());
    CHECK(chboot_app_get_running_version(&version) == CHBOOT_ERR_MAGIC);
    CHECK(chboot_app_get_running_version(NULL) == CHBOOT_ERR_PARAM);
    test_seed_primary(image);
    chboot_sim_reboot();
    inspect_slot1 = true;
    CHECK(test_boot(0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_JUMPED);
    inspect_slot1 = false;
    test_assert_jump();
    CHECK(chboot_app_is_confirmed());
    test_assert_primary(raw, 1U);
    flash = test_flash(CHBOOT_FLASH_DEV_INTERNAL);
    for (offset = CHBOOT_BOOT_OFFSET; offset < CHBOOT_BOOT_OFFSET + CHBOOT_BOOT_SIZE;
         offset += flash->sector_size) {
        CHECK(flash->write(flash->ctx, offset, zeroes, sizeof(zeroes)) == CHBOOT_ERR_FLASH);
        CHECK(flash->erase(flash->ctx, offset, flash->sector_size) == CHBOOT_ERR_FLASH);
    }

    chboot_app_reboot_to_dfu(CHBOOT_CHANNEL_CUSTOM);
    CHECK(chboot_sim_get_stats()->reset_count == 1U);
    chboot_sim_reboot();
    CHECK(chboot_port_read_dfu_request(&channel) && channel == CHBOOT_CHANNEL_CUSTOM);
    CHECK(test_boot(0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_DFU);
    CHECK(!chboot_port_read_dfu_request(NULL));
    chboot_sim_reboot();
    CHECK(test_boot(0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_JUMPED);
    chboot_sim_reboot();
    chboot_sim_set_gpio_trigger(false);
    CHECK(test_boot(0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_DFU);
}

static void check_rejected(fixture_t image, chboot_err_t error)
{
    chboot_sim_factory_reset();
    test_seed_primary(image);
    CHECK(chboot_verify_slot_image(CHBOOT_FLASH_DEV_INTERNAL, CHBOOT_SLOT0_OFFSET,
                                   CHBOOT_SLOT0_SIZE, NULL) == error);
    chboot_sim_reboot();
    CHECK(test_boot(0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_DFU);
    CHECK(!chboot_sim_get_stats()->jumped);
}

static void fix_header(fixture_t image, chboot_image_header_t *header)
{
    header->hdr_crc32 = chboot_crc32(header, offsetof(chboot_image_header_t, hdr_crc32));
    memcpy(image.data, header, sizeof(*header));
}

static void test_invalid_images(fixture_t image)
{
    chboot_image_header_t original;
    chboot_image_header_t header;

    memcpy(&original, image.data, sizeof(original));
    image.data[CHBOOT_HEADER_SIZE] ^= 1U;
    check_rejected(image, CHBOOT_ERR_VERIFY);
    image.data[CHBOOT_HEADER_SIZE] ^= 1U;

    header = original;
    header.version.build_num ^= 1U;
    memcpy(image.data, &header, sizeof(header));
    check_rejected(image, CHBOOT_ERR_VERIFY);
    fix_header(image, &header);
    check_rejected(image, CHBOOT_ERR_SIGNATURE);

    header = original;
    header.mcu_id ^= 1U;
    fix_header(image, &header);
    check_rejected(image, CHBOOT_ERR_MCU_MISMATCH);

    header = original;
    header.product_id ^= 1U;
    fix_header(image, &header);
    check_rejected(image, CHBOOT_ERR_PRODUCT_MISMATCH);
    memcpy(image.data, &original, sizeof(original));
}

static void stage(fixture_t image)
{
    const uint32_t chunk = 7U;

    CHECK(chboot_app_erase_slot1((uint32_t)image.len) == CHBOOT_OK);
    CHECK(chboot_app_write_slot1(0U, image.data, chunk) == CHBOOT_OK);
    CHECK(chboot_app_write_slot1(chunk, image.data + chunk, image.len - chunk) == CHBOOT_OK);
    CHECK(chboot_app_set_pending(false) == CHBOOT_OK);
}

static void test_anti_rollback(fixture_t newer, fixture_t older, fixture_t raw)
{
    const chboot_flash_ops_t *flash;
    uint32_t magic;

    chboot_sim_factory_reset();
    test_seed_primary(newer);
    stage(older);
    chboot_sim_reboot();
    CHECK(test_boot(0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_JUMPED);
    CHECK(test_boot_error == CHBOOT_ERR_ROLLBACK);
    test_assert_primary(raw, 2U);
    flash = test_flash(slot1_device);
    CHECK(flash->read(flash->ctx, CHBOOT_SLOT1_OFFSET + CHBOOT_SLOT1_SIZE -
                      CHBOOT_TRAILER_MAGIC_OFF_FROM_END, &magic, sizeof(magic)) == CHBOOT_OK);
    CHECK(magic == chboot_flash_erased_word(flash));
}

static void prepare_upgrade(fixture_t v1, fixture_t v2)
{
    chboot_sim_factory_reset();
    test_seed_primary(v1);
    stage(v2);
    chboot_sim_reboot();
}

static uint32_t boot_trial(fixture_t v2_raw)
{
    CHECK(test_boot(0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_JUMPED);
    test_assert_jump();
    CHECK(chboot_sim_get_stats()->jump_wdg_active);
    CHECK(!chboot_app_is_confirmed());
    CHECK(chboot_app_erase_slot1(1U) == CHBOOT_ERR_STATE);
    CHECK(chboot_app_write_slot1(0U, v2_raw.data, 1U) == CHBOOT_ERR_STATE);
    CHECK(chboot_app_set_pending(false) == CHBOOT_ERR_STATE);
    test_assert_primary(v2_raw, 2U);
    return chboot_sim_get_stats()->op_counter;
}

static void confirm_trial(fixture_t v2_raw)
{
    uint32_t ops;

    CHECK(chboot_app_confirm() == CHBOOT_OK && chboot_app_is_confirmed());
    ops = chboot_sim_get_stats()->op_counter;
    CHECK(chboot_app_confirm() == CHBOOT_OK);
    CHECK(chboot_sim_get_stats()->op_counter == ops);
    chboot_sim_reboot();
    CHECK(test_boot(0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_JUMPED);
    test_assert_jump();
    CHECK(chboot_app_is_confirmed());
    test_assert_primary(v2_raw, 2U);
}

static void test_mixed_dfu(fixture_t v1, fixture_t container, fixture_t v2_raw)
{
    const size_t chunk = CHBOOT_HEADER_SIZE - 1U;

    test_context("mixed DFU", CHBOOT_SIM_CUT_BEFORE, 0U);
    chboot_sim_factory_reset();
    test_seed_primary(v1);
    CHECK(chboot_dfu_begin((uint32_t)container.len) == CHBOOT_OK);
    CHECK(chboot_dfu_write(container.data, chunk) == CHBOOT_OK);
    CHECK(chboot_dfu_write(container.data + chunk, container.len - chunk) == CHBOOT_OK);
    CHECK(chboot_dfu_finish() == CHBOOT_OK);
    CHECK(chboot_sim_get_stats()->spi_op_count != 0U);
    chboot_sim_reboot();
    (void)boot_trial(v2_raw);
    confirm_trial(v2_raw);
}

static void test_all_cuts(fixture_t v1, fixture_t v2, fixture_t v1_raw, fixture_t v2_raw)
{
    uint32_t counts[2];
    unsigned revert;
    size_t mode;
    uint32_t op;

    prepare_upgrade(v1, v2);
    counts[0] = boot_trial(v2_raw);
    CHECK((chboot_sim_get_stats()->spi_op_count != 0U) == (slot1_device == CHBOOT_FLASH_DEV_EXT_SPI));
    confirm_trial(v2_raw);

    prepare_upgrade(v1, v2);
    (void)boot_trial(v2_raw);
    chboot_sim_reboot();
    CHECK(test_boot(0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_JUMPED);
    test_assert_jump();
    CHECK(chboot_app_is_confirmed());
    test_assert_primary(v1_raw, 1U);
    counts[1] = chboot_sim_get_stats()->op_counter;
    CHECK((chboot_sim_get_stats()->spi_op_count != 0U) == (slot1_device == CHBOOT_FLASH_DEV_EXT_SPI));
    CHECK(counts[0] > 1U && counts[1] != 0U);

    for (revert = 0; revert < 2U; ++revert) {
        for (mode = 0; mode < TEST_CUT_MODE_COUNT; ++mode) {
            chboot_sim_cut_mode_t cut_mode = test_cut_modes[mode];

            for (op = 1U; op <= counts[revert]; ++op) {
                /* Once the trial marker is durable, a reset triggers revert. */
                bool arm_trial = revert == 0U && op == counts[0];
                bool rolled_back = revert != 0U || (arm_trial && cut_mode == CHBOOT_SIM_CUT_AFTER);

                test_context(revert ? "revert" : (arm_trial ? "trial marker" : "swap"),
                             cut_mode, op);
                prepare_upgrade(v1, v2);
                if (revert) {
                    (void)boot_trial(v2_raw);
                    chboot_sim_reboot();
                }
                test_assert_cut(test_boot(op, cut_mode), op);
                chboot_sim_reboot();
                CHECK(test_boot(0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_JUMPED);
                test_assert_jump();
                CHECK(chboot_app_is_confirmed() == rolled_back);
                test_assert_primary(rolled_back ? v1_raw : v2_raw, rolled_back ? 1U : 2U);
            }
        }
    }
    test_context(NULL, CHBOOT_SIM_CUT_BEFORE, 0U);
    printf("SWAP: %" PRIu32 " operation indices plus trial marker. "
           "REVERT: %" PRIu32 " operation indices. Cut modes: %d.\n",
           counts[0] - 1U, counts[1], TEST_CUT_MODE_COUNT);
}

int main(int argc, char **argv)
{
    fixture_t v1;
    fixture_t v2;
    fixture_t v1_raw;
    fixture_t v2_raw;

    CHECK(argc == 2);
    v1 = test_load(argv[1], "v1.img");
    v2 = test_load(argv[1], "v2.img");
    v1_raw = test_load(argv[1], "v1.raw");
    v2_raw = test_load(argv[1], "v2.raw");

    test_context("NOR", CHBOOT_SIM_CUT_BEFORE, 0U);
    test_nor_physics();
    test_context("P-256 affine point", CHBOOT_SIM_CUT_BEFORE, 0U);
    test_p256_zero_x();
    if (slot1_device == CHBOOT_FLASH_DEV_EXT_SPI) {
        fixture_t container = test_load(argv[1], "v2.chb");

        test_context("mixed erase patterns", CHBOOT_SIM_CUT_BEFORE, 0U);
        chboot_sim_set_internal_erased_word(TEST_CODEFLASH_ERASED_WORD);
        test_assert_erased_word(CHBOOT_FLASH_DEV_INTERNAL, CHBOOT_SLOT0_OFFSET,
                                TEST_CODEFLASH_ERASED_WORD);
        test_assert_erased_word(CHBOOT_FLASH_DEV_INTERNAL, CHBOOT_SCRATCH_OFFSET,
                                TEST_CODEFLASH_ERASED_WORD);
        test_assert_erased_word(CHBOOT_FLASH_DEV_INTERNAL, CHBOOT_SCRATCH_OFFSET + CHBOOT_FLASH_SECTOR_SIZE,
                                TEST_CODEFLASH_ERASED_WORD);
        test_assert_erased_word(slot1_device, CHBOOT_SLOT1_OFFSET, UINT32_MAX);
        test_mixed_dfu(v1, container, v2_raw);
        test_unload(container);
    }
    test_context("cold boot", CHBOOT_SIM_CUT_BEFORE, 0U);
    test_cold_boot(v1, v1_raw);
    test_context("image verification", CHBOOT_SIM_CUT_BEFORE, 0U);
    test_invalid_images(v1);
    test_context("security counter", CHBOOT_SIM_CUT_BEFORE, 0U);
    test_anti_rollback(v2, v1, v2_raw);
    test_context("swap baseline", CHBOOT_SIM_CUT_BEFORE, 0U);
    test_all_cuts(v1, v2, v1_raw, v2_raw);

    if (slot1_device == CHBOOT_FLASH_DEV_INTERNAL) {
        chboot_sim_set_internal_erased_word(TEST_CODEFLASH_ERASED_WORD);
        test_context("scrambled CodeFlash", CHBOOT_SIM_CUT_BEFORE, 0U);
        test_anti_rollback(v2, v1, v2_raw);
        test_all_cuts(v1, v2, v1_raw, v2_raw);
    }

    test_unload(v2_raw);
    test_unload(v1_raw);
    test_unload(v2);
    test_unload(v1);
    return 0;
}
