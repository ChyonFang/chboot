#include "chboot_crypto_internal.h"

#include <string.h>

static const uint8_t sbox[256] = {
    0x63u, 0x7cu, 0x77u, 0x7bu, 0xf2u, 0x6bu, 0x6fu, 0xc5u,
    0x30u, 0x01u, 0x67u, 0x2bu, 0xfeu, 0xd7u, 0xabu, 0x76u,
    0xcau, 0x82u, 0xc9u, 0x7du, 0xfau, 0x59u, 0x47u, 0xf0u,
    0xadu, 0xd4u, 0xa2u, 0xafu, 0x9cu, 0xa4u, 0x72u, 0xc0u,
    0xb7u, 0xfdu, 0x93u, 0x26u, 0x36u, 0x3fu, 0xf7u, 0xccu,
    0x34u, 0xa5u, 0xe5u, 0xf1u, 0x71u, 0xd8u, 0x31u, 0x15u,
    0x04u, 0xc7u, 0x23u, 0xc3u, 0x18u, 0x96u, 0x05u, 0x9au,
    0x07u, 0x12u, 0x80u, 0xe2u, 0xebu, 0x27u, 0xb2u, 0x75u,
    0x09u, 0x83u, 0x2cu, 0x1au, 0x1bu, 0x6eu, 0x5au, 0xa0u,
    0x52u, 0x3bu, 0xd6u, 0xb3u, 0x29u, 0xe3u, 0x2fu, 0x84u,
    0x53u, 0xd1u, 0x00u, 0xedu, 0x20u, 0xfcu, 0xb1u, 0x5bu,
    0x6au, 0xcbu, 0xbeu, 0x39u, 0x4au, 0x4cu, 0x58u, 0xcfu,
    0xd0u, 0xefu, 0xaau, 0xfbu, 0x43u, 0x4du, 0x33u, 0x85u,
    0x45u, 0xf9u, 0x02u, 0x7fu, 0x50u, 0x3cu, 0x9fu, 0xa8u,
    0x51u, 0xa3u, 0x40u, 0x8fu, 0x92u, 0x9du, 0x38u, 0xf5u,
    0xbcu, 0xb6u, 0xdau, 0x21u, 0x10u, 0xffu, 0xf3u, 0xd2u,
    0xcdu, 0x0cu, 0x13u, 0xecu, 0x5fu, 0x97u, 0x44u, 0x17u,
    0xc4u, 0xa7u, 0x7eu, 0x3du, 0x64u, 0x5du, 0x19u, 0x73u,
    0x60u, 0x81u, 0x4fu, 0xdcu, 0x22u, 0x2au, 0x90u, 0x88u,
    0x46u, 0xeeu, 0xb8u, 0x14u, 0xdeu, 0x5eu, 0x0bu, 0xdbu,
    0xe0u, 0x32u, 0x3au, 0x0au, 0x49u, 0x06u, 0x24u, 0x5cu,
    0xc2u, 0xd3u, 0xacu, 0x62u, 0x91u, 0x95u, 0xe4u, 0x79u,
    0xe7u, 0xc8u, 0x37u, 0x6du, 0x8du, 0xd5u, 0x4eu, 0xa9u,
    0x6cu, 0x56u, 0xf4u, 0xeau, 0x65u, 0x7au, 0xaeu, 0x08u,
    0xbau, 0x78u, 0x25u, 0x2eu, 0x1cu, 0xa6u, 0xb4u, 0xc6u,
    0xe8u, 0xddu, 0x74u, 0x1fu, 0x4bu, 0xbdu, 0x8bu, 0x8au,
    0x70u, 0x3eu, 0xb5u, 0x66u, 0x48u, 0x03u, 0xf6u, 0x0eu,
    0x61u, 0x35u, 0x57u, 0xb9u, 0x86u, 0xc1u, 0x1du, 0x9eu,
    0xe1u, 0xf8u, 0x98u, 0x11u, 0x69u, 0xd9u, 0x8eu, 0x94u,
    0x9bu, 0x1eu, 0x87u, 0xe9u, 0xceu, 0x55u, 0x28u, 0xdfu,
    0x8cu, 0xa1u, 0x89u, 0x0du, 0xbfu, 0xe6u, 0x42u, 0x68u,
    0x41u, 0x99u, 0x2du, 0x0fu, 0xb0u, 0x54u, 0xbbu, 0x16u
};

#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak))
#endif
int chboot_port_hw_aes128_ecb(const uint8_t key[16], const uint8_t in[16],
                             uint8_t out[16])
{
    (void)key;
    (void)in;
    (void)out;
    return CRYPTO_ERR_PARAM;
}

static uint8_t xtime(uint8_t x)
{
    return (uint8_t)(((uint32_t)x << 1) ^ (0x1bu & (0u - ((uint32_t)x >> 7))));
}

static uint32_t sub_word(uint32_t word)
{
    return ((uint32_t)sbox[word >> 24] << 24)
           | ((uint32_t)sbox[(word >> 16) & 0xffu] << 16)
           | ((uint32_t)sbox[(word >> 8) & 0xffu] << 8)
           | sbox[word & 0xffu];
}

