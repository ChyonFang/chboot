#include "chboot_crypto_internal.h"

#include <string.h>

static const uint32_t round_constant[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t rotr(uint32_t x, unsigned int n)
{
    return (x >> n) | (x << (32u - n));
}

static void sha256_transform(chboot_sha256_ctx_t *ctx, const uint8_t block[64])
{
    uint32_t schedule[16];
    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];
    uint32_t e = ctx->state[4];
    uint32_t f = ctx->state[5];
    uint32_t g = ctx->state[6];
    uint32_t h = ctx->state[7];

    for (unsigned int i = 0u; i < 64u; ++i) {
        const unsigned int index = i & 15u;
        if (i < 16u) {
            schedule[index] = read_be32(block + 4u * i);
        } else {
            const uint32_t x = schedule[(i + 1u) & 15u];
            const uint32_t y = schedule[(i + 14u) & 15u];
            const uint32_t s0 = rotr(x, 7u) ^ rotr(x, 18u) ^ (x >> 3);
            const uint32_t s1 = rotr(y, 17u) ^ rotr(y, 19u) ^ (y >> 10);
            schedule[index] += s0 + schedule[(i + 9u) & 15u] + s1;
        }

        const uint32_t sum1 = rotr(e, 6u) ^ rotr(e, 11u) ^ rotr(e, 25u);
        const uint32_t choose = (e & f) ^ (~e & g);
        const uint32_t t1 = h + sum1 + choose + round_constant[i] + schedule[index];
        const uint32_t sum0 = rotr(a, 2u) ^ rotr(a, 13u) ^ rotr(a, 22u);
        const uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + sum0 + majority;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

void chboot_sha256_init(chboot_sha256_ctx_t *ctx)
{
    static const uint32_t initial_state[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };

    memcpy(ctx->state, initial_state, sizeof(initial_state));
    ctx->bitcount = 0u;
}

void chboot_sha256_update(chboot_sha256_ctx_t *ctx, const void *data, size_t len)
{
    const uint8_t *input = data;
    const size_t block_size = sizeof(ctx->buffer);
    const size_t offset = (size_t)(ctx->bitcount >> 3) & (block_size - 1u);

    if (len == 0u) {
        return;
    }
    ctx->bitcount += (uint64_t)len << 3;

    if (offset != 0u) {
        const size_t available = block_size - offset;
        if (len < available) {
            memcpy(ctx->buffer + offset, input, len);
            return;
        }
        memcpy(ctx->buffer + offset, input, available);
        sha256_transform(ctx, ctx->buffer);
        input += available;
        len -= available;
    }
    while (len >= block_size) {
        sha256_transform(ctx, input);
        input += block_size;
        len -= block_size;
    }
    if (len != 0u) {
        memcpy(ctx->buffer, input, len);
    }
}

void chboot_sha256_final(chboot_sha256_ctx_t *ctx, uint8_t digest[32])
{
    size_t offset = (size_t)(ctx->bitcount >> 3) & 63u;

    ctx->buffer[offset++] = 0x80u;
    if (offset > 56u) {
        memset(ctx->buffer + offset, 0, sizeof(ctx->buffer) - offset);
        sha256_transform(ctx, ctx->buffer);
        offset = 0u;
    }
    memset(ctx->buffer + offset, 0, 56u - offset);
    write_be32(ctx->buffer + 56u, (uint32_t)(ctx->bitcount >> 32));
    write_be32(ctx->buffer + 60u, (uint32_t)ctx->bitcount);
    sha256_transform(ctx, ctx->buffer);

    for (unsigned int i = 0u; i < 8u; ++i) {
        write_be32(digest + 4u * i, ctx->state[i]);
    }
    wipe(ctx, sizeof(*ctx));
}

void chboot_sha256(const void *data, size_t len, uint8_t digest[32])
{
    chboot_sha256_ctx_t ctx;

    chboot_sha256_init(&ctx);
    chboot_sha256_update(&ctx, data, len);
    chboot_sha256_final(&ctx, digest);
}

static void hmac_pad(uint8_t pad[64], const uint8_t *key, size_t key_len)
{
    memset(pad, 0, 64u);
    if (key_len > 64u) {
        chboot_sha256(key, key_len, pad);
    } else if (key_len != 0u) {
        memcpy(pad, key, key_len);
    }
    for (size_t i = 0u; i < 64u; ++i) {
        pad[i] ^= 0x36u;
    }
}

static void hmac_finish(chboot_sha256_ctx_t *ctx, uint8_t pad[64], uint8_t mac[32])
{
    uint8_t inner[32];

    chboot_sha256_final(ctx, inner);
    for (size_t i = 0u; i < 64u; ++i) {
        pad[i] ^= 0x36u ^ 0x5cu;
    }
    chboot_sha256_init(ctx);
    chboot_sha256_update(ctx, pad, 64u);
    chboot_sha256_update(ctx, inner, sizeof(inner));
    chboot_sha256_final(ctx, mac);
    for (size_t i = 0u; i < 64u; ++i) {
        pad[i] ^= 0x36u ^ 0x5cu;
    }
    wipe(inner, sizeof(inner));
}

void chboot_hmac_sha256(const uint8_t *key, size_t key_len, const void *data,
                        size_t data_len, uint8_t mac[32])
{
    chboot_sha256_ctx_t ctx;
    uint8_t pad[64];

    hmac_pad(pad, key, key_len);
    chboot_sha256_init(&ctx);
    chboot_sha256_update(&ctx, pad, sizeof(pad));
    chboot_sha256_update(&ctx, data, data_len);
    hmac_finish(&ctx, pad, mac);
    wipe(pad, sizeof(pad));
}

int chboot_hkdf_sha256(const uint8_t *ikm, size_t ikm_len, const uint8_t *salt,
                      size_t salt_len, const uint8_t *info, size_t info_len,
                      uint8_t *okm, size_t okm_len)
{
    chboot_sha256_ctx_t ctx;
    uint8_t pad[64];
    uint8_t block[32];
    size_t prev_len = 0u;
    uint8_t counter = 1u;

    if ((ikm == NULL && ikm_len != 0u) || (salt == NULL && salt_len != 0u)
        || (info == NULL && info_len != 0u) || (okm == NULL && okm_len != 0u)
        || okm_len > 255u * sizeof(block)) {
        return CRYPTO_ERR_PARAM;
    }
    if (okm_len == 0u) {
        return 0;
    }

    chboot_hmac_sha256(salt, salt_len, ikm, ikm_len, block);
    hmac_pad(pad, block, sizeof(block));

    while (okm_len != 0u) {
        const size_t chunk = okm_len < sizeof(block) ? okm_len : sizeof(block);
        chboot_sha256_init(&ctx);
        chboot_sha256_update(&ctx, pad, sizeof(pad));
        chboot_sha256_update(&ctx, block, prev_len);
        chboot_sha256_update(&ctx, info, info_len);
        chboot_sha256_update(&ctx, &counter, sizeof(counter));
        hmac_finish(&ctx, pad, block);
        memcpy(okm, block, chunk);
        okm += chunk;
        okm_len -= chunk;
        prev_len = sizeof(block);
        ++counter;
    }

    wipe(block, sizeof(block));
    wipe(pad, sizeof(pad));
    return 0;
}

int chboot_crypto_memequal(const void *a, const void *b, size_t len)
{
    const uint8_t *left = a;
    const uint8_t *right = b;
    uint32_t diff = 0u;

    for (size_t i = 0u; i < len; ++i) {
        diff |= left[i] ^ right[i];
    }
    return diff == 0u;
}
