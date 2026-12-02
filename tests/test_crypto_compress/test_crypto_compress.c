#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chboot_compress.h"
#include "chboot_crypto.h"
#include "chboot_error.h"

#define MAX_RAW_SIZE 32768u
#define MAX_STREAM_SIZE (MAX_RAW_SIZE + 4096u)
#define MAX_CHUNK_SIZE 257u
#define LZMA_DICT_SIZE 16384u

typedef struct {
    uint8_t sign_public[64];
    uint8_t recipient_private[32];
    uint8_t ephemeral_public[64];
} keys_t;

typedef struct {
    size_t raw_size;
    size_t clz4_size;
    size_t lzma_size;
    uint32_t crc32;
    uint8_t iv[16];
    uint8_t key[16];
    uint8_t digest[32];
    uint8_t signature[64];
    uint8_t raw[MAX_RAW_SIZE];
    uint8_t cipher[MAX_RAW_SIZE];
    uint8_t clz4[MAX_STREAM_SIZE + 1u];
    uint8_t lzma[MAX_STREAM_SIZE + 1u];
} vector_t;

typedef struct {
    const uint8_t *next;
    size_t remaining;
} output_t;

typedef int (*decode_fn)(const uint8_t *input, size_t len, size_t chunk,
                         chboot_decomp_emit_fn emit, void *ctx);

static unsigned int total;
static unsigned int passed;

static void check(unsigned int index, size_t chunk, const char *name, const char *operation, bool ok)
{
    ++total;
    if (ok) {
        ++passed;
    } else {
        fprintf(stderr, "Vector %u, chunk %zu, %s %s did not match\n", index, chunk, name, operation);
    }
}

static bool read_exact(FILE *file, void *data, size_t len)
{
    return fread(data, 1u, len, file) == len;
}

