#include "chboot_compress_internal.h"

#include <string.h>

enum {
    LZ4_FRAME_HEADER,
    LZ4_BLOCK_HEADER,
    LZ4_RAW,
    LZ4_TOKEN,
    LZ4_LITERAL_LENGTH,
    LZ4_LITERALS,
    LZ4_OFFSET_LOW,
    LZ4_OFFSET_HIGH,
    LZ4_MATCH_LENGTH,
    LZ4_DONE,
    LZ4_FAILED
};

static uint16_t read_le16(const uint8_t *data)
{
    return (uint16_t)(data[0] | ((uint16_t)data[1] << 8));
}

static int lz4_complete_block(chboot_lz4_ctx_t *ctx)
{
    if (ctx->block_pos != ctx->raw_len
        || ctx->emit_cb(ctx->block_out, ctx->raw_len, ctx->user_ctx) != 0) {
        return DECOMP_ERR_STREAM;
    }
    ctx->total_emitted += ctx->raw_len;
    ctx->phase = LZ4_BLOCK_HEADER;
    return 0;
}

static int lz4_header(chboot_lz4_ctx_t *ctx)
{
    ctx->header_len = 0u;
    if (ctx->phase == LZ4_FRAME_HEADER) {
        if (read_le32(ctx->header) != 0x345a4c43u) {
            return DECOMP_ERR_STREAM;
        }
        ctx->total_raw_size = read_le32(ctx->header + 4u);
        ctx->phase = LZ4_BLOCK_HEADER;
        return 0;
    }

    const uint16_t length_flags = read_le16(ctx->header);
    const uint16_t raw_len = read_le16(ctx->header + 2u);
    if (length_flags == 0u && raw_len == 0u) {
        ctx->phase = LZ4_DONE;
        return ctx->total_emitted == ctx->total_raw_size ? 0 : DECOMP_ERR_STREAM;
    }

    const uint16_t comp_len = length_flags & 0x7fffu;
    const int is_raw = (length_flags & 0x8000u) != 0u;
    if (raw_len == 0u || raw_len > sizeof(ctx->block_out) || comp_len == 0u
        || raw_len > ctx->total_raw_size - ctx->total_emitted
        || (is_raw && comp_len != raw_len)) {
        return DECOMP_ERR_STREAM;
    }

    ctx->comp_left = comp_len;
    ctx->raw_len = raw_len;
    ctx->block_pos = 0u;
    ctx->run_len = raw_len;
    ctx->phase = is_raw ? LZ4_RAW : LZ4_TOKEN;
    return 0;
}

static int lz4_after_literals(chboot_lz4_ctx_t *ctx)
{
    if (ctx->comp_left == 0u) {
        return lz4_complete_block(ctx);
    }
    if (ctx->comp_left < 2u) {
        return DECOMP_ERR_STREAM;
    }
    ctx->phase = LZ4_OFFSET_LOW;
    return 0;
}

static int lz4_literals(chboot_lz4_ctx_t *ctx)
{
    if (ctx->run_len > ctx->comp_left || ctx->run_len > ctx->raw_len - ctx->block_pos) {
        return DECOMP_ERR_STREAM;
    }
    if (ctx->run_len == 0u) {
        return lz4_after_literals(ctx);
    }
    ctx->phase = LZ4_LITERALS;
    return 0;
}

static int lz4_match(chboot_lz4_ctx_t *ctx)
{
    if (ctx->run_len > ctx->raw_len - ctx->block_pos || ctx->comp_left == 0u) {
        return DECOMP_ERR_STREAM;
    }

    size_t source = (size_t)ctx->block_pos - ctx->match_offset;
    const size_t end = (size_t)ctx->block_pos + ctx->run_len;
    while (ctx->block_pos < end) {
        ctx->block_out[ctx->block_pos++] = ctx->block_out[source++];
    }
    ctx->phase = LZ4_TOKEN;
    return 0;
}

