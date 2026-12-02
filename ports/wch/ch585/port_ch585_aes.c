#include "ch585_port_internal.h"

#if CHBOOT_TRANS_BLE_ENABLE && CHBOOT_USE_HW_CRYPTO && !defined(CHBOOT_WCH_APP_ONLY)
#include "port_ch585_ble.h"

extern uint8_t LL_Encrypt(uint8_t *key, uint8_t *in, uint8_t *out) __attribute__((weak));
extern volatile uintptr_t gptrAESReg __attribute__((weak));
extern volatile uintptr_t gptrLLEReg __attribute__((weak));
extern volatile uintptr_t gptrRFENDReg __attribute__((weak));

typedef enum {
    AES_UNCHECKED,
    AES_LSB_FIRST,
    AES_MSB_FIRST,
    AES_UNAVAILABLE
} aes_order_t;

static aes_order_t s_aes_order;

static int aes_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16], bool reverse)
{
    uint8_t local_key[16] __attribute__((aligned(4)));
    uint8_t local_in[16] __attribute__((aligned(4)));
    uint8_t local_out[16] __attribute__((aligned(4)));
    uint8_t status;
    size_t i;

    for (i = 0U; i < sizeof(local_key); ++i) {
        size_t index = reverse ? sizeof(local_key) - 1U - i : i;

        local_key[i] = key[index];
        local_in[i] = in[index];
    }
    status = LL_Encrypt(local_key, local_in, local_out);
    if (status == 0U) {
        for (i = 0U; i < sizeof(local_out); ++i) {
            out[i] = local_out[reverse ? sizeof(local_out) - 1U - i : i];
        }
    }
    for (i = 0U; i < sizeof(local_key); ++i) {
        ((volatile uint8_t *)local_key)[i] = 0U;
    }
    return status == 0U ? 0 : -1;
}

static aes_order_t aes_check_order(void)
{
    static const uint8_t key[16] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f
    };
    static const uint8_t plaintext[16] = {
        0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
        0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff
    };
    static const uint8_t ciphertext[16] = {
        0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
        0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a
    };
    uint8_t out[16];

    /* Check the link layer byte order before using the radio AES engine. */
    if (aes_block(key, plaintext, out, true) == 0 && memcmp(out, ciphertext, sizeof(out)) == 0) {
        return AES_LSB_FIRST;
    }
    if (aes_block(key, plaintext, out, false) == 0 && memcmp(out, ciphertext, sizeof(out)) == 0) {
        return AES_MSB_FIRST;
    }
    return AES_UNAVAILABLE;
}
#endif

int chboot_port_hw_aes128_ecb(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
#if CHBOOT_TRANS_BLE_ENABLE && CHBOOT_USE_HW_CRYPTO && !defined(CHBOOT_WCH_APP_ONLY)
    /* LL_Encrypt resets PHY state and requires exclusive radio access. */
    if (ch585_ble_is_active()) {
        return -1;
    }
    if (key != NULL && in != NULL && out != NULL && LL_Encrypt != NULL &&
        &gptrAESReg != NULL && &gptrLLEReg != NULL && &gptrRFENDReg != NULL) {
        uint32_t irq = __risc_v_disable_irq();
        int result = -1;

        /* BLE assigns the register bases during stack initialization. */
        if (gptrAESReg != 0U && gptrLLEReg != 0U && gptrRFENDReg != 0U &&
            (R8_SLP_CLK_OFF1 & RB_SLP_CLK_BLE) == 0U) {
            if (s_aes_order == AES_UNCHECKED) {
                s_aes_order = aes_check_order();
            }
            if (s_aes_order != AES_UNAVAILABLE) {
                result = aes_block(key, in, out, s_aes_order == AES_LSB_FIRST);
            }
        }
        __risc_v_enable_irq(irq);
        return result;
    }
#else
    (void)key;
    (void)in;
    (void)out;
#endif
    return -1;
}
