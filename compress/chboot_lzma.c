#include "chboot_compress_internal.h"

#include <string.h>

enum {
    LZMA_HEADER,
    LZMA_RANGE_INIT,
    LZMA_BODY,
    LZMA_DONE,
    LZMA_FAILED
};

enum {
    LZMA_STATES = 12,
    POS_STATES = 16,
    LEN_PROBS = 2 + 2 * POS_STATES * 8 + 256,
    IS_MATCH = 0,
    IS_REP = IS_MATCH + LZMA_STATES * POS_STATES,
    IS_REP_G0 = IS_REP + LZMA_STATES,
    IS_REP_G1 = IS_REP_G0 + LZMA_STATES,
    IS_REP_G2 = IS_REP_G1 + LZMA_STATES,
    IS_REP0_LONG = IS_REP_G2 + LZMA_STATES,
    POS_SLOT = IS_REP0_LONG + LZMA_STATES * POS_STATES,
    SPEC_POS = POS_SLOT + 4 * 64,
    ALIGN = SPEC_POS + 114,
    MATCH_LEN = ALIGN + 16,
    REP_LEN = MATCH_LEN + LEN_PROBS,
    LITERAL = REP_LEN + LEN_PROBS
};

typedef struct {
    const uint8_t *next;
    const uint8_t *end;
    uint32_t range;
    uint32_t code;
    int short_input;
} range_decoder_t;

static int normalize(range_decoder_t *rc)
{
    if (rc->range >= 0x01000000u) {
        return 1;
    }
    if (rc->next == rc->end) {
        rc->short_input = 1;
        return 0;
    }
    rc->range <<= 8;
    rc->code = (rc->code << 8) | *rc->next++;
    return 1;
}

static uint32_t range_bit(range_decoder_t *rc, uint16_t *prob)
{
    if (!normalize(rc)) {
        return 0u;
    }

    const uint32_t bound = (rc->range >> 11) * *prob;
    if (rc->code < bound) {
        rc->range = bound;
        *prob += (uint16_t)((2048u - *prob) >> 5);
        return 0u;
    }
    rc->range -= bound;
    rc->code -= bound;
    *prob -= (uint16_t)(*prob >> 5);
    return 1u;
}

static uint32_t direct_bits(range_decoder_t *rc, unsigned int width)
{
    uint32_t value = 0u;

    for (unsigned int i = 0u; i < width; ++i) {
        if (!normalize(rc)) {
            return 0u;
        }
        rc->range >>= 1;
        value <<= 1;
        if (rc->code >= rc->range) {
            rc->code -= rc->range;
            value |= 1u;
        }
    }
    return value;
}

static uint32_t tree_bits(range_decoder_t *rc, uint16_t *probs, unsigned int width)
{
    uint32_t node = 1u;

    for (unsigned int i = 0u; i < width; ++i) {
        node = (node << 1) | range_bit(rc, probs + node);
    }
    return node - (1u << width);
}

static uint32_t reverse_bits(range_decoder_t *rc, uint16_t *probs, unsigned int width)
{
    uint32_t node = 1u;
    uint32_t value = 0u;

    for (unsigned int i = 0u; i < width; ++i) {
        const uint32_t bit = range_bit(rc, probs + node);
        node = (node << 1) | bit;
        value |= bit << i;
    }
    return value;
}

static uint32_t match_length(range_decoder_t *rc, uint16_t *probs, unsigned int pos_state)
{
    if (range_bit(rc, probs) == 0u) {
        return 2u + tree_bits(rc, probs + 2u + 8u * pos_state, 3u);
    }
    if (range_bit(rc, probs + 1u) == 0u) {
        return 10u + tree_bits(rc, probs + 2u + 8u * (POS_STATES + pos_state), 3u);
    }
    return 18u + tree_bits(rc, probs + 2u + 16u * POS_STATES, 8u);
}

