#include "chboot_crypto_internal.h"
#include "chboot_ecc256.h"

typedef struct {
    uint32_t limb[8];
} u256_t;

typedef struct {
    u256_t value;
    u256_t one;
    u256_t r2;
    uint32_t factor;
} modulus_t;

typedef struct {
    u256_t x;
    u256_t y;
    u256_t z;
} point_t;

/* Radix 2^32 limbs, least significant first. Montgomery radix is 2^256. */
static const modulus_t prime = {
    {{0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u,
      0x00000000u, 0x00000000u, 0x00000001u, 0xffffffffu}},
    {{0x00000001u, 0x00000000u, 0x00000000u, 0xffffffffu,
      0xffffffffu, 0xffffffffu, 0xfffffffeu, 0x00000000u}},
    {{0x00000003u, 0x00000000u, 0xffffffffu, 0xfffffffbu,
      0xfffffffeu, 0xffffffffu, 0xfffffffdu, 0x00000004u}},
    0x00000001u
};

static const modulus_t order = {
    {{0xfc632551u, 0xf3b9cac2u, 0xa7179e84u, 0xbce6faadu,
      0xffffffffu, 0xffffffffu, 0x00000000u, 0xffffffffu}},
    {{0x039cdaafu, 0x0c46353du, 0x58e8617bu, 0x43190552u,
      0x00000000u, 0x00000000u, 0xffffffffu, 0x00000000u}},
    {{0xbe79eea2u, 0x83244c95u, 0x49bd6fa6u, 0x4699799cu,
      0x2b6bec59u, 0x2845b239u, 0xf3d95620u, 0x66e12d94u}},
    0xee00bc4fu
};

static const u256_t curve_b = {{
    0x29c4bddfu, 0xd89cdf62u, 0x78843090u, 0xacf005cdu,
    0xf7212ed6u, 0xe5a220abu, 0x04874834u, 0xdc30061du
}};

static const point_t generator = {
    {{0x18a9143cu, 0x79e730d4u, 0x5fedb601u, 0x75ba95fcu,
      0x77622510u, 0x79fb732bu, 0xa53755c6u, 0x18905f76u}},
    {{0xce95560au, 0xddf25357u, 0xba19e45cu, 0x8b4ab8e4u,
      0xdd21f325u, 0xd2e88688u, 0x25885d85u, 0x8571ff18u}},
    {{0x00000001u, 0x00000000u, 0x00000000u, 0xffffffffu,
      0xffffffffu, 0xffffffffu, 0xfffffffeu, 0x00000000u}}
};

static void u256_read(u256_t *out, const uint8_t data[32])
{
    for (unsigned int i = 0u; i < 8u; ++i) {
        out->limb[i] = read_be32(data + 4u * (7u - i));
    }
}

static void u256_write(uint8_t out[32], const u256_t *value)
{
    for (unsigned int i = 0u; i < 8u; ++i) {
        write_be32(out + 4u * (7u - i), value->limb[i]);
    }
}

static uint32_t u256_bit(const u256_t *value, unsigned int bit)
{
    return (value->limb[bit >> 5] >> (bit & 31u)) & 1u;
}

static uint32_t word_nonzero(uint32_t value)
{
    return (value | (0u - value)) >> 31;
}

static uint32_t u256_zero(const u256_t *value)
{
    uint32_t bits = 0u;

    for (unsigned int i = 0u; i < 8u; ++i) {
        bits |= value->limb[i];
    }
    return word_nonzero(bits) ^ 1u;
}

static uint32_t u256_equal(const u256_t *a, const u256_t *b)
{
    uint32_t bits = 0u;

    for (unsigned int i = 0u; i < 8u; ++i) {
        bits |= a->limb[i] ^ b->limb[i];
    }
    return word_nonzero(bits) ^ 1u;
}

static uint32_t u256_sub(u256_t *out, const u256_t *a, const u256_t *b)
{
    uint64_t borrow = 0u;

    for (unsigned int i = 0u; i < 8u; ++i) {
        const uint64_t word = (uint64_t)a->limb[i] - b->limb[i] - borrow;
        out->limb[i] = (uint32_t)word;
        borrow = word >> 63;
    }
    return (uint32_t)borrow;
}

static void u256_select(u256_t *out, const u256_t *a, const u256_t *b,
                        uint32_t choose_b)
{
    const uint32_t mask = 0u - choose_b;

    for (unsigned int i = 0u; i < 8u; ++i) {
        out->limb[i] = a->limb[i] ^ ((a->limb[i] ^ b->limb[i]) & mask);
    }
}

