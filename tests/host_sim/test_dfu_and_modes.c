#include "test_support.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "chboot_crypto.h"
#include "chboot_dfu_sink.h"
#include "chboot_uf2.h"

static void check_v2(fixture_t expected)
{
    test_assert_jump();
    CHECK(test_boot_error == CHBOOT_OK);
    CHECK(chboot_app_is_confirmed());
    test_assert_primary(expected, 2U);
}

#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_OVERWRITE

static const int slot1_device = CHBOOT_SLOT1_MEDIUM == CHBOOT_MEDIUM_EXT_SPI ?
                                CHBOOT_FLASH_DEV_EXT_SPI : CHBOOT_FLASH_DEV_INTERNAL;
static uint8_t staged_slot1[CHBOOT_SLOT1_SIZE];
static uint8_t slot1[CHBOOT_SLOT1_SIZE];

static void prepare_overwrite(fixture_t old, fixture_t container)
{
    static const uint8_t stale[16] = {0x50U, 0xB6U, 0x39U, 0x7CU};
    const chboot_flash_ops_t *secondary = test_flash(slot1_device);
    const uint32_t chunk = 511U;
    const uint32_t stale_at = CHBOOT_SLOT1_SIZE - 2U * secondary->sector_size;
    uint32_t ops;

    chboot_sim_factory_reset();
    test_seed_primary(old);
    CHECK(container.len > chunk);
    CHECK(chboot_app_erase_slot1((uint32_t)container.len) == CHBOOT_OK);
    CHECK(chboot_app_write_slot1(0U, container.data, chunk) == CHBOOT_OK);
    CHECK(chboot_app_write_slot1(chunk, container.data + chunk, container.len - chunk) == CHBOOT_OK);
    CHECK(container.len <= stale_at);
    test_write(secondary, CHBOOT_SLOT1_OFFSET + stale_at, stale, sizeof(stale));
    CHECK((chboot_sim_get_stats()->spi_op_count != 0U) == (slot1_device == CHBOOT_FLASH_DEV_EXT_SPI));
    CHECK(chboot_app_set_pending(true) == CHBOOT_OK);
    ops = chboot_sim_get_stats()->op_counter;
    CHECK(chboot_app_set_pending(true) == CHBOOT_OK);
    CHECK(chboot_sim_get_stats()->op_counter == ops);
    CHECK(chboot_verify_container_image(slot1_device, CHBOOT_SLOT1_OFFSET,
                                       CHBOOT_SLOT1_SIZE, NULL) == CHBOOT_OK);
    chboot_sim_reboot();
}

static void read_slot1(uint8_t data[CHBOOT_SLOT1_SIZE])
{
    const chboot_flash_ops_t *flash = test_flash(slot1_device);

    CHECK(flash->read(flash->ctx, CHBOOT_SLOT1_OFFSET, data, CHBOOT_SLOT1_SIZE) == CHBOOT_OK);
}

static void check_installed(fixture_t expected)
{
    const chboot_flash_ops_t *primary = test_flash(CHBOOT_FLASH_DEV_INTERNAL);
    const chboot_flash_ops_t *secondary = test_flash(slot1_device);
    const uint32_t tail = CHBOOT_SLOT0_OFFSET + CHBOOT_HEADER_SIZE + (uint32_t)expected.len;
    const uint32_t erased_word = chboot_flash_erased_word(secondary);
    uint8_t value;

    check_v2(expected);
    read_slot1(slot1);
    for (size_t pos = 0U; pos < sizeof(slot1); ++pos) {
        CHECK(slot1[pos] == (uint8_t)(erased_word >> (8U * (pos & 3U))));
    }
    CHECK(tail % primary->write_align != 0U);
    CHECK(primary->read(primary->ctx, tail, &value, sizeof(value)) == CHBOOT_OK);
    CHECK(value == (uint8_t)(chboot_flash_erased_word(primary) >> (8U * (tail & 3U))));
}

