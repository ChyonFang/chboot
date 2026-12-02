#ifndef CHBOOT_COMPRESS_H
#define CHBOOT_COMPRESS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __has_include
#if __has_include("chboot_config.h")
#include "chboot_config.h"
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define CHBOOT_LZ4_BLOCK_SIZE 4096u
#define CHBOOT_LZMA_PROB_COUNT 7990u

/* The callback consumes the span before returning. A nonzero result aborts. */
typedef int (*chboot_decomp_emit_fn)(const uint8_t *raw_chunk, size_t len, void *user_ctx);

typedef struct {
    chboot_decomp_emit_fn emit_cb;
    void *user_ctx;
    uint32_t total_raw_size;
    uint32_t total_emitted;
    uint16_t comp_left;
    uint16_t raw_len;
    uint16_t block_pos;
    uint16_t run_len;
    uint16_t match_offset;
    uint8_t header[8];
    uint8_t header_len;
    uint8_t phase;
    uint8_t match_code;
    uint8_t block_out[CHBOOT_LZ4_BLOCK_SIZE];
} chboot_lz4_ctx_t;

void chboot_lz4_init(chboot_lz4_ctx_t *ctx, chboot_decomp_emit_fn emit_cb, void *user_ctx);
int chboot_lz4_feed(chboot_lz4_ctx_t *ctx, const uint8_t *in, size_t in_len);
int chboot_lz4_finish(chboot_lz4_ctx_t *ctx);

typedef struct {
    chboot_decomp_emit_fn emit_cb;
    void *user_ctx;
    uint8_t *dict_buf;
    size_t dict_cap;
    size_t dict_size;
    size_t dict_pos;
    size_t emit_pos;
    uint64_t uncompressed_size;
    uint64_t total_emitted;
    uint32_t range;
    uint32_t code;
    uint32_t rep[4];
    uint8_t state;
    uint8_t lc;
    uint8_t lp_mask;
    uint8_t pb_mask;
    uint8_t phase;
    uint8_t input_pos;
    uint8_t input_size;
    uint8_t input[64];
    uint16_t probs[CHBOOT_LZMA_PROB_COUNT];
} chboot_lzma_ctx_t;

/* The header selects the dictionary size, with a 4096-byte minimum. */
int chboot_lzma_init(chboot_lzma_ctx_t *ctx, uint8_t *dict_buf, size_t dict_cap,
                     chboot_decomp_emit_fn emit_cb, void *user_ctx);
int chboot_lzma_feed(chboot_lzma_ctx_t *ctx, const uint8_t *in, size_t in_len);
int chboot_lzma_finish(chboot_lzma_ctx_t *ctx);

#ifdef __cplusplus
}
#endif

#endif