static void u256_swap(u256_t *a, u256_t *b, uint32_t swap)
{
    const uint32_t mask = 0u - swap;

    for (unsigned int i = 0u; i < 8u; ++i) {
        const uint32_t bits = (a->limb[i] ^ b->limb[i]) & mask;
        a->limb[i] ^= bits;
        b->limb[i] ^= bits;
    }
}

/* The unreduced value is below twice the modulus. */
static void reduce(u256_t *out, const u256_t *value, uint32_t high,
                   const modulus_t *mod)
{
    u256_t difference;
    const uint32_t borrow = u256_sub(&difference, value, &mod->value);

    u256_select(out, &difference, value, borrow & (word_nonzero(high) ^ 1u));
}

static void mont_mul(u256_t *out, const u256_t *a, const u256_t *b,
                     const modulus_t *mod)
{
    uint32_t product[17] = {0u};
    u256_t upper;

    for (unsigned int i = 0u; i < 8u; ++i) {
        uint64_t carry = 0u;
        for (unsigned int j = 0u; j < 8u; ++j) {
            const uint64_t word = (uint64_t)a->limb[i] * b->limb[j]
                                  + product[i + j] + carry;
            product[i + j] = (uint32_t)word;
            carry = word >> 32;
        }
        product[i + 8u] = (uint32_t)carry;
    }

    for (unsigned int i = 0u; i < 8u; ++i) {
        const uint32_t factor = product[i] * mod->factor;
        uint64_t carry = 0u;
        for (unsigned int j = 0u; j < 8u; ++j) {
            const uint64_t word = (uint64_t)factor * mod->value.limb[j]
                                  + product[i + j] + carry;
            product[i + j] = (uint32_t)word;
            carry = word >> 32;
        }
        for (unsigned int j = i + 8u; j < 17u; ++j) {
            const uint64_t word = (uint64_t)product[j] + carry;
            product[j] = (uint32_t)word;
            carry = word >> 32;
        }
    }

    for (unsigned int i = 0u; i < 8u; ++i) {
        upper.limb[i] = product[i + 8u];
    }
    reduce(out, &upper, product[16], mod);
}

static void mont_enter(u256_t *out, const u256_t *value, const modulus_t *mod)
{
    mont_mul(out, value, &mod->r2, mod);
}

static void mont_leave(u256_t *out, const u256_t *value, const modulus_t *mod)
{
    static const u256_t one = {{1u}};

    mont_mul(out, value, &one, mod);
}

static void mont_inverse(u256_t *out, const u256_t *value, const modulus_t *mod,
                         chboot_ecc_progress_cb_t progress)
{
    static const u256_t two = {{2u}};
    u256_t exponent;
    u256_t result = mod->one;

    (void)u256_sub(&exponent, &mod->value, &two);
    for (unsigned int i = 256u; i != 0u;) {
        --i;
        mont_mul(&result, &result, &result, mod);
        if (u256_bit(&exponent, i) != 0u) {
            mont_mul(&result, &result, value, mod);
        }
        if (progress != NULL) {
            progress();
        }
    }
    *out = result;
    wipe(&result, sizeof(result));
}

static void field_add(u256_t *out, const u256_t *a, const u256_t *b)
{
    u256_t sum;
    uint64_t carry = 0u;

    for (unsigned int i = 0u; i < 8u; ++i) {
        const uint64_t word = (uint64_t)a->limb[i] + b->limb[i] + carry;
        sum.limb[i] = (uint32_t)word;
        carry = word >> 32;
    }
    reduce(out, &sum, (uint32_t)carry, &prime);
}

static void field_sub(u256_t *out, const u256_t *a, const u256_t *b)
{
    const uint32_t mask = 0u - u256_sub(out, a, b);
    uint64_t carry = 0u;

    for (unsigned int i = 0u; i < 8u; ++i) {
        const uint64_t word = (uint64_t)out->limb[i] + (prime.value.limb[i] & mask)
                              + carry;
        out->limb[i] = (uint32_t)word;
        carry = word >> 32;
    }
}

static void field_mul(u256_t *out, const u256_t *a, const u256_t *b)
{
    mont_mul(out, a, b, &prime);
}

static void field_square(u256_t *out, const u256_t *value)
{
    field_mul(out, value, value);
}

static void point_select(point_t *out, const point_t *a, const point_t *b,
                         uint32_t choose_b)
{
    u256_select(&out->x, &a->x, &b->x, choose_b);
    u256_select(&out->y, &a->y, &b->y, choose_b);
    u256_select(&out->z, &a->z, &b->z, choose_b);
}