static void test_overwrite(fixture_t old, fixture_t container, fixture_t expected)
{
    const uint32_t sectors = CHBOOT_SLOT1_SIZE / test_flash(slot1_device)->sector_size;
    const char *medium = slot1_device == CHBOOT_FLASH_DEV_EXT_SPI ? "W25Qxx SPI" : "internal";
#if CHBOOT_ENCRYPT_MODE == CHBOOT_ENC_ECIES_P256
    const char *pipeline = "ECIES-P256 + LZMA";
#else
    const char *pipeline = "PSK + CLZ4";
#endif
    chboot_image_header_t hdr;
    const chboot_sim_stats_t *stats;
    size_t i;
    uint32_t op;
    uint32_t ops;
    uint32_t spi_ops;
    uint32_t first_erase;

    CHECK(container.len > sizeof(hdr));
    memcpy(&hdr, container.data, sizeof(hdr));
    CHECK((hdr.flags & CHBOOT_IMG_FLAG_CONTAINER) != 0U);
#if CHBOOT_ENCRYPT_MODE == CHBOOT_ENC_ECIES_P256
    CHECK((hdr.flags & CHBOOT_IMG_FLAG_ENCRYPTED_ECIES) != 0U);
    CHECK((hdr.flags & CHBOOT_IMG_FLAG_COMPRESSED_LZMA) != 0U);
#else
    CHECK((hdr.flags & CHBOOT_IMG_FLAG_ENCRYPTED_PSK) != 0U);
    CHECK((hdr.flags & CHBOOT_IMG_FLAG_COMPRESSED_LZ4) != 0U);
#endif

    test_context("overwrite baseline", CHBOOT_SIM_CUT_BEFORE, 0U);
    prepare_overwrite(old, container);
    read_slot1(staged_slot1);
    CHECK(test_boot(0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_JUMPED);
    check_installed(expected);
    stats = chboot_sim_get_stats();
    ops = stats->op_counter;
    spi_ops = stats->spi_op_count;
    CHECK(stats->internal_op_count != 0U && stats->internal_op_count + spi_ops == ops);
    CHECK(spi_ops == (slot1_device == CHBOOT_FLASH_DEV_EXT_SPI ? sectors : 0U));
    CHECK(ops > sectors);
    /* The sector erases precede the final cleanup flag. */
    first_erase = ops - sectors;

    for (i = 0; i < TEST_CUT_MODE_COUNT; ++i) {
        chboot_sim_cut_mode_t mode = test_cut_modes[i];

        for (op = 1U; op <= ops; ++op) {
            test_context("overwrite", mode, op);
            prepare_overwrite(old, container);
            test_assert_cut(test_boot(op, mode), op);
            chboot_sim_reboot();
            if (op < first_erase || (op == first_erase && mode == CHBOOT_SIM_CUT_BEFORE)) {
                read_slot1(slot1);
                CHECK(memcmp(slot1, staged_slot1, sizeof(slot1)) == 0);
            }
            CHECK(test_boot(0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_JUMPED);
            check_installed(expected);
        }
    }
    printf("OVERWRITE (%s, %s): %" PRIu32 " operation indices (%" PRIu32 " internal, %" PRIu32
           " SPI), %d cut modes.\n", medium, pipeline, ops, ops - spi_ops, spi_ops,
           TEST_CUT_MODE_COUNT);
}

#elif CHBOOT_UPGRADE_MODE == CHBOOT_MODE_SINGLE

#include "template_custom.h"

typedef struct {
    fixture_t image;
    unsigned polls;
} transfer_t;

static int transfer_poll(const chboot_link_ops_t *link, void *ctx)
{
    transfer_t *transfer = ctx;
    const size_t prefix = CHBOOT_HEADER_SIZE / 2U;

    (void)link;
    if (++transfer->polls == 1U) {
        CHECK(chboot_dfu_begin((uint32_t)transfer->image.len) == CHBOOT_OK);
        CHECK(chboot_dfu_write(transfer->image.data, prefix) == CHBOOT_OK);
        return 1;
    }
    if (transfer->polls == 2U) {
        return 0;
    }
    CHECK(chboot_dfu_get_written_offset() == prefix);
    CHECK(chboot_dfu_write(transfer->image.data + prefix, transfer->image.len - prefix) == CHBOOT_OK);
    CHECK(chboot_dfu_finish() == CHBOOT_OK);
    return 2;
}

static int framing_recv(void *ctx, uint8_t *data, size_t max_len, uint32_t timeout_ms)
{
    static const uint8_t header[] = { 2U, 1U, 1U };
    unsigned *reads = ctx;

    (void)timeout_ms;
    if (++*reads != 1U) {
        return CHBOOT_ERR_IO;
    }
    CHECK(max_len == sizeof(header));
    memcpy(data, header, sizeof(header));
    return sizeof(header);
}

static int framing_send(void *ctx, const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    (void)ctx;
    (void)timeout_ms;
    CHECK(len == 2U && data[0] == 0x82U && data[1] == (uint8_t)CHBOOT_ERR_SIZE);
    return (int)len;
}

static void test_framing_isolation(fixture_t old, fixture_t container, fixture_t expected)
{
    transfer_t transfer = { .image = container };
    unsigned reads = 0U;
    const chboot_proto_ops_t owner = { .poll = transfer_poll, .proto_ctx = &transfer };
    const chboot_link_ops_t damaged = {
        .max_mtu = 32U, .send = framing_send, .recv = framing_recv, .ctx = &reads
    };

    test_context("DFU channel isolation", CHBOOT_SIM_CUT_BEFORE, 0U);
    chboot_sim_factory_reset();
    test_seed_primary(old);
    CHECK(chboot_channel_bind(chboot_sim_get_loopback_link(), &owner) == CHBOOT_OK);
    CHECK(chboot_channel_bind(&damaged, &g_chboot_user_framed_proto) == CHBOOT_OK);
    CHECK(chboot_dfu_run(10U) == CHBOOT_OK);
    CHECK(reads == 2U && test_boot_error == CHBOOT_ERR_IO);
    CHECK(chboot_app_is_confirmed());
    test_assert_primary(expected, 2U);
}

enum {
    PROTO_COMPLETE = 2,
    DFU_PING = 0x01,
    DFU_BEGIN = 0x02,
    DFU_DATA = 0x03,
    DFU_WIN_SYNC = 0x04,
    DFU_SYNC_OFFSET = 0x05,
    DFU_FINISH = 0x06,
    DFU_REBOOT = 0x07,
    DFU_ABORT = 0x08,
    DFU_INFO = 0x09,
    DFU_INFO_SIZE = 36,
    DFU_OVERHEAD = 8,
    DFU_CHUNK = 511,
    DFU_DATA_PREFIX = 5,
    DFU_WINDOW_PIECES = 4,
    YM_SOH = 0x01,
    YM_STX = 0x02,
    YM_EOT = 0x04,
    YM_ACK = 0x06,
    YM_NAK = 0x15,
    YM_CRC_REQUEST = 'C',
    YM_SHORT = 128,
    YM_LONG = 1024
};

typedef struct {
    uint8_t request[DFU_OVERHEAD + DFU_DATA_PREFIX + 1024U];
    uint8_t reply[DFU_OVERHEAD + 1U + DFU_INFO_SIZE];
    size_t request_len;
    size_t reply_len;
} exchange_t;

static struct {
    exchange_t exchanges[128];
    size_t count;
    size_t sent;
    uint8_t greeting;
} script;

static exchange_t *new_exchange(void)
{
    exchange_t *exchange;

    CHECK(script.count < sizeof(script.exchanges) / sizeof(script.exchanges[0]));
    exchange = &script.exchanges[script.count++];
    exchange->reply_len = 0U;
    return exchange;
}

static void check_reply(void)
{
    const exchange_t *exchange = script.sent == 0U ? NULL : &script.exchanges[script.sent - 1U];
    const uint8_t *expected = exchange == NULL ? &script.greeting : exchange->reply;
    size_t expected_len = exchange == NULL ? (size_t)(script.greeting != 0U) : exchange->reply_len;
    uint8_t received[sizeof(script.exchanges[0].reply) + 1U];
    size_t len = chboot_sim_link_read(received, sizeof(received));
    size_t i;

    if (len != expected_len) {
        fprintf(stderr, "Exchange %zu: got %zu reply bytes, expected %zu.\n",
                script.sent, len, expected_len);
        CHECK(len == expected_len);
    }
    for (i = 0; i < len; ++i) {
        if (received[i] != expected[i]) {
            fprintf(stderr, "Exchange %zu, reply byte %zu: got 0x%02X, expected 0x%02X.\n",
                    script.sent, i, (unsigned)received[i], (unsigned)expected[i]);
            CHECK(received[i] == expected[i]);
        }
    }
}

static void feed_request(void)
{
    const exchange_t *exchange;

    check_reply();
    CHECK(script.sent < script.count);
    exchange = &script.exchanges[script.sent++];
    CHECK(chboot_sim_link_write(exchange->request, exchange->request_len) == exchange->request_len);
}

static uint16_t wire_crc16(uint16_t crc, const uint8_t *data, size_t len)
{
    size_t i;
    unsigned bit;

    for (i = 0; i < len; ++i) {
        crc ^= (uint16_t)data[i] << 8;
        for (bit = 0; bit < 8U; ++bit) {
            crc = (uint16_t)((crc << 1) ^ ((crc & 0x8000U) != 0U ? 0x1021U : 0U));
        }
    }
    return crc;
}

static void put_le32(uint8_t *out, uint32_t word)
{
    unsigned i;

    for (i = 0; i < 4U; ++i) {
        out[i] = (uint8_t)(word >> (8U * i));
    }
}

static size_t dfu_frame(uint8_t *out, uint8_t seq, uint8_t cmd, const uint8_t *data, size_t len)
{
    uint16_t crc;

    out[0] = 0x55U;
    out[1] = 0xAAU;
    out[2] = seq;
    out[3] = cmd;
    out[4] = (uint8_t)len;
    out[5] = (uint8_t)(len >> 8);
    if (len != 0U) {
        memcpy(out + 6U, data, len);
    }
    crc = wire_crc16(0xFFFFU, out + 2U, len + 4U);
    out[6U + len] = (uint8_t)crc;
    out[7U + len] = (uint8_t)(crc >> 8);
    return DFU_OVERHEAD + len;
}

static void dfu_command(uint8_t cmd, const uint8_t *data, size_t len, const uint32_t *result)
{
    exchange_t *exchange = new_exchange();
    uint8_t seq = (uint8_t)script.count;
    uint8_t reply[9] = { CHBOOT_OK };
    size_t reply_len = 1U;

    CHECK(len <= sizeof(exchange->request) - DFU_OVERHEAD);
    exchange->request_len = dfu_frame(exchange->request, seq, cmd, data, len);
    if (cmd != DFU_DATA) {
        if (result != NULL) {
            put_le32(reply + 1U, result[0]);
            put_le32(reply + 5U, result[1]);
            reply_len = sizeof(reply);
        }
        exchange->reply_len = dfu_frame(exchange->reply, seq, cmd | 0x80U, reply, reply_len);
    }
}

static void dfu_sync(uint8_t cmd, uint32_t first, uint32_t second)
{
    const uint32_t result[] = { first, second };

    dfu_command(cmd, NULL, 0U, result);
}

static uint32_t dfu_data(fixture_t container, uint32_t offset, uint8_t index)
{
    uint8_t packet[DFU_CHUNK + DFU_DATA_PREFIX];
    size_t len = container.len - offset;

    if (len > DFU_CHUNK) {
        len = DFU_CHUNK;
    }
    put_le32(packet, offset);
    packet[4] = index;
    memcpy(packet + DFU_DATA_PREFIX, container.data + offset, len);
    dfu_command(DFU_DATA, packet, len + DFU_DATA_PREFIX, NULL);
    return offset + (uint32_t)len;
}

static void build_dfu_script(fixture_t container)
{
    uint8_t size[4];
    uint32_t offset;
    uint32_t crc;
    uint8_t index;

    CHECK(container.len > 3U * DFU_CHUNK && container.len <= UINT32_MAX);
    script.count = 0U;
    script.greeting = 0U;
    put_le32(size, (uint32_t)container.len);
    dfu_command(DFU_PING, NULL, 0U, NULL);
    dfu_sync(DFU_SYNC_OFFSET, 0U, 0U);
    dfu_command(DFU_BEGIN, size, sizeof(size), NULL);

    /* Buffer block 2 before the header is complete and retransmit block 1. */
    (void)dfu_data(container, 2U * DFU_CHUNK, 2U);
    offset = dfu_data(container, 0U, 0U);
    crc = chboot_crc32(container.data, offset);
    dfu_sync(DFU_WIN_SYNC, 0x05U, offset);
    dfu_sync(DFU_SYNC_OFFSET, offset, crc);
    dfu_command(DFU_BEGIN, size, sizeof(size), NULL);
    dfu_sync(DFU_SYNC_OFFSET, offset, crc);
    (void)dfu_data(container, offset, 1U);
    offset = 3U * DFU_CHUNK;
    dfu_sync(DFU_WIN_SYNC, 0x07U, offset);

    while (offset < container.len) {
        for (index = 0U; index < DFU_WINDOW_PIECES && offset < container.len; ++index) {
            offset = dfu_data(container, offset, index);
        }
        dfu_sync(DFU_WIN_SYNC, (UINT32_C(1) << index) - 1U, offset);
    }
    dfu_sync(DFU_SYNC_OFFSET, offset, chboot_crc32(container.data, container.len));
    dfu_command(DFU_FINISH, NULL, 0U, NULL);
    dfu_command(DFU_REBOOT, NULL, 0U, NULL);
}

static void ymodem_reply(exchange_t *exchange, uint8_t control, bool request_crc)
{
    exchange->reply[0] = control;
    exchange->reply[1] = YM_CRC_REQUEST;
    exchange->reply_len = request_crc ? 2U : 1U;
}

static void ymodem_block(uint8_t number, size_t span, const uint8_t *data, size_t len,
                         bool request_crc)
{
    exchange_t *exchange = new_exchange();
    uint8_t *frame = exchange->request;
    uint16_t crc;

    CHECK((span == YM_SHORT || span == YM_LONG) && len <= span);
    frame[0] = span == YM_SHORT ? YM_SOH : YM_STX;
    frame[1] = number;
    frame[2] = (uint8_t)~number;
    memcpy(frame + 3U, data, len);
    memset(frame + 3U + len, 0x1AU, span - len);
    crc = wire_crc16(0U, frame + 3U, span);
    frame[span + 3U] = (uint8_t)(crc >> 8);
    frame[span + 4U] = (uint8_t)crc;
    exchange->request_len = span + 5U;
    ymodem_reply(exchange, YM_ACK, request_crc);
}

static void ymodem_eot(uint8_t reply, bool request_crc)
{
    exchange_t *exchange = new_exchange();

    exchange->request[0] = YM_EOT;
    exchange->request_len = 1U;
    ymodem_reply(exchange, reply, request_crc);
}

static void build_ymodem_script(fixture_t container)
{
    const char name[] = "update.chb";
    uint8_t header[YM_SHORT] = { 0 };
    uint8_t number = 1U;
    size_t offset = 0U;
    const size_t size_field = sizeof(header) - sizeof(name);
    int count;

    script.count = 0U;
    script.greeting = YM_CRC_REQUEST;
    memcpy(header, name, sizeof(name));
    count = snprintf((char *)header + sizeof(name), size_field, "%zu", container.len);
    CHECK(count > 0 && (size_t)count < size_field);
    ymodem_block(0U, YM_SHORT, header, sizeof(header), true);
    while (offset < container.len) {
        size_t len = container.len - offset;
        size_t span = number == 1U || len <= YM_SHORT ? YM_SHORT : YM_LONG;

        if (len > span) {
            len = span;
        }
        ymodem_block(number, span, container.data + offset, len, false);
        ++number;
        offset += len;
    }
    ymodem_eot(YM_NAK, false);
    ymodem_eot(YM_ACK, true);
    memset(header, 0, sizeof(header));
    ymodem_block(0U, YM_SHORT, header, sizeof(header), false);
}

static boot_result_t run_transfer(const chboot_proto_ops_t *proto, uint32_t op,
                                  chboot_sim_cut_mode_t mode)
{
    boot_result_t result;

    script.sent = 0U;
    result = test_boot_with_dfu(op, mode, proto, feed_request);
    if (result == BOOT_JUMPED) {
        CHECK(script.sent == script.count);
        check_reply();
    }
    return result;
}

static void prepare_single(fixture_t old)
{
    chboot_sim_factory_reset();
    test_seed_primary(old);
    chboot_app_reboot_to_dfu(CHBOOT_CHANNEL_CUSTOM);
    chboot_sim_reboot();
}

static int delayed_ymodem_send(void *ctx, const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (len == 1U && data[0] == YM_ACK) {
        chboot_port_delay_ms(13500U);
    }
    return chboot_sim_get_loopback_link()->send(ctx, data, len, timeout_ms);
}

static void check_paced_script(fixture_t old, const chboot_proto_ops_t *proto,
                               uint8_t channel, size_t mtu)
{
    chboot_link_ops_t link = *chboot_sim_get_loopback_link();
    void *ctx = proto->proto_ctx;
    int ret = 0;

    chboot_sim_factory_reset();
    test_seed_primary(old);
    link.channel = channel;
    link.max_mtu = mtu;
    if (proto == &g_chboot_proto_ymodem) {
        link.send = delayed_ymodem_send;
    }
    CHECK(link.init(link.ctx) == CHBOOT_OK);
    CHECK(proto->init(&link, ctx) == CHBOOT_OK);
    script.sent = 0U;
    CHECK(proto->poll(&link, ctx) == CHBOOT_OK);
    while (script.sent < script.count) {
        const exchange_t *exchange = &script.exchanges[script.sent];
        const uint32_t before = chboot_dfu_get_written_offset();
        const uint32_t flash_ops = chboot_sim_get_stats()->op_counter;
        size_t i;

        feed_request();
        for (i = 0U; i < exchange->request_len; i += link.max_mtu) {
            ret = proto->poll(&link, ctx);
            CHECK(ret > 0);
        }
        if (proto == &g_chboot_proto_dfu && exchange->request[3] == DFU_DATA) {
            CHECK(chboot_dfu_get_written_offset() == before);
            CHECK(chboot_sim_get_stats()->op_counter == flash_ops);
        }
    }
    CHECK(ret == PROTO_COMPLETE);
    check_reply();
    proto->reset(ctx);
    link.deinit(link.ctx);
}

static void test_dfu_info_and_idle_reboot(fixture_t old)
{
    const uint32_t layout[] = {
        CHBOOT_PRODUCT_ID, CHBOOT_BOOT_OFFSET, CHBOOT_BOOT_SIZE,
        CHBOOT_SLOT0_OFFSET, CHBOOT_SLOT0_SIZE, CHBOOT_SLOT1_OFFSET, CHBOOT_SLOT1_SIZE,
        CHBOOT_SCRATCH_OFFSET, CHBOOT_SCRATCH_SIZE
    };
    const uint8_t busy[] = {(uint8_t)(int8_t)CHBOOT_ERR_STATE};
    uint8_t info[1U + DFU_INFO_SIZE] = {CHBOOT_OK};
    uint8_t total[4];
    exchange_t *exchange;
    size_t i;

    test_context("DFU info and idle reboot", CHBOOT_SIM_CUT_BEFORE, 0U);
    prepare_single(old);
    script.count = 0U;
    script.greeting = 0U;
    CHECK(sizeof(layout) == DFU_INFO_SIZE);
    for (i = 0U; i < sizeof(layout) / sizeof(layout[0]); ++i) {
        put_le32(info + 1U + sizeof(layout[0]) * i, layout[i]);
    }
    dfu_command(DFU_INFO, NULL, 0U, NULL);
    exchange = &script.exchanges[script.count - 1U];
    exchange->reply_len = dfu_frame(exchange->reply, (uint8_t)script.count,
                                    DFU_INFO | 0x80U, info, sizeof(info));

    put_le32(total, CHBOOT_HEADER_SIZE + 1U);
    dfu_command(DFU_BEGIN, total, sizeof(total), NULL);
    dfu_command(DFU_REBOOT, NULL, 0U, NULL);
    exchange = &script.exchanges[script.count - 1U];
    exchange->reply_len = dfu_frame(exchange->reply, (uint8_t)script.count,
                                    DFU_REBOOT | 0x80U, busy, sizeof(busy));
    dfu_command(DFU_ABORT, NULL, 0U, NULL);
    dfu_command(DFU_REBOOT, NULL, 0U, NULL);
    CHECK(run_transfer(&g_chboot_proto_dfu, 0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_JUMPED);
    CHECK(chboot_app_is_confirmed());
    test_assert_primary((fixture_t){old.data + CHBOOT_HEADER_SIZE, old.len - CHBOOT_HEADER_SIZE}, 1U);
}

static void check_single_cuts(const chboot_proto_ops_t *proto, fixture_t old, fixture_t expected)
{
    fixture_t old_raw;
    uint32_t ops;
    uint32_t op;
    uint32_t recoveries = 0U;
    bool recovered_header = false;
    size_t i;

    CHECK(old.len > CHBOOT_HEADER_SIZE);
    old_raw = (fixture_t){old.data + CHBOOT_HEADER_SIZE, old.len - CHBOOT_HEADER_SIZE};
    test_context(proto->name, CHBOOT_SIM_CUT_BEFORE, 0U);
    prepare_single(old);
    CHECK(run_transfer(proto, 0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_JUMPED);
    check_v2(expected);
    ops = chboot_sim_get_stats()->op_counter;
    CHECK(ops > 2U && chboot_sim_get_stats()->internal_op_count == ops);
    chboot_sim_reboot();
    CHECK(test_boot(0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_JUMPED);
    check_v2(expected);

    for (i = 0; i < TEST_CUT_MODE_COUNT; ++i) {
        chboot_sim_cut_mode_t mode = test_cut_modes[i];

        for (op = 1U; op <= ops; ++op) {
            chboot_image_header_t hdr;
            bool valid;
            bool confirmed;
            boot_result_t recovery;

            test_context(proto->name, mode, op);
            prepare_single(old);
            test_assert_cut(run_transfer(proto, op, mode), op);
            chboot_sim_reboot();
            CHECK(!chboot_port_read_dfu_request(NULL));
            valid = chboot_verify_slot_image(CHBOOT_FLASH_DEV_INTERNAL, CHBOOT_SLOT0_OFFSET,
                                             CHBOOT_SLOT0_SIZE, &hdr) == CHBOOT_OK;
            confirmed = chboot_app_is_confirmed();
            recovery = test_boot(0U, CHBOOT_SIM_CUT_BEFORE);
            if (valid && hdr.sec_cnt == 2U) {
                CHECK(recovery == BOOT_JUMPED);
                check_v2(expected);
                recovered_header |= !confirmed;
                continue;
            }
            if (valid) {
                CHECK(hdr.sec_cnt == 1U);
                CHECK(recovery == BOOT_JUMPED);
                test_assert_jump();
                CHECK(chboot_app_is_confirmed());
                test_assert_primary(old_raw, 1U);
                chboot_app_reboot_to_dfu(CHBOOT_CHANNEL_CUSTOM);
            } else {
                CHECK(recovery == BOOT_DFU);
                CHECK(!chboot_sim_get_stats()->jumped);
                ++recoveries;
            }
            chboot_sim_reboot();
            CHECK(run_transfer(proto, 0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_JUMPED);
            check_v2(expected);
        }
    }
    CHECK(recovered_header && recoveries != 0U);
    printf("SINGLE (%s): %" PRIu32 " operation indices, %d cut modes, %" PRIu32
           " automatic DFU recoveries.\n", proto->name, ops, TEST_CUT_MODE_COUNT, recoveries);
}

static void test_single(fixture_t old, fixture_t container, fixture_t expected)
{
    chboot_sim_factory_reset();
    CHECK(chboot_app_erase_slot1((uint32_t)container.len) == CHBOOT_ERR_UNSUPPORTED);
    CHECK(chboot_app_write_slot1(0U, container.data, container.len) == CHBOOT_ERR_UNSUPPORTED);
    CHECK(chboot_app_set_pending(false) == CHBOOT_ERR_UNSUPPORTED);

    build_dfu_script(container);
    test_context("UART DFU window", CHBOOT_SIM_CUT_BEFORE, 0U);
    check_paced_script(old, &g_chboot_proto_dfu, CHBOOT_CHANNEL_UART, 64U);
#if CHBOOT_TRANS_BLE_ENABLE
    test_context("BLE DFU window", CHBOOT_SIM_CUT_BEFORE, 0U);
    check_paced_script(old, &g_chboot_proto_dfu, CHBOOT_CHANNEL_BLE, 244U);
#endif
    check_single_cuts(&g_chboot_proto_dfu, old, expected);
    build_ymodem_script(container);
    test_context("UART YModem delayed ACK", CHBOOT_SIM_CUT_BEFORE, 0U);
    check_paced_script(old, &g_chboot_proto_ymodem, CHBOOT_CHANNEL_UART, 64U);
    check_single_cuts(&g_chboot_proto_ymodem, old, expected);
}

#else
#error Unsupported test configuration
#endif

static void check_stale_update(fixture_t older)
{
    const uint32_t writes = chboot_sim_get_stats()->op_counter;

    CHECK(chboot_dfu_begin((uint32_t)older.len) == CHBOOT_OK);
    CHECK(chboot_dfu_write(older.data, CHBOOT_HEADER_SIZE) == CHBOOT_ERR_ROLLBACK);
    CHECK(chboot_sim_get_stats()->op_counter == writes);
}

static void test_rollback_floor(fixture_t confirmed, fixture_t replacement, fixture_t older)
{
    uint32_t op;

    test_context("rollback floor before erase", CHBOOT_SIM_CUT_BEFORE, 0U);
    chboot_sim_factory_reset();
    test_seed_primary(confirmed);
    check_stale_update(older);

#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_SINGLE
    build_dfu_script(replacement);
#endif
    for (op = 1U; ; ++op) {
        test_context("rollback floor during install", CHBOOT_SIM_CUT_AFTER, op);
#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_OVERWRITE
        prepare_overwrite(confirmed, replacement);
        test_assert_cut(test_boot(op, CHBOOT_SIM_CUT_AFTER), op);
#else
        prepare_single(confirmed);
        test_assert_cut(run_transfer(&g_chboot_proto_dfu, op, CHBOOT_SIM_CUT_AFTER), op);
#endif
        chboot_sim_reboot();
        if (chboot_verify_slot_image(CHBOOT_FLASH_DEV_INTERNAL, CHBOOT_SLOT0_OFFSET,
                                     CHBOOT_SLOT0_SIZE, NULL) == CHBOOT_ERR_MAGIC) {
            break;
        }
    }
    chboot_dfu_reset_channels();
    chboot_dfu_abort();
    check_stale_update(older);

#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_OVERWRITE
    CHECK(chboot_app_erase_slot1((uint32_t)older.len) == CHBOOT_OK);
    CHECK(chboot_app_write_slot1(0U, older.data, older.len) == CHBOOT_OK);
    CHECK(chboot_app_set_pending(true) == CHBOOT_OK);
    chboot_sim_reboot();
    CHECK(test_boot(0U, CHBOOT_SIM_CUT_BEFORE) == BOOT_DFU);
    CHECK(test_boot_error == CHBOOT_ERR_ROLLBACK);
#endif
}

static void test_uf2_readback_disabled(fixture_t image)
{
    uint8_t sector[CHBOOT_UF2_SECTOR_SIZE];
    uint32_t root;

    test_context("UF2 readback", CHBOOT_SIM_CUT_BEFORE, 0U);
    chboot_sim_factory_reset();
    test_seed_primary(image);
    chboot_uf2_init();
    CHECK(chboot_uf2_read_sector(0U, sector) == CHBOOT_OK);
    root = (sector[14] | (uint32_t)sector[15] << 8) +
           sector[16] * (sector[22] | (uint32_t)sector[23] << 8);
    CHECK(chboot_uf2_read_sector(root, sector) == CHBOOT_OK);
    CHECK(memcmp(sector + 32U, "INFO_UF2TXT", 11U) == 0);
    CHECK(sector[96] == 0U);
}

int main(int argc, char **argv)
{
    fixture_t old;
    fixture_t container;
    fixture_t expected;
    fixture_t confirmed;
    fixture_t older;

    CHECK(argc == 2);
    old = test_load(argv[1], "v1.img");
    container = test_load(argv[1], "v2.chb");
    expected = test_load(argv[1], "v2.raw");
    confirmed = test_load(argv[1], "v2.img");
    older = test_load(argv[1], "v1.chb");
#if CHBOOT_UPGRADE_MODE == CHBOOT_MODE_OVERWRITE
    if (slot1_device == CHBOOT_FLASH_DEV_EXT_SPI) {
        test_context("mixed erase patterns", CHBOOT_SIM_CUT_BEFORE, 0U);
        chboot_sim_set_internal_erased_word(TEST_CODEFLASH_ERASED_WORD);
        test_assert_erased_word(CHBOOT_FLASH_DEV_INTERNAL, CHBOOT_SLOT0_OFFSET,
                                TEST_CODEFLASH_ERASED_WORD);
        test_assert_erased_word(slot1_device, CHBOOT_SLOT1_OFFSET, UINT32_MAX);
    }
    test_overwrite(old, container, expected);
#else
    test_dfu_info_and_idle_reboot(old);
    test_framing_isolation(old, container, expected);
    test_single(old, container, expected);
#endif
    test_rollback_floor(confirmed, container, older);
    test_uf2_readback_disabled(confirmed);
    test_unload(older);
    test_unload(confirmed);
    test_unload(expected);
    test_unload(container);
    test_unload(old);
    return 0;
}
