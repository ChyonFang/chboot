#include "test_support.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "chboot_dfu_sink.h"
#include "ext_swap.h"

#define EXT_DEV CHBOOT_FLASH_DEV_EXT_SPI
#define CHUNK_CHECK 32U
#define JOURNAL_CELL 16U
#define CHECKPOINT_OPS 7U

static uint8_t slot1[CHBOOT_SLOT1_SIZE];
static uint8_t forward_slot1[CHBOOT_SLOT1_SIZE];
static uint8_t reverted_slot1[CHBOOT_SLOT1_SIZE];

static void read_slot1(void)
{
    const chboot_flash_ops_t *flash = test_flash(EXT_DEV);

    CHECK(flash->read(flash->ctx, CHBOOT_SLOT1_OFFSET, slot1, sizeof(slot1)) == CHBOOT_OK);
}

static void reject_bytes(const void *pattern, size_t len)
{
    const uint8_t *bytes = pattern;
    const uint8_t *p = slot1;
    const uint8_t *last = slot1 + sizeof(slot1) - len;

    while (p <= last) {
        p = memchr(p, bytes[0], (size_t)(last - p) + 1U);
        if (p == NULL) {
            return;
        }
        CHECK(memcmp(p, pattern, len) != 0);
        ++p;
    }
}

static void scan_slot1(fixture_t old, fixture_t update)
{
    static const uint32_t magic = CHBOOT_IMAGE_MAGIC;

    read_slot1();
    reject_bytes("CHBT", 4U);
    reject_bytes(&magic, sizeof(magic));
    reject_bytes(g_chboot_enc_key, 16U);
    reject_bytes(g_chboot_enc_key, sizeof(g_chboot_enc_key));
    reject_bytes(old.data, CHUNK_CHECK);
    reject_bytes(update.data, CHUNK_CHECK);
}

static void reject_payload(fixture_t raw)
{
    CHECK(raw.len >= CHUNK_CHECK);
    for (size_t pos = 0U; pos + CHUNK_CHECK <= raw.len; pos += CHUNK_CHECK) {
        reject_bytes(raw.data + pos, CHUNK_CHECK);
    }
    reject_bytes(raw.data + raw.len - CHUNK_CHECK, CHUNK_CHECK);
}

static void expect_slot1(const uint8_t expected[CHBOOT_SLOT1_SIZE])
{
    read_slot1();
    CHECK(memcmp(slot1, expected, sizeof(slot1)) == 0);
}

static void expect_erased(void)
{
    for (size_t i = 0U; i < sizeof(slot1); ++i) {
        CHECK(slot1[i] == 0xFFU);
    }
}

static void test_seek(void)
{
    static const uint8_t key[16] = {0xCAU, 0xFEU};
    static const uint8_t zeros[CHBOOT_SIM_SECTOR_SIZE + 19U];
    chboot_aes_ctr_ctx_t ctx;
    uint8_t iv[16];
    uint8_t stream[sizeof(zeros)];
    uint8_t span[19];

    memset(iv, 0xFF, sizeof(iv));
    chboot_aes128_ctr_init(&ctx, key, iv);
    chboot_aes128_ctr_crypt(&ctx, zeros, stream, sizeof(stream));
    chboot_aes128_ctr_seek(&ctx, iv, CHBOOT_SIM_SECTOR_SIZE);
    chboot_aes128_ctr_crypt(&ctx, zeros, span, sizeof(span));
    CHECK(memcmp(stream + CHBOOT_SIM_SECTOR_SIZE, span, sizeof(span)) == 0);
    chboot_aes128_ctr_seek(&ctx, iv, 13U);
    chboot_aes128_ctr_crypt(&ctx, zeros, span, sizeof(span));
    CHECK(memcmp(stream + 13U, span, sizeof(span)) == 0);
    chboot_aes128_ctr_seek(&ctx, iv, 0U);
    chboot_aes128_ctr_crypt(&ctx, zeros, span, sizeof(span));
    CHECK(memcmp(stream, span, sizeof(span)) == 0);
}