static void point_swap(point_t *a, point_t *b, uint32_t swap)
{
    u256_swap(&a->x, &b->x, swap);
    u256_swap(&a->y, &b->y, swap);
    u256_swap(&a->z, &b->z, swap);
}

static void point_double(point_t *out, const point_t *point)
{
    point_t result;
    u256_t z2, y2, beta, alpha, t;

    /* Jacobian doubling for a = -3. */
    field_square(&z2, &point->z);
    field_square(&y2, &point->y);
    field_mul(&beta, &point->x, &y2);
    field_sub(&alpha, &point->x, &z2);
    field_add(&t, &point->x, &z2);
    field_mul(&alpha, &alpha, &t);
    field_add(&t, &alpha, &alpha);
    field_add(&alpha, &alpha, &t);

    field_add(&result.z, &point->y, &point->z);
    field_square(&result.z, &result.z);
    field_sub(&result.z, &result.z, &y2);
    field_sub(&result.z, &result.z, &z2);

    field_add(&beta, &beta, &beta);
    field_add(&beta, &beta, &beta);
    field_add(&t, &beta, &beta);
    field_square(&result.x, &alpha);
    field_sub(&result.x, &result.x, &t);

    field_square(&y2, &y2);
    field_add(&y2, &y2, &y2);
    field_add(&y2, &y2, &y2);
    field_add(&y2, &y2, &y2);
    field_sub(&t, &beta, &result.x);
    field_mul(&t, &t, &alpha);
    field_sub(&result.y, &t, &y2);
    *out = result;
}

/* Returns 1 when two finite inputs coincide and doubling is required. */
static uint32_t point_add_core(point_t *out, const point_t *a, const point_t *b)
{
    point_t sum;
    u256_t az2, bz2, u1, s1, h, r, h2, h3, v, t;
    const uint32_t a_infinite = u256_zero(&a->z);
    const uint32_t b_infinite = u256_zero(&b->z);

    field_square(&az2, &a->z);
    field_square(&bz2, &b->z);
    field_mul(&u1, &a->x, &bz2);
    field_mul(&s1, &b->z, &bz2);
    field_mul(&s1, &a->y, &s1);
    field_mul(&h, &b->x, &az2);
    field_sub(&h, &h, &u1);
    field_mul(&r, &a->z, &az2);
    field_mul(&r, &b->y, &r);
    field_sub(&r, &r, &s1);

    field_square(&h2, &h);
    field_mul(&h3, &h2, &h);
    field_mul(&v, &u1, &h2);
    field_square(&sum.x, &r);
    field_sub(&sum.x, &sum.x, &h3);
    field_add(&t, &v, &v);
    field_sub(&sum.x, &sum.x, &t);
    field_sub(&t, &v, &sum.x);
    field_mul(&sum.y, &r, &t);
    field_mul(&t, &s1, &h3);
    field_sub(&sum.y, &sum.y, &t);
    field_mul(&sum.z, &a->z, &b->z);
    field_mul(&sum.z, &sum.z, &h);

    point_select(&sum, &sum, a, b_infinite);
    point_select(&sum, &sum, b, a_infinite);
    *out = sum;
    return u256_zero(&h) & u256_zero(&r) & ((a_infinite | b_infinite) ^ 1u);
}

static void point_multiply(point_t *out, const point_t *point, const u256_t *scalar,
                           chboot_ecc_progress_cb_t progress)
{
    point_t lower = {{{0u}}, {{0u}}, {{0u}}};
    point_t upper = *point;

    /* Ladder inputs differ by the nonzero base point at every bit. */
    for (unsigned int i = 256u; i != 0u;) {
        const uint32_t bit = u256_bit(scalar, --i);
        point_swap(&lower, &upper, bit);
        (void)point_add_core(&upper, &lower, &upper);
        point_double(&lower, &lower);
        point_swap(&lower, &upper, bit);
        if (progress != NULL) {
            progress();
        }
    }
    *out = lower;
    wipe(&lower, sizeof(lower));
    wipe(&upper, sizeof(upper));
}

static int scalar_read(u256_t *scalar, const uint8_t data[32])
{
    u256_t scratch;

    u256_read(scalar, data);
    return (int)((u256_zero(scalar) ^ 1u) & u256_sub(&scratch, scalar, &order.value));
}