static uint32_t match_distance(range_decoder_t *rc, uint16_t *probs, uint32_t len)
{
    const uint32_t len_state = len < 6u ? len - 2u : 3u;
    const uint32_t slot = tree_bits(rc, probs + POS_SLOT + 64u * len_state, 6u);
    if (slot < 4u) {
        return slot;
    }

    const unsigned int bits = (unsigned int)(slot >> 1) - 1u;
    uint32_t distance = (2u | (slot & 1u)) << bits;
    if (slot < 14u) {
        return distance + reverse_bits(rc, probs + (SPEC_POS + distance - slot - 1u), bits);
    }
    distance += direct_bits(rc, bits - 4u) << 4;
    return distance + reverse_bits(rc, probs + ALIGN, 4u);
}

static uint64_t decoded_size(const chboot_lzma_ctx_t *ctx)
{
    return ctx->total_emitted + (ctx->dict_pos - ctx->emit_pos);
}

static int distance_valid(const chboot_lzma_ctx_t *ctx, uint32_t distance, uint64_t pos)
{
    return distance < ctx->dict_size && distance < pos;
}

static uint8_t dictionary_get(const chboot_lzma_ctx_t *ctx, uint32_t distance)
{
    const size_t back = (size_t)distance + 1u;
    const size_t index = back <= ctx->dict_pos ? ctx->dict_pos - back
                                             : ctx->dict_size - (back - ctx->dict_pos);
    return ctx->dict_buf[index];
}

static int emit_pending(chboot_lzma_ctx_t *ctx)
{
    const size_t len = ctx->dict_pos - ctx->emit_pos;
    if (len != 0u) {
        if (ctx->emit_cb(ctx->dict_buf + ctx->emit_pos, len, ctx->user_ctx) != 0) {
            return DECOMP_ERR_STREAM;
        }
        ctx->total_emitted += len;
        ctx->emit_pos = ctx->dict_pos;
    }
    return 0;
}

static int dictionary_put(chboot_lzma_ctx_t *ctx, uint8_t byte)
{
    ctx->dict_buf[ctx->dict_pos++] = byte;
    if (ctx->dict_pos == ctx->dict_size) {
        if (emit_pending(ctx) != 0) {
            return DECOMP_ERR_STREAM;
        }
        ctx->dict_pos = 0u;
        ctx->emit_pos = 0u;
    }
    return 0;
}

static int decode_literal(chboot_lzma_ctx_t *ctx, range_decoder_t *rc, uint64_t pos)
{
    const uint32_t prev = pos == 0u ? 0u : dictionary_get(ctx, 0u);
    const uint32_t context = (((uint32_t)pos & ctx->lp_mask) << ctx->lc)
                             | (prev >> (8u - ctx->lc));
    uint16_t *const probs = ctx->probs + LITERAL + 768u * context;
    uint32_t node = 1u;

    if (ctx->state >= 7u) {
        if (!distance_valid(ctx, ctx->rep[0], pos)) {
            return DECOMP_ERR_STREAM;
        }
        uint8_t match = dictionary_get(ctx, ctx->rep[0]);
        do {
            const uint32_t match_bit = (uint32_t)match >> 7;
            const uint32_t bit = range_bit(rc, probs + ((1u + match_bit) << 8) + node);
            node = (node << 1) | bit;
            match = (uint8_t)(match << 1);
            if (bit != match_bit) {
                break;
            }
        } while (node < 0x100u);
    }
    while (node < 0x100u) {
        node = (node << 1) | range_bit(rc, probs + node);
    }

    if (ctx->state < 4u) {
        ctx->state = 0u;
    } else if (ctx->state < 10u) {
        ctx->state -= 3u;
    } else {
        ctx->state -= 6u;
    }
    return (int)(node - 0x100u);
}

static uint32_t decode_match(chboot_lzma_ctx_t *ctx, range_decoder_t *rc,
                             unsigned int pos_state)
{
    const unsigned int state = ctx->state;
    uint16_t *const probs = ctx->probs;

    if (range_bit(rc, probs + IS_REP + state) == 0u) {
        const uint32_t len = match_length(rc, probs + MATCH_LEN, pos_state);
        const uint32_t distance = match_distance(rc, probs, len);
        ctx->rep[3] = ctx->rep[2];
        ctx->rep[2] = ctx->rep[1];
        ctx->rep[1] = ctx->rep[0];
        ctx->rep[0] = distance;
        ctx->state = state < 7u ? 7u : 10u;
        return len;
    }

    if (range_bit(rc, probs + IS_REP_G0 + state) == 0u) {
        if (range_bit(rc, probs + IS_REP0_LONG + state * POS_STATES + pos_state) == 0u) {
            ctx->state = state < 7u ? 9u : 11u;
            return 1u;
        }
    } else {
        unsigned int index = 1u;
        if (range_bit(rc, probs + IS_REP_G1 + state) != 0u) {
            index = range_bit(rc, probs + IS_REP_G2 + state) == 0u ? 2u : 3u;
        }
        const uint32_t distance = ctx->rep[index];
        while (index != 0u) {
            ctx->rep[index] = ctx->rep[index - 1u];
            --index;
        }
        ctx->rep[0] = distance;
    }

    ctx->state = state < 7u ? 8u : 11u;
    return match_length(rc, probs + REP_LEN, pos_state);
}