static void verify_slot1(fixture_t raw, uint8_t version, uint8_t material[32])
{
    static const char domain[] = "CHBoot ext swap key v1";
    const chboot_flash_ops_t *flash = test_flash(EXT_DEV);
    chboot_image_header_t hdr;
    chboot_sha256_ctx_t sha;
    chboot_aes_ctr_ctx_t aes;
    uint8_t nonce[CHBOOT_EXT_NONCE_SIZE];
    uint8_t uid[8];
    uint8_t ciphertext[CHBOOT_HEADER_SIZE];

    CHECK(chboot_verify_slot_image(EXT_DEV, CHBOOT_SLOT1_OFFSET, CHBOOT_SLOT1_SIZE, &hdr) == CHBOOT_OK);
    CHECK(hdr.version.major == version && hdr.raw_size == raw.len && hdr.flags ==
          (CHBOOT_IMG_FLAG_HAS_CRC32 | CHBOOT_IMG_FLAG_HAS_SHA256 | CHBOOT_IMG_FLAG_SIGNED_ECDSA));
    CHECK(chboot_ext_read_nonce(flash, CHBOOT_SLOT1_OFFSET + CHBOOT_SLOT1_SIZE, nonce) == CHBOOT_OK);
    CHECK(chboot_port_get_device_uid(uid) == CHBOOT_OK);
    chboot_sha256_init(&sha);
    chboot_sha256_update(&sha, domain, sizeof(domain) - 1U);
    chboot_sha256_update(&sha, g_chboot_enc_key, sizeof(g_chboot_enc_key));
    chboot_sha256_update(&sha, uid, sizeof(uid));
    chboot_sha256_update(&sha, nonce, sizeof(nonce));
    chboot_sha256_final(&sha, material);
    reject_bytes(material, 16U);
    chboot_aes128_ctr_init(&aes, material, material + 16U);
    chboot_aes128_ctr_crypt(&aes, (const uint8_t *)&hdr, ciphertext, sizeof(hdr));
    CHECK(memcmp(slot1, ciphertext, sizeof(hdr)) == 0);
    for (size_t pos = 0U; pos < raw.len; pos += sizeof(ciphertext)) {
        const size_t len = raw.len - pos < sizeof(ciphertext) ? raw.len - pos : sizeof(ciphertext);

        chboot_aes128_ctr_crypt(&aes, raw.data + pos, ciphertext, len);
        CHECK(memcmp(slot1 + CHBOOT_HEADER_SIZE + pos, ciphertext, len) == 0);
    }
}

static void test_uid(void)
{
    uint8_t uid[8];
    uint8_t other[8];

    CHECK(chboot_port_get_device_uid(uid) == CHBOOT_OK);
    memcpy(other, uid, sizeof(other));
    other[7] ^= 1U;
    chboot_sim_set_device_uid(other);
    chboot_sim_reboot();
    CHECK(chboot_verify_slot_image(EXT_DEV, CHBOOT_SLOT1_OFFSET, CHBOOT_SLOT1_SIZE, NULL) != CHBOOT_OK);
    chboot_sim_set_device_uid(uid);
    chboot_sim_reboot();
    CHECK(chboot_verify_slot_image(EXT_DEV, CHBOOT_SLOT1_OFFSET, CHBOOT_SLOT1_SIZE, NULL) == CHBOOT_OK);
}

static void stage(fixture_t image)
{
    const size_t chunk = 397U;

    CHECK(chboot_dfu_begin((uint32_t)image.len) == CHBOOT_OK);
    for (size_t pos = 0; pos < image.len; pos += chunk) {
        size_t n = image.len - pos < chunk ? image.len - pos : chunk;

        CHECK(chboot_dfu_write(image.data + pos, n) == CHBOOT_OK);
    }
    CHECK(chboot_dfu_finish() == CHBOOT_OK);
}

static boot_result_t cut_stage(fixture_t image, chboot_sim_cut_mode_t mode, uint32_t op)
{
    jmp_buf power;

    if (setjmp(power) != 0) {
        chboot_sim_arm_power_loss(0U, NULL);
        return BOOT_CUT;
    }
    chboot_sim_set_cut_mode(mode);
    chboot_sim_arm_power_loss(op, &power);
    stage(image);
    chboot_sim_arm_power_loss(0U, NULL);
    return BOOT_RETURNED;
}

static void setup(fixture_t primary)
{
    chboot_dfu_abort();
    chboot_sim_factory_reset();
    test_seed_primary(primary);
    chboot_sim_reboot();
}