static uint32_t read_le32(const uint8_t *data)
{
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static bool read_vector(FILE *file, vector_t *vector)
{
    uint8_t header[16];

    if (!read_exact(file, header, sizeof(header))) {
        return false;
    }
    vector->raw_size = read_le32(header);
    vector->clz4_size = read_le32(header + 4u);
    vector->lzma_size = read_le32(header + 8u);
    vector->crc32 = read_le32(header + 12u);
    if (vector->raw_size > MAX_RAW_SIZE || vector->clz4_size < 12u ||
        vector->clz4_size > MAX_STREAM_SIZE || vector->lzma_size < 18u ||
        vector->lzma_size > MAX_STREAM_SIZE) {
        return false;
    }
    return read_exact(file, vector->iv, sizeof(vector->iv)) &&
           read_exact(file, vector->key, sizeof(vector->key)) &&
           read_exact(file, vector->digest, sizeof(vector->digest)) &&
           read_exact(file, vector->signature, sizeof(vector->signature)) &&
           read_exact(file, vector->raw, vector->raw_size) &&
           read_exact(file, vector->cipher, vector->raw_size) &&
           read_exact(file, vector->clz4, vector->clz4_size) &&
           read_exact(file, vector->lzma, vector->lzma_size);
}

static size_t take_chunk(size_t remaining, size_t chunk)
{
    return remaining < chunk ? remaining : chunk;
}

static int compare_output(const uint8_t *data, size_t len, void *ctx)
{
    output_t *output = ctx;

    if (len > output->remaining || memcmp(data, output->next, len) != 0) {
        return CHBOOT_ERR_VERIFY;
    }
    output->next += len;
    output->remaining -= len;
    return CHBOOT_OK;
}

static int discard_output(const uint8_t *data, size_t len, void *ctx)
{
    (void)data;
    (void)len;
    (void)ctx;
    return CHBOOT_OK;
}

static int decode_clz4(const uint8_t *input, size_t len, size_t chunk,
                       chboot_decomp_emit_fn emit, void *ctx)
{
    chboot_lz4_ctx_t decoder;
    int result = CHBOOT_OK;

    chboot_lz4_init(&decoder, emit, ctx);
    for (size_t offset = 0u; offset < len && result == CHBOOT_OK; offset += chunk) {
        result = chboot_lz4_feed(&decoder, input + offset, take_chunk(len - offset, chunk));
    }
    return result == CHBOOT_OK ? chboot_lz4_finish(&decoder) : result;
}

static int decode_lzma(const uint8_t *input, size_t len, size_t chunk,
                       chboot_decomp_emit_fn emit, void *ctx)
{
    chboot_lzma_ctx_t decoder;
    uint8_t dictionary[LZMA_DICT_SIZE];
    int result = chboot_lzma_init(&decoder, dictionary, sizeof(dictionary), emit, ctx);

    for (size_t offset = 0u; offset < len && result == CHBOOT_OK; offset += chunk) {
        result = chboot_lzma_feed(&decoder, input + offset, take_chunk(len - offset, chunk));
    }
    return result == CHBOOT_OK ? chboot_lzma_finish(&decoder) : result;
}

static void test_stream(unsigned int index, size_t chunk, const char *name, decode_fn decode,
                        uint8_t *stream, size_t len, size_t damage_offset, const vector_t *vector)
{
    output_t output = {vector->raw, vector->raw_size};
    int result = decode(stream, len, chunk, compare_output, &output);

    check(index, chunk, name, "decoded payload", result == CHBOOT_OK && output.remaining == 0u);
    stream[damage_offset] ^= 1u;
    check(index, chunk, name, "damaged stream rejected",
          decode(stream, len, chunk, discard_output, NULL) == CHBOOT_ERR_DECOMPRESS);
    stream[damage_offset] ^= 1u;
    check(index, chunk, name, "truncated stream rejected",
          decode(stream, len - 1u, chunk, discard_output, NULL) == CHBOOT_ERR_DECOMPRESS);
    stream[len] = 0u;
    check(index, chunk, name, "trailing data rejected",
          decode(stream, len + 1u, chunk, discard_output, NULL) == CHBOOT_ERR_DECOMPRESS);
}

static void test_crypto_stream(unsigned int index, size_t chunk, const keys_t *keys,
                               const vector_t *vector, const uint8_t key[16])
{
    chboot_sha256_ctx_t sha;
    uint32_t crc = chboot_crc32_init();
    uint8_t digest[32];
    chboot_aes_ctr_ctx_t encrypt;
    chboot_aes_ctr_ctx_t decrypt;
    uint8_t buffer[MAX_CHUNK_SIZE];
    bool aes_matches = true;

    chboot_sha256_init(&sha);
    chboot_aes128_ctr_init(&encrypt, key, vector->iv);
    chboot_aes128_ctr_init(&decrypt, key, vector->iv);
    for (size_t offset = 0u; offset < vector->raw_size; offset += chunk) {
        size_t len = take_chunk(vector->raw_size - offset, chunk);
        const uint8_t *raw = vector->raw + offset;
        const uint8_t *cipher = vector->cipher + offset;

        chboot_sha256_update(&sha, raw, len);
        crc = chboot_crc32_update(crc, raw, len);
        chboot_aes128_ctr_crypt(&encrypt, raw, buffer, len);
        aes_matches &= memcmp(buffer, cipher, len) == 0;
        memcpy(buffer, cipher, len);
        chboot_aes128_ctr_crypt(&decrypt, buffer, buffer, len);
        aes_matches &= memcmp(buffer, raw, len) == 0;
    }
    chboot_sha256_final(&sha, digest);
    check(index, chunk, "CRC32", "checksum", chboot_crc32_final(crc) == vector->crc32);
    check(index, chunk, "SHA-256", "digest", memcmp(digest, vector->digest, sizeof(digest)) == 0);
    check(index, chunk, "AES-128-CTR", "encrypt and decrypt", aes_matches);
    check(index, chunk, "ECDSA-P256", "signature verified",
          chboot_ecdsa_p256_verify(keys->sign_public, digest, vector->signature) == CHBOOT_OK);
}

static void test_vector(unsigned int index, const keys_t *keys, vector_t *vector)
{
    static const size_t chunks[] = {1u, 7u, MAX_CHUNK_SIZE};
    const uint8_t invalid_point[64] = {0u};
    uint8_t rejected_key[16];
    uint8_t key[16] = {0u};
    uint8_t digest[32];
    uint8_t signature[64];
    int result = chboot_ecies_p256_derive_key(keys->recipient_private, keys->ephemeral_public, vector->iv, key);

    check(index, 0u, "ECIES-P256", "shared AES key",
          result == CHBOOT_OK && memcmp(key, vector->key, sizeof(key)) == 0);
    check(index, 0u, "ECIES-P256", "invalid point rejected",
          chboot_ecies_p256_derive_key(keys->recipient_private, invalid_point, vector->iv, rejected_key)
          == CHBOOT_ERR_DECRYPT);
    memcpy(signature, vector->signature, sizeof(signature));
    signature[63] ^= 1u;
    check(index, 0u, "ECDSA-P256", "altered signature rejected",
          chboot_ecdsa_p256_verify(keys->sign_public, vector->digest, signature) == CHBOOT_ERR_SIGNATURE);
    memcpy(digest, vector->digest, sizeof(digest));
    digest[0] ^= 1u;
    check(index, 0u, "ECDSA-P256", "altered digest rejected",
          chboot_ecdsa_p256_verify(keys->sign_public, digest, vector->signature) == CHBOOT_ERR_SIGNATURE);

    for (size_t i = 0u; i < sizeof(chunks) / sizeof(chunks[0]); ++i) {
        size_t chunk = chunks[i];

        test_crypto_stream(index, chunk, keys, vector, key);
        test_stream(index, chunk, "CLZ4", decode_clz4, vector->clz4, vector->clz4_size, 0u, vector);
        test_stream(index, chunk, "LZMA", decode_lzma, vector->lzma, vector->lzma_size, 13u, vector);
    }
}

static bool test_vectors(FILE *file)
{
    static vector_t vector;
    keys_t keys;
    int count = fgetc(file);

    if (count <= 0 || !read_exact(file, keys.sign_public, sizeof(keys.sign_public)) ||
        !read_exact(file, keys.recipient_private, sizeof(keys.recipient_private)) ||
        !read_exact(file, keys.ephemeral_public, sizeof(keys.ephemeral_public))) {
        return false;
    }
    for (unsigned int index = 0u; index < (unsigned int)count; ++index) {
        if (!read_vector(file, &vector)) {
            return false;
        }
        test_vector(index, &keys, &vector);
    }
    return fgetc(file) == EOF && !ferror(file);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fputs("Expected one binary vector file\n", stderr);
        return EXIT_FAILURE;
    }
    FILE *file = fopen(argv[1], "rb");
    if (file == NULL) {
        perror(argv[1]);
        return EXIT_FAILURE;
    }
    bool valid = test_vectors(file);
    if (fclose(file) != 0 || !valid) {
        fputs("Invalid binary vector file\n", stderr);
        return EXIT_FAILURE;
    }
    printf("%u/%u C interoperability checks passed\n", passed, total);
    return passed == total ? EXIT_SUCCESS : EXIT_FAILURE;
}