static int decode_packet(chboot_lzma_ctx_t *ctx)
{
    const uint64_t pos = decoded_size(ctx);
    const unsigned int pos_state = (unsigned int)pos & ctx->pb_mask;
    range_decoder_t rc = {
        ctx->input + ctx->input_pos, ctx->input + ctx->input_size,
        ctx->range, ctx->code, 0
    };
    const uint32_t is_match = range_bit(&rc, ctx->probs + IS_MATCH
                                      + ctx->state * POS_STATES + pos_state);
    uint32_t len = 1u;
    int literal = 0;

    if (is_match != 0u) {
        len = decode_match(ctx, &rc, pos_state);
    } else {
        literal = decode_literal(ctx, &rc, pos);
    }
    if (literal < 0 || rc.short_input || !normalize(&rc) || rc.code >= rc.range) {
        return DECOMP_ERR_STREAM;
    }

    ctx->code = rc.code;
    ctx->range = rc.range;
    ctx->input_pos = (uint8_t)(rc.next - ctx->input);

    const uint32_t distance = ctx->rep[0];
    if (is_match != 0u && distance == UINT32_MAX) {
        if (rc.code != 0u || (ctx->uncompressed_size != UINT64_MAX && pos != ctx->uncompressed_size)) {
            return DECOMP_ERR_STREAM;
        }
        ctx->phase = LZMA_DONE;
        return 0;
    }
    if (len > ctx->uncompressed_size - pos) {
        return DECOMP_ERR_STREAM;
    }
    if (is_match == 0u) {
        return dictionary_put(ctx, (uint8_t)literal);
    }
    if (!distance_valid(ctx, distance, pos)) {
        return DECOMP_ERR_STREAM;
    }
    while (len != 0u) {
        if (dictionary_put(ctx, dictionary_get(ctx, distance)) != 0) {
            return DECOMP_ERR_STREAM;
        }
        --len;
    }
    return 0;
}

static int read_header(chboot_lzma_ctx_t *ctx)
{
    const uint8_t *const header = ctx->input + ctx->input_pos;
    const unsigned int props = header[0];
    const unsigned int lc = props % 9u;
    const unsigned int lp = (props / 9u) % 5u;
    const unsigned int pb = props / 45u;
    uint32_t dict_size = read_le32(header + 1u);

    if (pb > 4u || lc + lp > 3u) {
        return DECOMP_ERR_STREAM;
    }
    if (dict_size < 4096u) {
        dict_size = 4096u;
    }
    if (dict_size > ctx->dict_cap) {
        return DECOMP_ERR_STREAM;
    }

    ctx->dict_size = (size_t)dict_size;
    ctx->uncompressed_size = read_le32(header + 5u) | ((uint64_t)read_le32(header + 9u) << 32);
    ctx->lc = (uint8_t)lc;
    ctx->lp_mask = (uint8_t)((1u << lp) - 1u);
    ctx->pb_mask = (uint8_t)((1u << pb) - 1u);

    const size_t count = LITERAL + (768u << (lc + lp));
    for (size_t i = 0u; i < count; ++i) {
        ctx->probs[i] = 1024u;
    }
    ctx->input_pos += 13u;
    ctx->phase = LZMA_RANGE_INIT;
    return 0;
}

static unsigned int input_available(const chboot_lzma_ctx_t *ctx)
{
    return (unsigned int)ctx->input_size - ctx->input_pos;
}