static void expand_key(uint32_t rk[44], const uint8_t key[16])
{
    uint8_t rcon = 1u;

    for (unsigned int i = 0u; i < 4u; ++i) {
        rk[i] = read_be32(key + 4u * i);
    }
    for (unsigned int i = 4u; i < 44u; ++i) {
        uint32_t word = rk[i - 1u];
        if ((i & 3u) == 0u) {
            word = sub_word((word << 8) | (word >> 24)) ^ ((uint32_t)rcon << 24);
            rcon = xtime(rcon);
        }
        rk[i] = rk[i - 4u] ^ word;
    }
}

static void add_round_key(uint8_t state[16], const uint32_t rk[4])
{
    for (unsigned int col = 0u; col < 4u; ++col) {
        uint8_t *s = state + 4u * col;
        const uint32_t word = rk[col];
        s[0] ^= (uint8_t)(word >> 24);
        s[1] ^= (uint8_t)(word >> 16);
        s[2] ^= (uint8_t)(word >> 8);
        s[3] ^= (uint8_t)word;
    }
}

static void sub_shift_rows(uint8_t state[16])
{
    uint8_t shifted[16];

    for (unsigned int col = 0u; col < 4u; ++col) {
        for (unsigned int row = 0u; row < 4u; ++row) {
            const unsigned int source = 4u * ((col + row) & 3u) + row;
            shifted[4u * col + row] = sbox[state[source]];
        }
    }
    memcpy(state, shifted, sizeof(shifted));
}

static void mix_columns(uint8_t state[16])
{
    for (unsigned int col = 0u; col < 4u; ++col) {
        uint8_t *s = state + 4u * col;
        const uint8_t first = s[0];
        const uint8_t sum = s[0] ^ s[1] ^ s[2] ^ s[3];
        s[0] ^= sum ^ xtime(s[0] ^ s[1]);
        s[1] ^= sum ^ xtime(s[1] ^ s[2]);
        s[2] ^= sum ^ xtime(s[2] ^ s[3]);
        s[3] ^= sum ^ xtime(s[3] ^ first);
    }
}

static void encrypt_block(const uint32_t rk[44], const uint8_t in[16],
                          uint8_t out[16])
{
    memcpy(out, in, 16u);
    add_round_key(out, rk);
    for (unsigned int round = 1u; round < 10u; ++round) {
        sub_shift_rows(out);
        mix_columns(out);
        add_round_key(out, rk + 4u * round);
    }
    sub_shift_rows(out);
    add_round_key(out, rk + 40u);
}

static void next_keystream(chboot_aes_ctr_ctx_t *ctx)
{
#if defined(CHBOOT_USE_HW_CRYPTO) && CHBOOT_USE_HW_CRYPTO
    if (chboot_port_hw_aes128_ecb(ctx->key, ctx->counter, ctx->keystream) != 0) {
        encrypt_block(ctx->rk, ctx->counter, ctx->keystream);
    }
#else
    encrypt_block(ctx->rk, ctx->counter, ctx->keystream);
#endif

    for (size_t i = sizeof(ctx->counter); i != 0u; --i) {
        ++ctx->counter[i - 1u];
        if (ctx->counter[i - 1u] != 0u) {
            break;
        }
    }
    ctx->ks_pos = 0u;
}

void chboot_aes128_ctr_init(chboot_aes_ctr_ctx_t *ctx, const uint8_t key[16],
                           const uint8_t iv[16])
{
    memcpy(ctx->key, key, sizeof(ctx->key));
    memcpy(ctx->counter, iv, sizeof(ctx->counter));
    expand_key(ctx->rk, ctx->key);
    ctx->ks_pos = sizeof(ctx->keystream);
}

void chboot_aes128_ctr_crypt(chboot_aes_ctr_ctx_t *ctx, const uint8_t *in,
                            uint8_t *out, size_t len)
{
    while (len != 0u) {
        if (ctx->ks_pos == sizeof(ctx->keystream)) {
            next_keystream(ctx);
        }
        *out++ = *in++ ^ ctx->keystream[ctx->ks_pos++];
        --len;
    }
}

void chboot_aes128_ctr_seek(chboot_aes_ctr_ctx_t *ctx, const uint8_t iv[16],
                           uint32_t byte_offset)
{
    uint32_t blocks = byte_offset / sizeof(ctx->counter);
    size_t skip = byte_offset % sizeof(ctx->counter);

    memcpy(ctx->counter, iv, sizeof(ctx->counter));
    for (size_t i = sizeof(ctx->counter); i != 0U && blocks != 0U;) {
        blocks += ctx->counter[--i];
        ctx->counter[i] = (uint8_t)blocks;
        blocks >>= 8;
    }
    ctx->ks_pos = sizeof(ctx->keystream);
    if (skip != 0U) {
        uint8_t discard[16] = {0};

        chboot_aes128_ctr_crypt(ctx, discard, discard, skip);
    }
}