static int point_read(point_t *point, const uint8_t data[64])
{
    u256_t lhs, rhs, three;

    u256_read(&point->x, data);
    u256_read(&point->y, data + 32u);
    if (u256_sub(&lhs, &point->x, &prime.value) == 0u
        || u256_sub(&lhs, &point->y, &prime.value) == 0u) {
        return 0;
    }

    mont_enter(&point->x, &point->x, &prime);
    mont_enter(&point->y, &point->y, &prime);
    point->z = prime.one;

    field_square(&lhs, &point->y);
    field_add(&three, &prime.one, &prime.one);
    field_add(&three, &three, &prime.one);
    field_square(&rhs, &point->x);
    field_sub(&rhs, &rhs, &three);
    field_mul(&rhs, &rhs, &point->x);
    field_add(&rhs, &rhs, &curve_b);
    return (int)u256_equal(&lhs, &rhs);
}

static int point_x(u256_t *out, const point_t *point, chboot_ecc_progress_cb_t progress)
{
    u256_t inverse;

    if (u256_zero(&point->z)) {
        return 0;
    }
    mont_inverse(&inverse, &point->z, &prime, progress);
    field_square(&inverse, &inverse);
    field_mul(&inverse, &point->x, &inverse);
    mont_leave(out, &inverse, &prime);
    wipe(&inverse, sizeof(inverse));
    return 1;
}

int chboot_ecdsa_p256_verify_ex(const uint8_t pubkey[64], const uint8_t hash[32],
                                const uint8_t sig[64], chboot_ecc_progress_cb_t progress)
{
    point_t key, left, right, sum;
    u256_t r, s, u1, u2;

    if (pubkey == NULL || hash == NULL || sig == NULL) {
        return CRYPTO_ERR_PARAM;
    }
    if (!scalar_read(&r, sig) || !scalar_read(&s, sig + 32u) || !point_read(&key, pubkey)) {
        return CRYPTO_ERR_SIGNATURE;
    }

    u256_read(&u1, hash);
    reduce(&u1, &u1, 0u, &order);
    mont_enter(&u1, &u1, &order);
    mont_enter(&u2, &r, &order);
    mont_enter(&s, &s, &order);
    mont_inverse(&s, &s, &order, progress);
    mont_mul(&u1, &u1, &s, &order);
    mont_mul(&u2, &u2, &s, &order);
    mont_leave(&u1, &u1, &order);
    mont_leave(&u2, &u2, &order);

    point_multiply(&left, &generator, &u1, progress);
    point_multiply(&right, &key, &u2, progress);
    if (point_add_core(&sum, &left, &right) != 0u) {
        point_double(&sum, &left);
    }
    if (!point_x(&u1, &sum, progress)) {
        return CRYPTO_ERR_SIGNATURE;
    }
    reduce(&u1, &u1, 0u, &order);
    return u256_equal(&u1, &r) ? 0 : CRYPTO_ERR_SIGNATURE;
}

int chboot_ecdsa_p256_verify(const uint8_t pubkey[64], const uint8_t hash[32],
                             const uint8_t sig[64])
{
    return chboot_ecdsa_p256_verify_ex(pubkey, hash, sig, NULL);
}

int chboot_ecies_p256_derive_key_ex(const uint8_t privkey[32], const uint8_t ephem_pubkey[64],
                                   const uint8_t salt_iv[16], uint8_t out_aes_key[16],
                                   chboot_ecc_progress_cb_t progress)
{
    static const uint8_t info[] = "CHBOOT-ECIES-AES128";
    point_t peer, shared;
    u256_t scalar, x;
    uint8_t secret[32];
    int result = CRYPTO_ERR_DECRYPT;

    if (privkey == NULL || ephem_pubkey == NULL || salt_iv == NULL || out_aes_key == NULL) {
        return CRYPTO_ERR_PARAM;
    }
    if (!point_read(&peer, ephem_pubkey)) {
        return CRYPTO_ERR_DECRYPT;
    }
    if (scalar_read(&scalar, privkey)) {
        point_multiply(&shared, &peer, &scalar, progress);
        if (point_x(&x, &shared, progress)) {
            u256_write(secret, &x);
            if (chboot_hkdf_sha256(secret, sizeof(secret), salt_iv, 16u,
                                   info, sizeof(info) - 1u, out_aes_key, 16u) == 0) {
                result = 0;
            }
            wipe(secret, sizeof(secret));
            wipe(&x, sizeof(x));
        }
        wipe(&shared, sizeof(shared));
    }
    wipe(&scalar, sizeof(scalar));
    return result;
}

int chboot_ecies_p256_derive_key(const uint8_t privkey[32],
                               const uint8_t ephem_pubkey[64],
                               const uint8_t salt_iv[16], uint8_t out_aes_key[16])
{
    return chboot_ecies_p256_derive_key_ex(privkey, ephem_pubkey, salt_iv, out_aes_key, NULL);
}