static void check_boot(fixture_t raw, uint8_t version, bool confirmed)
{
    CHECK(test_boot(0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_JUMPED);
    test_assert_jump();
    CHECK(test_boot_error == CHBOOT_OK);
    CHECK(chboot_sim_get_stats()->jump_wdg_active);
    CHECK(chboot_app_is_confirmed() == confirmed);
    test_assert_primary(raw, version);
}

static void cover_stage_cuts(fixture_t primary, fixture_t image, fixture_t old, fixture_t update, uint32_t ops)
{
    for (size_t i = 0U; i < TEST_CUT_MODE_COUNT; ++i) {
        chboot_sim_cut_mode_t mode = test_cut_modes[i];

        for (uint32_t op = 1U; op <= ops; ++op) {
            uint32_t magic;

            test_context("encrypted staging", mode, op);
            setup(primary);
            test_assert_cut(cut_stage(image, mode, op), op);
            chboot_sim_reboot();
            scan_slot1(old, update);
            memcpy(&magic, slot1 + CHBOOT_SLOT1_SIZE - CHBOOT_TRAILER_MAGIC_OFF_FROM_END, sizeof(magic));
            if (magic != CHBOOT_TRAILER_MAGIC) {
                check_boot(old, 1U, true);
                stage(image);
                chboot_sim_reboot();
            }
            check_boot(update, 2U, false);
            expect_slot1(forward_slot1);
        }
    }
}

static void cover_exchange_cuts(fixture_t primary, fixture_t image, fixture_t old, fixture_t update,
                                 uint32_t ops, bool revert)
{
    for (size_t i = 0U; i < TEST_CUT_MODE_COUNT; ++i) {
        chboot_sim_cut_mode_t mode = test_cut_modes[i];

        for (uint32_t op = 1U; op <= ops; ++op) {
            const bool old_boot = revert || (op == ops && mode == CHBOOT_SIM_CUT_AFTER);

            test_context(revert ? "encrypted rollback" : "encrypted forward swap", mode, op);
            setup(primary);
            stage(image);
            chboot_sim_reboot();
            if (revert) {
                check_boot(update, 2U, false);
                chboot_sim_reboot();
            }
            test_assert_cut(test_boot(op, mode), op);
            chboot_sim_reboot();
            scan_slot1(old, update);
            check_boot(old_boot ? old : update, old_boot ? 1U : 2U, old_boot);
            expect_slot1(old_boot ? reverted_slot1 : forward_slot1);
        }
    }
}

static void cover_compaction_cuts(fixture_t primary, fixture_t image, fixture_t update)
{
    const uint32_t end = CHBOOT_SLOT0_OFFSET + CHBOOT_SLOT0_SIZE;
    const uint32_t first_unused = end - CHBOOT_FLASH_SECTOR_SIZE + 6U * JOURNAL_CELL;
    const uint32_t limit = end - CHBOOT_TRAILER_TRIAL_BOOT_OFF_FROM_END - JOURNAL_CELL;
    const uint8_t torn[JOURNAL_CELL] = {0};

    for (size_t i = 0U; i < TEST_CUT_MODE_COUNT; ++i) {
        chboot_sim_cut_mode_t mode = test_cut_modes[i];

        for (uint32_t op = 1U; op <= CHECKPOINT_OPS; ++op) {
            const chboot_flash_ops_t *flash;

            test_context("encrypted journal compaction", mode, op);
            setup(primary);
            stage(image);
            chboot_sim_reboot();
            test_assert_cut(test_boot(CHECKPOINT_OPS + 1U, CHBOOT_SIM_CUT_BEFORE), CHECKPOINT_OPS + 1U);
            chboot_sim_reboot();
            flash = test_flash(CHBOOT_FLASH_DEV_INTERNAL);
            for (uint32_t at = first_unused; at < limit; at += JOURNAL_CELL) {
                CHECK(flash->write(flash->ctx, at, torn, sizeof(torn)) == CHBOOT_OK);
            }
            chboot_sim_reboot();
            test_assert_cut(test_boot(op, mode), op);
            chboot_sim_reboot();
            check_boot(update, 2U, false);
            expect_slot1(forward_slot1);
        }
    }
}

int main(int argc, char **argv)
{
    fixture_t primary;
    fixture_t image;
    fixture_t old;
    fixture_t update;
    uint8_t incoming[32];
    uint8_t outgoing[32];
    uint8_t reverted[32];
    uint32_t stage_ops;
    uint32_t forward_ops;
    uint32_t reverse_ops;

    CHECK(argc == 2);
    primary = test_load(argv[1], "v1.img");
    image = test_load(argv[1], "v2.chb");
    old = test_load(argv[1], "v1.raw");
    update = test_load(argv[1], "v2.raw");
    test_seek();

    chboot_sim_set_internal_erased_word(TEST_CODEFLASH_ERASED_WORD);
    test_assert_erased_word(CHBOOT_FLASH_DEV_INTERNAL, CHBOOT_SLOT0_OFFSET, TEST_CODEFLASH_ERASED_WORD);
    test_assert_erased_word(CHBOOT_FLASH_DEV_INTERNAL, CHBOOT_SCRATCH_OFFSET, TEST_CODEFLASH_ERASED_WORD);
    test_assert_erased_word(EXT_DEV, CHBOOT_SLOT1_OFFSET, UINT32_MAX);
    setup(primary);
    CHECK(chboot_app_erase_slot1(1U) == CHBOOT_ERR_UNSUPPORTED);
    CHECK(chboot_app_write_slot1(0U, primary.data, primary.len) == CHBOOT_ERR_UNSUPPORTED);
    CHECK(chboot_app_set_pending(false) == CHBOOT_ERR_UNSUPPORTED);
    stage(image);
    stage_ops = chboot_sim_get_stats()->op_counter;
    scan_slot1(old, update);
    reject_payload(old);
    reject_payload(update);
    verify_slot1(update, 2U, incoming);
    test_uid();

    check_boot(update, 2U, false);
    forward_ops = chboot_sim_get_stats()->op_counter;
    CHECK(chboot_app_write_slot1(0U, primary.data, primary.len) == CHBOOT_ERR_STATE);
    scan_slot1(old, update);
    reject_payload(old);
    reject_payload(update);
    verify_slot1(old, 1U, outgoing);
    CHECK(memcmp(incoming, outgoing, 16U) != 0);
    reject_bytes(incoming, 16U);
    memcpy(forward_slot1, slot1, sizeof(slot1));
    CHECK(chboot_app_confirm() == CHBOOT_OK && chboot_app_is_confirmed());
    chboot_sim_reboot();
    check_boot(update, 2U, true);
    CHECK(chboot_sim_get_stats()->op_counter == 0U);
    expect_slot1(forward_slot1);

    setup(primary);
    stage(image);
    chboot_sim_reboot();
    check_boot(update, 2U, false);
    chboot_sim_reboot();
    check_boot(old, 1U, true);
    reverse_ops = chboot_sim_get_stats()->op_counter;
    scan_slot1(old, update);
    reject_payload(old);
    reject_payload(update);
    verify_slot1(update, 2U, reverted);
    CHECK(memcmp(reverted, incoming, 16U) != 0 && memcmp(reverted, outgoing, 16U) != 0);
    reject_bytes(incoming, 16U);
    reject_bytes(outgoing, 16U);
    memcpy(reverted_slot1, slot1, sizeof(slot1));
    chboot_sim_reboot();
    check_boot(old, 1U, true);
    CHECK(chboot_sim_get_stats()->op_counter == 0U);
    expect_slot1(reverted_slot1);

    chboot_sim_factory_reset();
    stage(image);
    chboot_sim_reboot();
    check_boot(update, 2U, true);
    scan_slot1(old, update);
    expect_erased();

    CHECK(stage_ops > 0U && forward_ops > CHECKPOINT_OPS && reverse_ops > CHECKPOINT_OPS);
    cover_stage_cuts(primary, image, old, update, stage_ops);
    cover_exchange_cuts(primary, image, old, update, forward_ops, false);
    cover_exchange_cuts(primary, image, old, update, reverse_ops, true);
    cover_compaction_cuts(primary, image, update);
    printf("EXT-SWAP: staging %" PRIu32 ", forward %" PRIu32 ", rollback %" PRIu32
           ", compaction %u operation indices across %u cut modes.\n",
           stage_ops, forward_ops, reverse_ops, CHECKPOINT_OPS, TEST_CUT_MODE_COUNT);
    test_unload(update);
    test_unload(old);
    test_unload(image);
    test_unload(primary);
    return 0;
}