static int lz4_sequence_byte(chboot_lz4_ctx_t *ctx, uint8_t byte)
{
    --ctx->comp_left;
    switch (ctx->phase) {
    case LZ4_TOKEN:
        ctx->match_code = byte & 15u;
        ctx->run_len = byte >> 4;
        if (ctx->run_len == 15u) {
            ctx->phase = LZ4_LITERAL_LENGTH;
            return 0;
        }
        return lz4_literals(ctx);

    case LZ4_OFFSET_LOW:
        ctx->match_offset = byte;
        ctx->phase = LZ4_OFFSET_HIGH;
        return 0;

    case LZ4_OFFSET_HIGH:
        ctx->match_offset |= (uint16_t)((uint16_t)byte << 8);
        if (ctx->match_offset == 0u || ctx->match_offset > ctx->block_pos) {
            return DECOMP_ERR_STREAM;
        }
        ctx->run_len = 4u + ctx->match_code;
        if (ctx->match_code == 15u) {
            ctx->phase = LZ4_MATCH_LENGTH;
            return 0;
        }
        return lz4_match(ctx);

    case LZ4_LITERAL_LENGTH:
    case LZ4_MATCH_LENGTH:
        if ((unsigned int)ctx->run_len + byte > (unsigned int)(ctx->raw_len - ctx->block_pos)) {
            return DECOMP_ERR_STREAM;
        }
        ctx->run_len += byte;
        if (byte == 255u) {
            return 0;
        }
        return ctx->phase == LZ4_LITERAL_LENGTH ? lz4_literals(ctx) : lz4_match(ctx);

    default:
        return DECOMP_ERR_STREAM;
    }
}

void chboot_lz4_init(chboot_lz4_ctx_t *ctx, chboot_decomp_emit_fn emit_cb, void *user_ctx)
{
    if (ctx != NULL) {
        memset(ctx, 0, offsetof(chboot_lz4_ctx_t, block_out));
        ctx->emit_cb = emit_cb;
        ctx->user_ctx = user_ctx;
    }
}

int chboot_lz4_feed(chboot_lz4_ctx_t *ctx, const uint8_t *in, size_t in_len)
{
    if (ctx == NULL || ctx->emit_cb == NULL || (in == NULL && in_len != 0u)) {
        return DECOMP_ERR_PARAM;
    }
    if (ctx->phase == LZ4_FAILED) {
        return DECOMP_ERR_STREAM;
    }

    while (in_len != 0u) {
        size_t chunk = 1u;
        int result = 0;
        if (ctx->phase == LZ4_FRAME_HEADER || ctx->phase == LZ4_BLOCK_HEADER) {
            const size_t header_size = ctx->phase == LZ4_FRAME_HEADER ? 8u : 4u;
            const size_t needed = header_size - ctx->header_len;
            chunk = in_len < needed ? in_len : needed;
            memcpy(ctx->header + ctx->header_len, in, chunk);
            ctx->header_len = (uint8_t)(ctx->header_len + chunk);
            if (ctx->header_len == header_size) {
                result = lz4_header(ctx);
            }
        } else if (ctx->phase == LZ4_RAW || ctx->phase == LZ4_LITERALS) {
            chunk = in_len < ctx->run_len ? in_len : ctx->run_len;
            memcpy(ctx->block_out + ctx->block_pos, in, chunk);
            ctx->block_pos = (uint16_t)(ctx->block_pos + chunk);
            ctx->comp_left = (uint16_t)(ctx->comp_left - chunk);
            ctx->run_len = (uint16_t)(ctx->run_len - chunk);
            if (ctx->run_len == 0u) {
                result = lz4_after_literals(ctx);
            }
        } else if (ctx->comp_left != 0u) {
            result = lz4_sequence_byte(ctx, *in);
            if (ctx->comp_left == 0u && ctx->phase != LZ4_BLOCK_HEADER) {
                result = DECOMP_ERR_STREAM;
            }
        } else {
            result = DECOMP_ERR_STREAM;
        }

        if (result != 0) {
            ctx->phase = LZ4_FAILED;
            return DECOMP_ERR_STREAM;
        }
        in += chunk;
        in_len -= chunk;
    }
    return 0;
}

int chboot_lz4_finish(chboot_lz4_ctx_t *ctx)
{
    if (ctx == NULL || ctx->emit_cb == NULL) {
        return DECOMP_ERR_PARAM;
    }
    if (ctx->phase != LZ4_DONE) {
        ctx->phase = LZ4_FAILED;
        return DECOMP_ERR_STREAM;
    }
    return 0;
}
