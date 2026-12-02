#ifndef CHBOOT_IMAGE_H
#define CHBOOT_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CHBOOT_IMAGE_MAGIC      0x42484396UL
#define CHBOOT_HEADER_SIZE      512U
#define CHBOOT_HEADER_VERSION   1U
#define CHBOOT_TLV_INFO_MAGIC   0x6907U
#define CHBOOT_TRAILER_MAGIC    0x4C525443UL
#define CHBOOT_SHARED_RAM_MAGIC 0x52414D42UL

#define CHBOOT_IMG_FLAG_ENCRYPTED_PSK   (1UL << 0)
#define CHBOOT_IMG_FLAG_ENCRYPTED_ECIES (1UL << 1)
#define CHBOOT_IMG_FLAG_COMPRESSED_LZ4  (1UL << 2)
#define CHBOOT_IMG_FLAG_COMPRESSED_LZMA (1UL << 3)
#define CHBOOT_IMG_FLAG_SIGNED_ECDSA    (1UL << 4)
#define CHBOOT_IMG_FLAG_HAS_SHA256     (1UL << 5)
#define CHBOOT_IMG_FLAG_HAS_CRC32      (1UL << 6)
#define CHBOOT_IMG_FLAG_CONTAINER      (1UL << 7)

#define CHBOOT_TLV_CRC32    0x0001U
#define CHBOOT_TLV_SHA256   0x0010U
#define CHBOOT_TLV_ECDSA256 0x0022U
#define CHBOOT_TLV_VENDOR   0x0080U

/* Offsets are relative to the end of the slot. Unused bytes are 0xFF. */
#define CHBOOT_TRAILER_MAGIC_OFF_FROM_END     16U
#define CHBOOT_TRAILER_IMG_OK_OFF_FROM_END    32U
#define CHBOOT_TRAILER_COPY_DONE_OFF_FROM_END 48U
/* Swap info is swap_type at byte 0 and little-endian swap_size at byte 4. */
#define CHBOOT_TRAILER_SWAP_INFO_OFF_FROM_END 64U
#define CHBOOT_TRAILER_TRIAL_BOOT_OFF_FROM_END 80U

#define CHBOOT_SWAP_NONE   0xFFU
#define CHBOOT_SWAP_TEST   0x01U
#define CHBOOT_SWAP_PERM   0x02U
#define CHBOOT_SWAP_REVERT 0x03U
#define CHBOOT_FLAG_SET    0x01U
#define CHBOOT_FLAG_UNSET  0xFFU

#define CHBOOT_PHASE_S0_TO_SCRATCH 1U
#define CHBOOT_PHASE_S1_TO_S0      2U
#define CHBOOT_PHASE_SCRATCH_TO_S1 3U

#pragma pack(push, 1)

typedef struct {
    uint8_t major;
    uint8_t minor;
    uint16_t revision;
    uint32_t build_num;
} chboot_img_version_t;

/*
 * Multi-byte integers are little-endian. ECDSA r || s and ECIES X || Y
 * use big-endian 32-byte coordinates.
 *
 * raw_crc32 and raw_sha256 cover exactly raw_size plaintext bytes.
 * raw_ecdsa_sig signs SHA256 of header bytes [0x00, 0x30) followed by
 * raw_sha256, with flags = 0, payload_size = raw_size and tlv_tot_size = 0
 * in that 80-byte signing message. hdr_crc32 covers bytes [0x00, 0xE4).
 * Outer CRC32, SHA256 and ECDSA256 TLVs cover the full outer header
 * followed by payload_size bytes. ECDSA256 signs the outer SHA256 digest.
 */
typedef struct {
    uint32_t magic;
    uint16_t hdr_size;
    uint16_t hdr_version;
    uint32_t mcu_id;
    uint32_t product_id;
    chboot_img_version_t version;
    uint32_t sec_cnt;
    uint32_t flags;
    uint32_t raw_size;
    uint32_t payload_size;
    uint32_t tlv_tot_size;
    uint32_t load_addr;
    uint8_t raw_sha256[32];
    uint8_t raw_ecdsa_sig[64];
    uint8_t aes_iv[16];
    uint8_t ecies_ephem_pubkey[64];
    uint32_t raw_crc32;
    uint32_t hdr_crc32;
    uint8_t reserved[280];
} chboot_image_header_t;

typedef struct {
    uint16_t magic;
    uint16_t tlv_tot; /* Includes this header and all entry headers and values. */
} chboot_tlv_info_t;

typedef struct {
    uint16_t type;
    uint16_t len;
} chboot_tlv_entry_t;

#pragma pack(pop)

#if defined(__cplusplus) && __cplusplus >= 201103L
#define CHBOOT_IMAGE_ASSERT(name, expr) static_assert(expr, #name)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define CHBOOT_IMAGE_ASSERT(name, expr) _Static_assert(expr, #name)
#else
#define CHBOOT_IMAGE_ASSERT(name, expr) typedef char name[(expr) ? 1 : -1]
#endif

CHBOOT_IMAGE_ASSERT(chboot_version_size, sizeof(chboot_img_version_t) == 8U);
CHBOOT_IMAGE_ASSERT(chboot_header_size, sizeof(chboot_image_header_t) == CHBOOT_HEADER_SIZE);
CHBOOT_IMAGE_ASSERT(chboot_header_digest_offset, offsetof(chboot_image_header_t, raw_sha256) == 0x30U);
CHBOOT_IMAGE_ASSERT(chboot_header_crc_offset, offsetof(chboot_image_header_t, hdr_crc32) == 0xE4U);
CHBOOT_IMAGE_ASSERT(chboot_tlv_info_size, sizeof(chboot_tlv_info_t) == 4U);
CHBOOT_IMAGE_ASSERT(chboot_tlv_entry_size, sizeof(chboot_tlv_entry_t) == 4U);

#undef CHBOOT_IMAGE_ASSERT

#ifdef __cplusplus
}
#endif

#endif