static int decode_available(chboot_lzma_ctx_t *ctx, int finish)
{
    if (ctx->phase == LZMA_HEADER) {
        if (input_available(ctx) < 13u) {
            return finish ? DECOMP_ERR_STREAM : 0;
        }
        if (read_header(ctx) != 0) {
            return DECOMP_ERR_STREAM;
        }
    }
    if (ctx->phase == LZMA_RANGE_INIT) {
        if (input_available(ctx) < 5u) {
            return finish ? DECOMP_ERR_STREAM : 0;
        }
        const uint8_t *const init = ctx->input + ctx->input_pos;
        ctx->range = UINT32_MAX;
        ctx->code = ((uint32_t)init[1] << 24) | ((uint32_t)init[2] << 16)
                    | ((uint32_t)init[3] << 8) | init[4];
        if (init[0] != 0u || ctx->code == ctx->range) {
            return DECOMP_ERR_STREAM;
        }
        ctx->input_pos += 5u;
        ctx->phase = LZMA_BODY;
    }

    while (ctx->phase == LZMA_BODY) {
        if (ctx->uncompressed_size != UINT64_MAX && decoded_size(ctx) == ctx->uncompressed_size
            && ctx->code == 0u) {
            ctx->phase = LZMA_DONE;
            break;
        }
        /* A symbol needs at most 23 probability bits and 26 direct bits. */
        if (!finish && input_available(ctx) < 32u) {
            break;
        }
        if (decode_packet(ctx) != 0) {
            return DECOMP_ERR_STREAM;
        }
    }
    return ctx->phase == LZMA_DONE && input_available(ctx) != 0u ? DECOMP_ERR_STREAM : 0;
}

int chboot_lzma_init(chboot_lzma_ctx_t *ctx, uint8_t *dict_buf, size_t dict_cap,
                     chboot_decomp_emit_fn emit_cb, void *user_ctx)
{
    if (ctx == NULL || dict_buf == NULL || dict_cap == 0u || emit_cb == NULL) {
        return DECOMP_ERR_PARAM;
    }

    memset(ctx, 0, offsetof(chboot_lzma_ctx_t, input));
    ctx->emit_cb = emit_cb;
    ctx->user_ctx = user_ctx;
    ctx->dict_buf = dict_buf;
    ctx->dict_cap = dict_cap;
    return 0;
}

int chboot_lzma_feed(chboot_lzma_ctx_t *ctx, const uint8_t *in, size_t in_len)
{
    if (ctx == NULL || ctx->emit_cb == NULL || (in == NULL && in_len != 0u)) {
        return DECOMP_ERR_PARAM;
    }
    if (ctx->phase == LZMA_FAILED) {
        return DECOMP_ERR_STREAM;
    }

    while (in_len != 0u) {
        if (ctx->phase == LZMA_DONE) {
            ctx->phase = LZMA_FAILED;
            return DECOMP_ERR_STREAM;
        }
        if (ctx->input_size == sizeof(ctx->input)) {
            const unsigned int remaining = input_available(ctx);
            memmove(ctx->input, ctx->input + ctx->input_pos, remaining);
            ctx->input_size = (uint8_t)remaining;
            ctx->input_pos = 0u;
        }

        const size_t space = sizeof(ctx->input) - ctx->input_size;
        const size_t chunk = in_len < space ? in_len : space;
        memcpy(ctx->input + ctx->input_size, in, chunk);
        ctx->input_size = (uint8_t)(ctx->input_size + chunk);
        in += chunk;
        in_len -= chunk;

        if (decode_available(ctx, 0) != 0) {
            ctx->phase = LZMA_FAILED;
            return DECOMP_ERR_STREAM;
        }
    }
    if (emit_pending(ctx) != 0) {
        ctx->phase = LZMA_FAILED;
        return DECOMP_ERR_STREAM;
    }
    return 0;
}

int chboot_lzma_finish(chboot_lzma_ctx_t *ctx)
{
    if (ctx == NULL || ctx->emit_cb == NULL) {
        return DECOMP_ERR_PARAM;
    }
    if (ctx->phase == LZMA_FAILED || decode_available(ctx, 1) != 0 || emit_pending(ctx) != 0) {
        ctx->phase = LZMA_FAILED;
        return DECOMP_ERR_STREAM;
    }
    return 0;
}
