#include "chboot_config.h"
#include "port_ch585_usb.h"

#ifndef CHBOOT_TRANS_USB_IS_HS
#define CHBOOT_TRANS_USB_IS_HS (CHBOOT_TRANS_USB_CONTROLLER == 1)
#endif
#ifndef CHBOOT_TRANS_USB_HID
#define CHBOOT_TRANS_USB_HID (CHBOOT_TRANS_USB_CLASS != 1)
#endif
#ifndef CHBOOT_TRANS_USB_UF2
#define CHBOOT_TRANS_USB_UF2 (CHBOOT_TRANS_USB_CLASS != 0)
#endif

#if CHBOOT_TRANS_USB_ENABLE && (CHBOOT_TRANS_USB_HID || CHBOOT_TRANS_USB_UF2)

#include <string.h>

#define SAFEOPERATE __asm__ volatile("fence.i" ::: "memory")
#ifdef __STRICT_ANSI__
#define asm __asm__
#endif
#include "CH58x_common.h"
#ifdef __STRICT_ANSI__
#undef asm
#endif
#include "chboot_port.h"

#if CHBOOT_TRANS_USB_UF2
#include "chboot_uf2.h"
#endif

#define EP_CONTROL 0U
#define EP_HID 1U
#define EP_MSC 2U
#define EP_COUNT 3U
#define EP_IN 0x80U
#define CONTROL_SIZE 64U
#define HID_SIZE CHBOOT_CH585_HID_REPORT_SIZE
#define HID_INTERFACE 0U
#define MSC_INTERFACE (CHBOOT_TRANS_USB_HID ? 1U : 0U)
#define INTERFACE_COUNT ((CHBOOT_TRANS_USB_HID != 0) + (CHBOOT_TRANS_USB_UF2 != 0))
#define CONFIG_SIZE (9U + 32U * (CHBOOT_TRANS_USB_HID != 0) + 23U * (CHBOOT_TRANS_USB_UF2 != 0))
#define MSC_FS_SIZE 64U
#define MSC_HS_SIZE 512U
#define MSC_DMA_SIZE (CHBOOT_TRANS_USB_IS_HS ? MSC_HS_SIZE : MSC_FS_SIZE)
#define HID_RX_SIZE 2048U
#define USB_POLL_BUDGET 16U

enum {
    DESC_DEVICE = 1,
    DESC_CONFIG = 2,
    DESC_STRING = 3,
    DESC_QUALIFIER = 6,
    DESC_OTHER_SPEED = 7,
    DESC_HID = 0x21,
    DESC_REPORT = 0x22
};

typedef enum {
    RESP_NAK,
    RESP_ACK,
    RESP_STALL
} ep_response_t;

typedef enum {
    CTRL_IDLE,
    CTRL_DATA_IN,
    CTRL_DATA_OUT,
    CTRL_STATUS_IN,
    CTRL_STATUS_OUT
} control_stage_t;

enum {
    CTRL_APPLY_NONE,
    CTRL_APPLY_ADDRESS,
    CTRL_APPLY_CONFIGURATION,
    CTRL_APPLY_INTERFACE
};

typedef struct {
    bool tx_busy;
    bool tx_data1;
    bool rx_data1;
    bool halt_in;
    bool halt_out;
    ep_response_t rx_response;
} endpoint_t;

static uint8_t ep0_dma[CONTROL_SIZE] __attribute__((aligned(4)));
#if CHBOOT_TRANS_USB_HID
static uint8_t hid_dma[2U * HID_SIZE] __attribute__((aligned(4)));
static struct {
    uint8_t buf[HID_RX_SIZE];
    uint16_t head;
    uint16_t used;
    uint8_t idle;
    bool tx_aborted;
} hid;
#endif
#if CHBOOT_TRANS_USB_UF2
static uint8_t msc_dma[2U * MSC_DMA_SIZE] __attribute__((aligned(4)));
#endif

static struct {
    bool started;
    uint8_t configuration;
    endpoint_t ep[EP_COUNT];
    struct {
        control_stage_t stage;
        const uint8_t *source;
        uint16_t remaining;
        bool zlp;
        uint8_t pending;
        uint8_t value;
        uint8_t reply[254];
    } control;
} usb;

static const uint8_t device_desc[] = {
    18U, DESC_DEVICE, 0x00U, 0x02U, 0U, 0U, 0U, CONTROL_SIZE,
    CHBOOT_TRANS_USB_VID & 0xFFU, CHBOOT_TRANS_USB_VID >> 8,
    CHBOOT_TRANS_USB_PID & 0xFFU, CHBOOT_TRANS_USB_PID >> 8,
    0x00U, 0x01U, 1U, 2U, 0U, 1U
};
#if CHBOOT_TRANS_USB_IS_HS
static const uint8_t qualifier_desc[] = {
    10U, DESC_QUALIFIER, 0x00U, 0x02U, 0U, 0U, 0U, CONTROL_SIZE, 1U, 0U
};
#endif
#if CHBOOT_TRANS_USB_HID
static const uint8_t report_desc[] = {
    0x06U, 0x00U, 0xFFU, 0x09U, 0x01U, 0xA1U, 0x01U,
    0x15U, 0x00U, 0x26U, 0xFFU, 0x00U, 0x75U, 0x08U, 0x95U, HID_SIZE,
    0x09U, 0x02U, 0x81U, 0x02U, 0x09U, 0x03U, 0x91U, 0x02U, 0xC0U
};
#define HID_DESC_OFFSET 18U
#endif
static const uint8_t config_desc[CONFIG_SIZE] = {
    9U, DESC_CONFIG, CONFIG_SIZE, 0U, INTERFACE_COUNT, 1U, 0U, 0x80U, 50U,
#if CHBOOT_TRANS_USB_HID
    9U, 4U, HID_INTERFACE, 0U, 2U, 0x03U, 0U, 0U, 0U,
    9U, DESC_HID, 0x11U, 0x01U, 0U, 1U, DESC_REPORT, sizeof(report_desc), 0U,
    7U, 5U, EP_IN | EP_HID, 0x03U, HID_SIZE, 0U, 1U,
    7U, 5U, EP_HID, 0x03U, HID_SIZE, 0U, 1U,
#endif
#if CHBOOT_TRANS_USB_UF2
    9U, 4U, MSC_INTERFACE, 0U, 2U, 0x08U, 0x06U, 0x50U, 0U,
    7U, 5U, EP_MSC, 0x02U, MSC_FS_SIZE, 0U, 0U,
    7U, 5U, EP_IN | EP_MSC, 0x02U, MSC_FS_SIZE, 0U, 0U,
#endif
};

#if CHBOOT_TRANS_USB_IS_HS
static volatile uint8_t *const tx_ctrl[EP_COUNT] = {
    &R8_U2EP0_TX_CTRL, &R8_U2EP1_TX_CTRL, &R8_U2EP2_TX_CTRL
};
static volatile uint8_t *const rx_ctrl[EP_COUNT] = {
    &R8_U2EP0_RX_CTRL, &R8_U2EP1_RX_CTRL, &R8_U2EP2_RX_CTRL
};
static volatile uint16_t *const tx_len[EP_COUNT] = {
    &R16_U2EP0_T_LEN, &R16_U2EP1_T_LEN, &R16_U2EP2_T_LEN
};
static volatile uint16_t *const rx_len[EP_COUNT] = {
    &R16_U2EP0_RX_LEN, &R16_U2EP1_RX_LEN, &R16_U2EP2_RX_LEN
};
static const uint8_t tx_response[] = { USBHS_UEP_T_RES_NAK, USBHS_UEP_T_RES_ACK, USBHS_UEP_T_RES_STALL };
static const uint8_t rx_response[] = { USBHS_UEP_R_RES_NAK, USBHS_UEP_R_RES_ACK, USBHS_UEP_R_RES_STALL };
#else
static volatile uint8_t *const ep_ctrl[EP_COUNT] = { &R8_UEP0_CTRL, &R8_UEP1_CTRL, &R8_UEP2_CTRL };
static volatile uint8_t *const tx_len[EP_COUNT] = { &R8_UEP0_T_LEN, &R8_UEP1_T_LEN, &R8_UEP2_T_LEN };
static const uint8_t tx_response[] = { UEP_T_RES_NAK, UEP_T_RES_ACK, UEP_T_RES_STALL };
static const uint8_t rx_response[] = { UEP_R_RES_NAK, UEP_R_RES_ACK, UEP_R_RES_STALL };
#endif

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | (uint16_t)p[1] << 8);
}

static void hw_tx(unsigned ep, ep_response_t response)
{
#if CHBOOT_TRANS_USB_IS_HS
    *tx_ctrl[ep] = USBHS_UEP_T_DONE | tx_response[response] |
        (usb.ep[ep].tx_data1 ? USBHS_UEP_T_TOG_DATA1 : 0U);
#else
    *ep_ctrl[ep] = (*ep_ctrl[ep] & (MASK_UEP_R_RES | RB_UEP_R_TOG)) |
        tx_response[response] | (usb.ep[ep].tx_data1 ? RB_UEP_T_TOG : 0U);
#endif
}

static void hw_rx(unsigned ep, ep_response_t response)
{
    usb.ep[ep].rx_response = response;
#if CHBOOT_TRANS_USB_IS_HS
    *rx_ctrl[ep] = USBHS_UEP_R_DONE | rx_response[response] |
        (usb.ep[ep].rx_data1 ? USBHS_UEP_R_TOG_DATA1 : 0U);
#else
    *ep_ctrl[ep] = (*ep_ctrl[ep] & (MASK_UEP_T_RES | RB_UEP_T_TOG)) |
        rx_response[response] | (usb.ep[ep].rx_data1 ? RB_UEP_R_TOG : 0U);
#endif
}

#if CHBOOT_TRANS_USB_IS_HS
/* DONE is RW0. Release the DMA buffer after servicing its direction. */
static void hw_clear_tx_done(unsigned ep)
{
    *tx_ctrl[ep] &= (uint8_t)~(USBHS_UEP_T_DONE | USBHS_UEP_T_NAK_ACT);
}

static void hw_clear_rx_done(unsigned ep)
{
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    *rx_ctrl[ep] &= (uint8_t)~(USBHS_UEP_R_DONE | USBHS_UEP_R_NAK_ACT);
}
#endif

static void refresh_rx(unsigned ep, ep_response_t response)
{
    if (usb.ep[ep].rx_response != response) {
        hw_rx(ep, response);
    }
}

static void arm_tx(unsigned ep, unsigned len)
{
    usb.ep[ep].tx_busy = true;
    *tx_len[ep] = len;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    hw_tx(ep, RESP_ACK);
}

static void halt_endpoint(unsigned ep, bool in, bool halt)
{
    endpoint_t *endpoint = &usb.ep[ep];

    if (in) {
#if CHBOOT_TRANS_USB_HID
        if (ep == EP_HID && endpoint->tx_busy) {
            hid.tx_aborted = true;
        }
#endif
        endpoint->halt_in = halt;
        endpoint->tx_busy = false;
        if (!halt) {
            endpoint->tx_data1 = false;
        }
        hw_tx(ep, halt ? RESP_STALL : RESP_NAK);
    } else {
        endpoint->halt_out = halt;
        if (!halt) {
            endpoint->rx_data1 = false;
        }
        hw_rx(ep, halt ? RESP_STALL : RESP_NAK);
    }
}

static void reset_endpoint(unsigned ep)
{
    halt_endpoint(ep, true, false);
    halt_endpoint(ep, false, false);
#if CHBOOT_TRANS_USB_IS_HS
    hw_clear_tx_done(ep);
    hw_clear_rx_done(ep);
#endif
}

#if CHBOOT_TRANS_USB_IS_HS
static bool high_speed(void)
{
    return (R8_USB2_MIS_ST & USBHS_UDMS_HS_MOD) != 0U;
}
#endif

static void hw_endpoints(void)
{
#if CHBOOT_TRANS_USB_IS_HS
    uint16_t enabled = RB_EP0_EN;

    R16_U2EP_T_TOG_AUTO = 0U;
    R16_U2EP_R_TOG_AUTO = 0U;
    R8_U2EP_T_BURST = 0U;
    R8_U2EP_R_BURST = 0U;
    R8_U2EP_R_RES_MODE = 0U;
    R32_U2EP_AF_MODE = 0U;
    R32_U2EP0_MAX_LEN = CONTROL_SIZE;
    R32_U2EP0_DMA = (uintptr_t)ep0_dma;
#if CHBOOT_TRANS_USB_HID
    enabled |= RB_EP1_EN;
    R32_U2EP1_MAX_LEN = HID_SIZE;
    R32_U2EP1_RX_DMA = (uintptr_t)hid_dma;
    R32_U2EP1_TX_DMA = (uintptr_t)(hid_dma + HID_SIZE);
#endif
#if CHBOOT_TRANS_USB_UF2
    enabled |= RB_EP2_EN;
    R32_U2EP2_MAX_LEN = high_speed() ? MSC_HS_SIZE : MSC_FS_SIZE;
    R32_U2EP2_RX_DMA = (uintptr_t)msc_dma;
    R32_U2EP2_TX_DMA = (uintptr_t)(msc_dma + MSC_DMA_SIZE);
#endif
    R16_U2EP_TX_EN = enabled;
    R16_U2EP_RX_EN = enabled;
#else
    R8_UEP4_1_MOD = 0U;
    R8_UEP2_3_MOD = 0U;
    R8_UEP567_MOD = 0U;
    R32_UEP0_DMA = (uintptr_t)ep0_dma;
#if CHBOOT_TRANS_USB_HID
    R8_UEP4_1_MOD = RB_UEP1_RX_EN | RB_UEP1_TX_EN;
    R32_UEP1_DMA = (uintptr_t)hid_dma;
#endif
#if CHBOOT_TRANS_USB_UF2
    R8_UEP2_3_MOD = RB_UEP2_RX_EN | RB_UEP2_TX_EN;
    R32_UEP2_DMA = (uintptr_t)msc_dma;
#endif
#endif
}

static void hw_attach(void)
{
#if CHBOOT_TRANS_USB_IS_HS
    PFIC_DisableIRQ(USB_IRQn);
    PFIC_DisableIRQ(USB2_DEVICE_IRQn);
    R16_PIN_CONFIG &= (uint16_t)~(RB_PIN_USB_EN | RB_UDP_PU_EN | RB_PIN_USB2_EN);
    if ((R8_SLP_CLK_OFF1 & RB_SLP_CLK_USB) == 0U) {
        R8_USB_INT_EN = 0U;
        R8_USB_CTRL = 0U;
        R8_UDEV_CTRL = 0U;
    }
    sys_safe_access_enable();
    R8_SLP_CLK_OFF1 &= (uint8_t)~RB_SLP_CLK_USB2;
    sys_safe_access_disable();

    R8_USB2_INT_EN = 0U;
    R8_USB2_CTRL = USBHS_UD_RST_LINK | USBHS_UD_RST_SIE | USBHS_UD_CLR_ALL;
    R8_USBHS_PLL_CTRL = 0U;
    chboot_port_delay_ms(10U);
    R8_USBHS_PLL_CTRL = USBHS_PLL_EN;
    R8_USB2_CTRL = USBHS_UD_RST_LINK | USBHS_UD_PHY_SUSPENDM;
    R8_USB2_BASE_MODE = USBHS_UD_SPEED_HIGH;
    R8_USB2_TEST_MODE = 0U;
    R8_USB2_INT_EN = USBHS_UDIE_BUS_RST | USBHS_UDIE_TRANSFER | USBHS_UDIE_LINK_RDY;
#else
    PFIC_DisableIRQ(USB_IRQn);
    sys_safe_access_enable();
    R8_SLP_CLK_OFF1 &= (uint8_t)~RB_SLP_CLK_USB;
    sys_safe_access_disable();

    R8_USB_CTRL = RB_UC_RESET_SIE | RB_UC_CLR_ALL;
    R8_USB_CTRL = 0U;
    R8_USB_DEV_AD = 0U;
    R8_USB_INT_FG = 0xFFU;
    R8_USB_INT_EN = RB_UIE_BUS_RST | RB_UIE_TRANSFER;
    R8_UDEV_CTRL = RB_UD_PD_DIS;
#endif
}

static void hw_connect(void)
{
#if CHBOOT_TRANS_USB_IS_HS
    R16_PIN_CONFIG |= RB_PIN_USB2_EN;
    R8_USB2_CTRL = USBHS_UD_DEV_EN | USBHS_UD_DMA_EN | USBHS_UD_PHY_SUSPENDM;
#else
    R16_PIN_CONFIG = (R16_PIN_CONFIG & (uint16_t)~RB_UDP_PU_EN) | RB_PIN_USB_EN;
    R8_UDEV_CTRL = RB_UD_PD_DIS | RB_UD_PORT_EN;
    R8_USB_CTRL = RB_UC_DEV_PU_EN | RB_UC_INT_BUSY | RB_UC_DMA_EN;
#endif
}

static void hw_detach(void)
{
#if CHBOOT_TRANS_USB_IS_HS
    R8_USB2_INT_EN = 0U;
    R8_USB2_CTRL = USBHS_UD_RST_LINK | USBHS_UD_RST_SIE;
    R8_USB2_CTRL = 0U;
    R16_PIN_CONFIG &= (uint16_t)~RB_PIN_USB2_EN;
    R8_USBHS_PLL_CTRL &= (uint8_t)~USBHS_PLL_EN;
    PFIC_ClearPendingIRQ(USB2_DEVICE_IRQn);
#else
    R8_USB_INT_EN = 0U;
    R8_UDEV_CTRL = RB_UD_PD_DIS;
    R8_USB_CTRL = 0U;
    R16_PIN_CONFIG &= (uint16_t)~(RB_PIN_USB_EN | RB_UDP_PU_EN);
    PFIC_ClearPendingIRQ(USB_IRQn);
#endif
}

static void hw_address(uint8_t address)
{
#if CHBOOT_TRANS_USB_IS_HS
    R8_USB2_DEV_AD = address;
#else
    R8_USB_DEV_AD = address;
#endif
}

#if CHBOOT_TRANS_USB_HID
static void hid_arm_out(void)
{
    if (usb.configuration != 0U && !usb.ep[EP_HID].halt_out) {
        refresh_rx(EP_HID, hid.used <= HID_RX_SIZE - HID_SIZE ? RESP_ACK : RESP_NAK);
    }
}

static bool hid_input(const uint8_t *buf, uint16_t len)
{
    unsigned i;

    if (len > HID_SIZE || len > HID_RX_SIZE - hid.used) {
        return false;
    }
    for (i = 0U; i < len; ++i) {
        hid.buf[(hid.head + hid.used + i) % HID_RX_SIZE] = buf[i];
    }
    hid.used += len;
    return true;
}
#endif

#if CHBOOT_TRANS_USB_UF2
#define CBW_SIZE 31U
#define CSW_SIZE 13U
#define CBW_SIGNATURE 0x43425355UL
#define CSW_SIGNATURE 0x53425355UL
#define MSC_QUIET_MS 250U
#define MSC_COMMAND_TIMEOUT_MS 30000U

typedef enum {
    MSC_CBW,
    MSC_DATA_IN,
    MSC_DATA_OUT,
    MSC_ZLP,
    MSC_CSW,
    MSC_RESET_REQUIRED
} msc_stage_t;

typedef enum {
    SCSI_NONE,
    SCSI_IN,
    SCSI_OUT
} scsi_direction_t;

enum {
    CSW_OK,
    CSW_ERROR,
    CSW_PHASE
};

static struct {
    msc_stage_t stage;
    uint32_t tag;
    uint32_t residue;
    uint32_t remaining;
    uint32_t lba;
    uint32_t last_ms;
    uint16_t offset;
    uint8_t status;
    uint8_t sense_key;
    uint8_t sense_asc;
    bool read_sectors;
    uint8_t data[CHBOOT_UF2_SECTOR_SIZE];
} msc;

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)le16(p) | (uint32_t)le16(p + 2U) << 16;
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)be16(p) << 16 | be16(p + 2U);
}

static void put_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void put_be32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static uint16_t msc_packet_size(void)
{
#if CHBOOT_TRANS_USB_IS_HS
    return high_speed() ? MSC_HS_SIZE : MSC_FS_SIZE;
#else
    return MSC_FS_SIZE;
#endif
}

static void msc_arm_out(void)
{
    const bool ready = msc.stage == MSC_CBW || msc.stage == MSC_DATA_OUT;

    if (usb.configuration != 0U && !usb.ep[EP_MSC].halt_out) {
        refresh_rx(EP_MSC, ready ? RESP_ACK : RESP_NAK);
    }
}

static void msc_reset(void)
{
    if (chboot_uf2_poll() == CHBOOT_UF2_ACTIVE) {
        chboot_uf2_abort();
    }
    msc.stage = MSC_CBW;
    msc.last_ms = chboot_port_get_tick_ms();
    usb.ep[EP_MSC].tx_busy = false;
    hw_tx(EP_MSC, usb.ep[EP_MSC].halt_in ? RESP_STALL : RESP_NAK);
    msc_arm_out();
}

static void msc_needs_reset(void)
{
    msc.stage = MSC_RESET_REQUIRED;
    halt_endpoint(EP_MSC, true, true);
    halt_endpoint(EP_MSC, false, true);
}

static bool msc_busy(void)
{
    return msc.stage != MSC_CBW && msc.stage != MSC_RESET_REQUIRED;
}

static void scsi_error(uint8_t key, uint8_t asc)
{
    msc.sense_key = key;
    msc.sense_asc = asc;
    msc.status = CSW_ERROR;
}

static uint32_t scsi_reply(uint32_t size, uint32_t allocation, scsi_direction_t *direction)
{
    *direction = SCSI_IN;
    return size < allocation ? size : allocation;
}

static uint32_t scsi_command(const uint8_t *cdb, uint8_t length, uint8_t lun, scsi_direction_t *direction)
{
    static const uint8_t inquiry[] = {
        0x00U, 0x80U, 0x04U, 0x02U, 31U, 0U, 0U, 0U,
        'C', 'H', 'B', 'o', 'o', 't', ' ', ' ',
        'F', 'i', 'r', 'm', 'w', 'a', 'r', 'e', ' ', 'U', 'p', 'd', 'a', 't', 'e', ' ',
        '1', '.', '0', '0'
    };
    uint32_t blocks;
    uint8_t minimum = cdb[0] < 0x20U ? 6U : 10U;

    if (lun != 0U || length < minimum) {
        scsi_error(0x05U, lun != 0U ? 0x25U : 0x24U);
        return 0U;
    }
    memset(msc.data, 0, 36U);
    switch (cdb[0]) {
    case 0x00U: /* TEST UNIT READY */
    case 0x1BU: /* START STOP UNIT */
    case 0x1EU: /* PREVENT ALLOW MEDIUM REMOVAL */
    case 0x35U: /* SYNCHRONIZE CACHE(10) */
        return 0U;
    case 0x03U: /* REQUEST SENSE */
        msc.data[0] = 0x70U;
        msc.data[2] = msc.sense_key;
        msc.data[7] = 10U;
        msc.data[12] = msc.sense_asc;
        msc.sense_key = 0U;
        msc.sense_asc = 0U;
        return scsi_reply(18U, cdb[4], direction);
    case 0x12U: /* INQUIRY */
        if (cdb[1] == 0U && cdb[2] == 0U) {
            memcpy(msc.data, inquiry, sizeof(inquiry));
            return scsi_reply(sizeof(inquiry), be16(cdb + 3U), direction);
        }
        if (cdb[1] == 1U && cdb[2] == 0U) {
            msc.data[3] = 1U;
            return scsi_reply(5U, be16(cdb + 3U), direction);
        }
        scsi_error(0x05U, 0x24U);
        return 0U;
    case 0x1AU: /* MODE SENSE(6) */
        msc.data[0] = 3U;
        return scsi_reply(4U, cdb[4], direction);
    case 0x23U: /* READ FORMAT CAPACITIES */
        msc.data[3] = 8U;
        put_be32(msc.data + 4U, CHBOOT_UF2_SECTOR_COUNT);
        put_be32(msc.data + 8U, 0x02000000UL | CHBOOT_UF2_SECTOR_SIZE);
        return scsi_reply(12U, be16(cdb + 7U), direction);
    case 0x25U: /* READ CAPACITY(10) */
        if (be32(cdb + 2U) != 0U || cdb[8] != 0U) {
            scsi_error(0x05U, 0x24U);
            return 0U;
        }
        put_be32(msc.data, CHBOOT_UF2_SECTOR_COUNT - 1U);
        put_be32(msc.data + 4U, CHBOOT_UF2_SECTOR_SIZE);
        return scsi_reply(8U, 8U, direction);
    case 0x28U: /* READ(10) */
    case 0x2AU: /* WRITE(10) */
        msc.lba = be32(cdb + 2U);
        blocks = be16(cdb + 7U);
        if (blocks != 0U && (msc.lba >= CHBOOT_UF2_SECTOR_COUNT ||
            blocks > CHBOOT_UF2_SECTOR_COUNT - msc.lba)) {
            scsi_error(0x05U, 0x21U);
            return 0U;
        }
        msc.read_sectors = cdb[0] == 0x28U;
        *direction = msc.read_sectors ? SCSI_IN : SCSI_OUT;
        return blocks * CHBOOT_UF2_SECTOR_SIZE;
    case 0x5AU: /* MODE SENSE(10) */
        msc.data[1] = 6U;
        return scsi_reply(8U, be16(cdb + 7U), direction);
    default:
        scsi_error(0x05U, 0x20U);
        return 0U;
    }
}

static void msc_cbw(uint16_t len)
{
    uint32_t size;
    scsi_direction_t direction = SCSI_NONE;
    bool host_in;

    if (len != CBW_SIZE || le32(msc_dma) != CBW_SIGNATURE || (msc_dma[12] & 0x7FU) != 0U ||
        msc_dma[13] > 15U || msc_dma[14] == 0U || msc_dma[14] > 16U) {
        msc_needs_reset();
        return;
    }
    msc.tag = le32(msc_dma + 4U);
    msc.residue = le32(msc_dma + 8U);
    host_in = (msc_dma[12] & EP_IN) != 0U;
    msc.offset = 0U;
    msc.status = CSW_OK;
    msc.read_sectors = false;
    msc.stage = MSC_CSW;
    size = scsi_command(msc_dma + 15U, msc_dma[14], msc_dma[13], &direction);
    if (msc.residue == 0U) {
        if (size != 0U) {
            msc.status = CSW_PHASE;
        }
    } else if (host_in && direction != SCSI_OUT) {
        msc.remaining = size < msc.residue ? size : msc.residue;
        if (size > msc.residue) {
            msc.status = CSW_PHASE;
        }
        msc.stage = msc.remaining == 0U ? MSC_ZLP : MSC_DATA_IN;
    } else if (!host_in && direction == SCSI_OUT && size == msc.residue) {
        msc.remaining = size;
        msc.stage = MSC_DATA_OUT;
    } else {
        if (size != 0U) {
            msc.status = CSW_PHASE;
        }
        halt_endpoint(EP_MSC, host_in, true);
    }
}

static void msc_out(uint16_t len)
{
    msc.last_ms = chboot_port_get_tick_ms();
    if (msc.stage == MSC_CBW) {
        msc_cbw(len);
    } else if (msc.stage == MSC_DATA_OUT) {
        if (len > msc_packet_size() || len > msc.remaining ||
            len > CHBOOT_UF2_SECTOR_SIZE - msc.offset ||
            (len < msc_packet_size() && len < msc.remaining)) {
            msc.status = CSW_PHASE;
            msc.stage = MSC_CSW;
            halt_endpoint(EP_MSC, false, true);
            return;
        }
        memcpy(msc.data + msc.offset, msc_dma, len);
        msc.offset += len;
        msc.remaining -= len;
        if (msc.offset == CHBOOT_UF2_SECTOR_SIZE) {
            if (msc.status == CSW_OK) {
                if (chboot_uf2_write_sector(msc.lba, msc.data) == CHBOOT_OK) {
                    msc.residue -= CHBOOT_UF2_SECTOR_SIZE;
                } else {
                    scsi_error(0x03U, 0x0CU);
                }
            }
            ++msc.lba;
            msc.offset = 0U;
        }
        if (msc.remaining == 0U) {
            msc.stage = MSC_CSW;
        }
    }
}

static void msc_in_done(void)
{
    msc.last_ms = chboot_port_get_tick_ms();
    if (msc.stage == MSC_DATA_IN) {
        uint16_t len = *tx_len[EP_MSC];

        msc.offset += len;
        msc.remaining -= len;
        msc.residue -= len;
        if (msc.offset == CHBOOT_UF2_SECTOR_SIZE) {
            msc.offset = 0U;
            ++msc.lba;
        }
        if (msc.remaining == 0U) {
            msc.stage = msc.residue != 0U && len == msc_packet_size() ? MSC_ZLP : MSC_CSW;
        }
    } else if (msc.stage == MSC_ZLP) {
        msc.stage = MSC_CSW;
    } else if (msc.stage == MSC_CSW) {
        if (msc.status == CSW_PHASE) {
            msc_needs_reset();
        } else {
            msc.stage = MSC_CBW;
        }
    }
}

static void msc_service(void)
{
    uint8_t *out = msc_dma + MSC_DMA_SIZE;
    uint16_t packet = msc_packet_size();
    uint16_t len;

    if (msc_busy() && chboot_port_get_tick_ms() - msc.last_ms >= MSC_COMMAND_TIMEOUT_MS) {
        msc_needs_reset();
        return;
    }
    if (usb.configuration == 0U || usb.ep[EP_MSC].tx_busy || usb.ep[EP_MSC].halt_in) {
        return;
    }
    if (msc.stage == MSC_DATA_IN) {
        if (msc.read_sectors && msc.offset == 0U &&
            chboot_uf2_read_sector(msc.lba, msc.data) != CHBOOT_OK) {
            scsi_error(0x03U, 0x11U);
            msc.stage = MSC_ZLP;
            return;
        }
        len = msc.remaining < packet ? (uint16_t)msc.remaining : packet;
        memcpy(out, msc.data + msc.offset, len);
        /* Advance on ACK so a halted IN can retry the same packet. */
        arm_tx(EP_MSC, len);
    } else if (msc.stage == MSC_ZLP) {
        arm_tx(EP_MSC, 0U);
    } else if (msc.stage == MSC_CSW) {
        put_le32(out, CSW_SIGNATURE);
        put_le32(out + 4U, msc.tag);
        put_le32(out + 8U, msc.residue);
        out[12] = msc.status;
        arm_tx(EP_MSC, CSW_SIZE);
    }
}
#endif

static void configure(uint8_t config)
{
    unsigned ep;

    usb.configuration = config;
    for (ep = 1U; ep < EP_COUNT; ++ep) {
        reset_endpoint(ep);
    }
#if CHBOOT_TRANS_USB_HID
    hid.head = 0U;
    hid.used = 0U;
    hid.idle = 0U;
    hid_arm_out();
#endif
#if CHBOOT_TRANS_USB_UF2
#if CHBOOT_TRANS_USB_IS_HS
    R32_U2EP2_MAX_LEN = msc_packet_size();
#endif
    msc.sense_key = 0U;
    msc.sense_asc = 0U;
    msc_reset();
#endif
}

static void reset_interface(uint8_t index)
{
    const unsigned ep = CHBOOT_TRANS_USB_HID && index == HID_INTERFACE ? EP_HID : EP_MSC;

    reset_endpoint(ep);
#if CHBOOT_TRANS_USB_HID
    if (ep == EP_HID) {
        hid_arm_out();
    }
#endif
#if CHBOOT_TRANS_USB_UF2
    if (ep == EP_MSC) {
        msc_reset();
    }
#endif
}

static void bus_reset(void)
{
    memset(&usb.control, 0, sizeof(usb.control));
    memset(&usb.ep[EP_CONTROL], 0, sizeof(usb.ep[EP_CONTROL]));
    hw_address(0U);
    hw_endpoints();
    hw_tx(EP_CONTROL, RESP_NAK);
    hw_rx(EP_CONTROL, RESP_ACK);
#if CHBOOT_TRANS_USB_IS_HS
    hw_clear_tx_done(EP_CONTROL);
    hw_clear_rx_done(EP_CONTROL);
#endif
    configure(0U);
}

static bool control_data_valid(void)
{
    /* A latched SETUP already owns EP0 DMA. */
#if CHBOOT_TRANS_USB_IS_HS
    const uint8_t setup_pending = USBHS_UEP_R_DONE | USBHS_UEP_R_SETUP_IS;

    return (*rx_ctrl[EP_CONTROL] & setup_pending) != setup_pending;
#else
    return (R8_USB_INT_ST & RB_UIS_SETUP_ACT) == 0U;
#endif
}

static void control_idle(void)
{
    usb.control.stage = CTRL_IDLE;
    if (control_data_valid()) {
        hw_rx(EP_CONTROL, RESP_ACK);
    }
}

static void control_stall(void)
{
    usb.control.stage = CTRL_IDLE;
    usb.ep[EP_CONTROL].tx_busy = false;
    hw_tx(EP_CONTROL, RESP_STALL);
    hw_rx(EP_CONTROL, RESP_STALL);
}

static void control_next_in(void)
{
    uint16_t len = usb.control.remaining;

    if (len > CONTROL_SIZE) {
        len = CONTROL_SIZE;
    }
    if (len != 0U) {
        memcpy(ep0_dma, usb.control.source, len);
        usb.control.source += len;
        usb.control.remaining -= len;
        arm_tx(EP_CONTROL, len);
    } else if (usb.control.zlp) {
        usb.control.zlp = false;
        arm_tx(EP_CONTROL, 0U);
    } else {
        usb.control.stage = CTRL_STATUS_OUT;
        hw_rx(EP_CONTROL, RESP_ACK);
    }
}

static void control_ack(void)
{
    usb.control.stage = CTRL_STATUS_IN;
    arm_tx(EP_CONTROL, 0U);
}

static void control_reply(const uint8_t *source, uint16_t size, uint16_t requested)
{
    if (requested == 0U) {
        control_ack();
        return;
    }
    usb.control.source = source;
    usb.control.remaining = size < requested ? size : requested;
    usb.control.zlp = size < requested && size % CONTROL_SIZE == 0U;
    usb.control.stage = CTRL_DATA_IN;
    control_next_in();
}

static uint16_t string_desc(const char *source)
{
    const uint8_t *p = (const uint8_t *)source;
    uint8_t *out = usb.control.reply;
    uint16_t len = 2U;
    uint32_t code;
    uint32_t minimum;
    unsigned extra;

    while (*p != 0U && len < sizeof(usb.control.reply)) {
        code = *p++;
        minimum = 0U;
        extra = 0U;
        if (code >= 0xF0U && code <= 0xF4U) {
            code &= 0x07U;
            extra = 3U;
            minimum = 0x10000U;
        } else if (code >= 0xE0U && code <= 0xEFU) {
            code &= 0x0FU;
            extra = 2U;
            minimum = 0x800U;
        } else if (code >= 0xC2U && code <= 0xDFU) {
            code &= 0x1FU;
            extra = 1U;
            minimum = 0x80U;
        } else if (code >= 0x80U) {
            code = 0xFFFDU;
        }
        while (extra != 0U && (*p & 0xC0U) == 0x80U) {
            code = (code << 6) | (*p++ & 0x3FU);
            --extra;
        }
        if (extra != 0U || code < minimum || code > 0x10FFFFU ||
            (code >= 0xD800U && code <= 0xDFFFU)) {
            code = 0xFFFDU;
        }
        if (code >= 0x10000U) {
            if (len + 4U > sizeof(usb.control.reply)) {
                break;
            }
            code -= 0x10000U;
            out[len++] = (uint8_t)(code >> 10);
            out[len++] = (uint8_t)(0xD8U | (code >> 18));
            code = 0xDC00U | (code & 0x3FFU);
        }
        out[len++] = (uint8_t)code;
        out[len++] = (uint8_t)(code >> 8);
    }
    out[0] = (uint8_t)len;
    out[1] = DESC_STRING;
    return len;
}

static bool get_descriptor(uint8_t type, uint16_t value, uint16_t index, uint16_t length)
{
    static const uint8_t language[] = { 4U, DESC_STRING, 0x09U, 0x04U };
    uint8_t desc_type = (uint8_t)(value >> 8);
    uint8_t number = (uint8_t)value;
    uint16_t size;

#if CHBOOT_TRANS_USB_HID
    if (type == 0x81U && index == HID_INTERFACE && number == 0U) {
        if (desc_type == DESC_REPORT) {
            control_reply(report_desc, sizeof(report_desc), length);
            return true;
        }
        if (desc_type == DESC_HID) {
            control_reply(config_desc + HID_DESC_OFFSET, 9U, length);
            return true;
        }
    }
#endif
    if (type != 0x80U || (desc_type != DESC_STRING && (number != 0U || index != 0U))) {
        return false;
    }
    switch (desc_type) {
    case DESC_DEVICE:
        control_reply(device_desc, sizeof(device_desc), length);
        return true;
    case DESC_CONFIG:
#if CHBOOT_TRANS_USB_IS_HS
    case DESC_OTHER_SPEED: {
        bool hs = high_speed() != (desc_type == DESC_OTHER_SPEED);
        uint8_t *buf = usb.control.reply;

        memcpy(buf, config_desc, sizeof(config_desc));
        buf[1] = desc_type;
        if (hs) {
#if CHBOOT_TRANS_USB_HID
            buf[HID_DESC_OFFSET + 15U] = 4U;
            buf[HID_DESC_OFFSET + 22U] = 4U;
#endif
#if CHBOOT_TRANS_USB_UF2
            buf[CONFIG_SIZE - 10U] = MSC_HS_SIZE & 0xFFU;
            buf[CONFIG_SIZE - 9U] = MSC_HS_SIZE >> 8;
            buf[CONFIG_SIZE - 3U] = MSC_HS_SIZE & 0xFFU;
            buf[CONFIG_SIZE - 2U] = MSC_HS_SIZE >> 8;
#endif
        }
        control_reply(buf, CONFIG_SIZE, length);
        return true;
    }
    case DESC_QUALIFIER:
        control_reply(qualifier_desc, sizeof(qualifier_desc), length);
        return true;
#else
        control_reply(config_desc, CONFIG_SIZE, length);
        return true;
#endif
    case DESC_STRING:
        if (number == 0U) {
            control_reply(language, sizeof(language), length);
            return true;
        }
        if (number > 2U || (index != 0U && index != 0x0409U)) {
            return false;
        }
        size = string_desc(number == 1U ? "CHBoot" : CHBOOT_TRANS_USB_PRODUCT_NAME);
        control_reply(usb.control.reply, size, length);
        return true;
    default:
        return false;
    }
}

static bool valid_endpoint(uint16_t index)
{
    unsigned ep = index & 0x0FU;

    if ((index & ~0x8FU) != 0U) {
        return false;
    }
    return ep == EP_CONTROL || (usb.configuration != 0U &&
        ((CHBOOT_TRANS_USB_HID && ep == EP_HID) || (CHBOOT_TRANS_USB_UF2 && ep == EP_MSC)));
}

static bool standard_request(uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t length)
{
    unsigned ep = index & 0x0FU;
    bool in = (index & EP_IN) != 0U;
    uint8_t *reply = usb.control.reply;

    switch (request) {
    case 0x00U: /* GET_STATUS */
        if (value != 0U || length != 2U) {
            return false;
        }
        if (type == 0x80U && index == 0U) {
            reply[0] = 0U;
        } else if (type == 0x81U && index < INTERFACE_COUNT && usb.configuration != 0U) {
            reply[0] = 0U;
        } else if (type == 0x82U && valid_endpoint(index)) {
            reply[0] = in ? usb.ep[ep].halt_in : usb.ep[ep].halt_out;
        } else {
            return false;
        }
        reply[1] = 0U;
        control_reply(reply, 2U, length);
        return true;
    case 0x01U: /* CLEAR_FEATURE */
    case 0x03U: /* SET_FEATURE */
        if (type == 0x02U && value == 0U && length == 0U && ep != EP_CONTROL && valid_endpoint(index)) {
            bool halt = request == 0x03U;

#if CHBOOT_TRANS_USB_UF2
            /* BOT reset must precede clearing a recovery halt. */
            halt = halt || (ep == EP_MSC && msc.stage == MSC_RESET_REQUIRED);
#endif
            halt_endpoint(ep, in, halt);
#if CHBOOT_TRANS_USB_HID
            hid_arm_out();
#endif
#if CHBOOT_TRANS_USB_UF2
            msc_arm_out();
#endif
            control_ack();
            return true;
        }
        return false;
    case 0x05U: /* SET_ADDRESS */
        if (type == 0U && value < 128U && index == 0U && length == 0U && usb.configuration == 0U) {
            usb.control.pending = CTRL_APPLY_ADDRESS;
            usb.control.value = (uint8_t)value;
            control_ack();
            return true;
        }
        return false;
    case 0x06U: /* GET_DESCRIPTOR */
        return get_descriptor(type, value, index, length);
    case 0x08U: /* GET_CONFIGURATION */
        if (type == 0x80U && value == 0U && index == 0U && length == 1U) {
            reply[0] = usb.configuration;
            control_reply(reply, 1U, length);
            return true;
        }
        return false;
    case 0x09U: /* SET_CONFIGURATION */
        if (type == 0U && value <= 1U && index == 0U && length == 0U) {
            usb.control.pending = CTRL_APPLY_CONFIGURATION;
            usb.control.value = (uint8_t)value;
            control_ack();
            return true;
        }
        return false;
    case 0x0AU: /* GET_INTERFACE */
        if (type == 0x81U && value == 0U && index < INTERFACE_COUNT && length == 1U && usb.configuration != 0U) {
            reply[0] = 0U;
            control_reply(reply, 1U, length);
            return true;
        }
        return false;
    case 0x0BU: /* SET_INTERFACE */
        if (type == 0x01U && value == 0U && index < INTERFACE_COUNT && length == 0U && usb.configuration != 0U) {
            usb.control.pending = CTRL_APPLY_INTERFACE;
            usb.control.value = (uint8_t)index;
            control_ack();
            return true;
        }
        return false;
    default:
        return false;
    }
}

static bool class_request(uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t length)
{
    if (usb.configuration == 0U) {
        return false;
    }
#if CHBOOT_TRANS_USB_HID
    if (index == HID_INTERFACE) {
        if (type == 0xA1U && request == 0x02U && value == 0U && length == 1U) {
            usb.control.reply[0] = hid.idle;
            control_reply(usb.control.reply, 1U, length);
            return true;
        }
        if (type == 0x21U && request == 0x0AU && (uint8_t)value == 0U && length == 0U) {
            hid.idle = (uint8_t)(value >> 8);
            control_ack();
            return true;
        }
        if (type == 0xA1U && request == 0x01U && value == 0x0100U) {
            memset(usb.control.reply, 0, HID_SIZE);
            control_reply(usb.control.reply, HID_SIZE, length);
            return true;
        }
        if (type == 0x21U && request == 0x09U && value == 0x0200U && length != 0U && length <= HID_SIZE) {
            usb.control.stage = CTRL_DATA_OUT;
            usb.control.remaining = length;
            hw_rx(EP_CONTROL, RESP_ACK);
            return true;
        }
    }
#endif
#if CHBOOT_TRANS_USB_UF2
    if (index == MSC_INTERFACE && value == 0U) {
        if (type == 0xA1U && request == 0xFEU && length == 1U) {
            usb.control.reply[0] = 0U;
            control_reply(usb.control.reply, 1U, length);
            return true;
        }
        if (type == 0x21U && request == 0xFFU && length == 0U) {
            msc_reset();
            control_ack();
            return true;
        }
    }
#endif
    return false;
}

static void setup(void)
{
    uint8_t type = ep0_dma[0];
    uint8_t request = ep0_dma[1];
    uint16_t value = le16(ep0_dma + 2U);
    uint16_t index = le16(ep0_dma + 4U);
    uint16_t length = le16(ep0_dma + 6U);
    bool handled = false;

    usb.control.stage = CTRL_IDLE;
    usb.control.pending = CTRL_APPLY_NONE;
    usb.ep[EP_CONTROL].tx_busy = false;
    usb.ep[EP_CONTROL].tx_data1 = true;
    usb.ep[EP_CONTROL].rx_data1 = true;
    hw_tx(EP_CONTROL, RESP_NAK);
    hw_rx(EP_CONTROL, RESP_NAK);
    if ((type & 0x60U) == 0U) {
        handled = standard_request(type, request, value, index, length);
    } else if ((type & 0x60U) == 0x20U) {
        handled = class_request(type, request, value, index, length);
    }
    if (!handled) {
        control_stall();
    }
}

static void control_out(uint16_t len)
{
#if CHBOOT_TRANS_USB_HID
    if (usb.control.stage == CTRL_DATA_OUT && len == usb.control.remaining && hid_input(ep0_dma, len)) {
        hid_arm_out();
        control_ack();
        return;
    }
#endif
    if (usb.control.stage == CTRL_STATUS_OUT && len == 0U) {
        control_idle();
    } else {
        control_stall();
    }
}

static void in_done(unsigned ep)
{
    endpoint_t *endpoint = &usb.ep[ep];

    if (!endpoint->tx_busy) {
        hw_tx(ep, endpoint->halt_in ? RESP_STALL : RESP_NAK);
        return;
    }
    endpoint->tx_busy = false;
    endpoint->tx_data1 = !endpoint->tx_data1;
    hw_tx(ep, RESP_NAK);
    if (ep == EP_CONTROL) {
        if (usb.control.stage == CTRL_DATA_IN) {
            if (control_data_valid()) {
                control_next_in();
            }
        } else if (usb.control.stage == CTRL_STATUS_IN) {
            switch (usb.control.pending) {
            case CTRL_APPLY_ADDRESS:
                hw_address(usb.control.value);
                break;
            case CTRL_APPLY_CONFIGURATION:
                configure(usb.control.value);
                break;
            case CTRL_APPLY_INTERFACE:
                reset_interface(usb.control.value);
                break;
            default:
                break;
            }
            control_idle();
        }
    }
#if CHBOOT_TRANS_USB_UF2
    else if (ep == EP_MSC) {
        msc_in_done();
        msc_arm_out();
    }
#endif
}

static void out_done(unsigned ep, uint16_t len)
{
    usb.ep[ep].rx_data1 = !usb.ep[ep].rx_data1;
    hw_rx(ep, RESP_NAK);
    if (ep == EP_CONTROL) {
        if (control_data_valid()) {
            control_out(len);
        }
    }
#if CHBOOT_TRANS_USB_HID
    else if (ep == EP_HID) {
        (void)hid_input(hid_dma, len);
        hid_arm_out();
    }
#endif
#if CHBOOT_TRANS_USB_UF2
    else if (ep == EP_MSC) {
        msc_out(len);
        msc_arm_out();
    }
#endif
}

static bool hw_event(void)
{
    unsigned ep;

#if CHBOOT_TRANS_USB_IS_HS
    const uint8_t flags = R8_USB2_INT_FG;
    const uint8_t w1c = flags & (uint8_t)~USBHS_UDIF_TRANSFER;

    if ((flags & USBHS_UDIF_BUS_RST) != 0U) {
        bus_reset();
        R8_USB2_INT_FG = USBHS_UDIF_BUS_RST;
        return true;
    }
    if (w1c != 0U) {
        R8_USB2_INT_FG = w1c;
    }
    if ((flags & USBHS_UDIF_TRANSFER) != 0U) {
        const uint8_t control_rx = *rx_ctrl[EP_CONTROL];
        bool handled = false;

        /* Sample SETUP before draining the data endpoints it can reset or halt. */
        for (ep = EP_COUNT; ep != 0U;) {
            uint8_t rx;

            --ep;
            /* Commit EP0 status IN before a following SETUP. */
            if ((*tx_ctrl[ep] & USBHS_UEP_T_DONE) != 0U) {
                __asm__ volatile("fence iorw, iorw" ::: "memory");
                in_done(ep);
                hw_clear_tx_done(ep);
                handled = true;
            }
            rx = ep == EP_CONTROL ? control_rx : *rx_ctrl[ep];
            if ((rx & USBHS_UEP_R_DONE) != 0U) {
                __asm__ volatile("fence iorw, iorw" ::: "memory");
                if (ep == EP_CONTROL && (rx & USBHS_UEP_R_SETUP_IS) != 0U) {
                    setup();
                } else if ((rx & USBHS_UEP_R_TOG_MATCH) != 0U) {
                    out_done(ep, *rx_len[ep]);
                }
                hw_clear_rx_done(ep);
                handled = true;
            }
        }
        return handled;
    }
#else
    uint8_t flags = R8_USB_INT_FG;

    if ((flags & RB_UIF_BUS_RST) != 0U) {
        bus_reset();
        R8_USB_INT_FG = RB_UIF_BUS_RST | RB_UIF_TRANSFER;
        return true;
    }
    if ((flags & RB_UIF_TRANSFER) != 0U) {
        uint8_t status;
        uint8_t token;

        status = R8_USB_INT_ST;
        token = status & MASK_UIS_TOKEN;
        ep = status & MASK_UIS_ENDP;
        __asm__ volatile("fence iorw, iorw" ::: "memory");
        /* USBFS retains the previous token when SETUP is latched. */
        if (token != MASK_UIS_TOKEN) {
            if (ep < EP_COUNT) {
                if (token == UIS_TOKEN_IN && (flags & RB_U_IS_NAK) == 0U) {
                    in_done(ep);
                } else if (token == UIS_TOKEN_OUT && (status & RB_UIS_TOG_OK) != 0U) {
                    out_done(ep, R8_USB_RX_LEN);
                }
            }
            R8_USB_INT_FG = RB_UIF_TRANSFER;
        }
        if ((R8_USB_INT_ST & RB_UIS_SETUP_ACT) != 0U) {
            __asm__ volatile("fence iorw, iorw" ::: "memory");
            setup();
            R8_USB_INT_FG = RB_UIF_TRANSFER;
        }
        return true;
    }
#endif
    return false;
}

static void usb_service(void)
{
    unsigned i;

    for (i = 0U; i < USB_POLL_BUDGET && hw_event(); ++i) {
#if CHBOOT_TRANS_USB_UF2
        msc_service();
#endif
    }
#if CHBOOT_TRANS_USB_UF2
    msc_service();
#endif
}

static int usb_init(void *ctx)
{
    (void)ctx;
    if (!usb.started) {
#if CHBOOT_TRANS_USB_UF2
        chboot_uf2_init();
#endif
        hw_attach();
        bus_reset();
        usb.started = true;
        hw_connect();
    }
    return CHBOOT_OK;
}

static void usb_deinit(void *ctx)
{
    (void)ctx;
    if (usb.started) {
        hw_detach();
        usb.started = false;
#if CHBOOT_TRANS_USB_UF2
        chboot_uf2_abort();
#endif
    }
}

static int usb_send(void *ctx, const uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    (void)ctx;
#if CHBOOT_TRANS_USB_HID
    const uint32_t start = chboot_port_get_tick_ms();
    const size_t written = len < HID_SIZE ? len : HID_SIZE;
    uint8_t *report = hid_dma + HID_SIZE;
    bool armed = false;

    if (len == 0U) {
        return 0;
    }
    if (buf == NULL || !usb.started) {
        return CHBOOT_ERR_PARAM;
    }
    do {
        usb_service();
        if (!usb.ep[EP_HID].tx_busy) {
            if (armed) {
                return hid.tx_aborted ? CHBOOT_ERR_TIMEOUT : (int)written;
            }
            if (usb.configuration == 0U || usb.ep[EP_HID].halt_in) {
                return CHBOOT_ERR_TIMEOUT;
            }
            hid.tx_aborted = false;
            memcpy(report, buf, written);
            memset(report + written, 0, HID_SIZE - written);
            arm_tx(EP_HID, HID_SIZE);
            armed = true;
            if (timeout_ms == 0U) {
                return (int)written;
            }
        }
        chboot_port_wdg_feed();
    } while (chboot_port_get_tick_ms() - start < timeout_ms);
    return CHBOOT_ERR_TIMEOUT;
#else
    (void)buf;
    (void)len;
    (void)timeout_ms;
    return CHBOOT_ERR_UNSUPPORTED;
#endif
}

static int usb_recv(void *ctx, uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    (void)ctx;
#if CHBOOT_TRANS_USB_HID
    const uint32_t start = chboot_port_get_tick_ms();
    size_t count;
    size_t i;

    if (len == 0U) {
        return 0;
    }
    if (buf == NULL || !usb.started) {
        return CHBOOT_ERR_PARAM;
    }
    do {
        usb_service();
        count = len < hid.used ? len : hid.used;
        if (count != 0U) {
            for (i = 0U; i < count; ++i) {
                buf[i] = hid.buf[(hid.head + i) % HID_RX_SIZE];
            }
            hid.head = (uint16_t)((hid.head + count) % HID_RX_SIZE);
            hid.used -= (uint16_t)count;
            hid_arm_out();
            return (int)count;
        }
        chboot_port_wdg_feed();
    } while (chboot_port_get_tick_ms() - start < timeout_ms);
    return 0;
#else
    (void)buf;
    (void)len;
    (void)timeout_ms;
    usb_service();
    return 0;
#endif
}

static int usb_proto_init(const chboot_link_ops_t *link, void *ctx)
{
    (void)ctx;
#if CHBOOT_TRANS_USB_HID
    return g_chboot_proto_dfu.init(link, g_chboot_proto_dfu.proto_ctx);
#else
    (void)link;
    return CHBOOT_OK;
#endif
}

static int usb_proto_poll(const chboot_link_ops_t *link, void *ctx)
{
    int status = 0;

    (void)ctx;
#if CHBOOT_TRANS_USB_HID
    status = g_chboot_proto_dfu.poll(link, g_chboot_proto_dfu.proto_ctx);
#else
    (void)link;
    usb_service();
#endif
#if CHBOOT_TRANS_USB_UF2
    const chboot_uf2_status_t disk = chboot_uf2_poll();

    if ((disk == CHBOOT_UF2_PENDING || disk == CHBOOT_UF2_COMPLETE) && !msc_busy() &&
        chboot_port_get_tick_ms() - msc.last_ms >= MSC_QUIET_MS) {
        if (disk == CHBOOT_UF2_COMPLETE) {
            return CHBOOT_UF2_COMPLETE;
        }
        /* Finish signature verification after the final WRITE(10) CSW. */
        const chboot_err_t err = chboot_uf2_finish();

        msc.last_ms = chboot_port_get_tick_ms();
        if (err != CHBOOT_OK) {
            return err;
        }
    }
    if (status == 0 && (disk != CHBOOT_UF2_IDLE || msc_busy())) {
        return CHBOOT_UF2_ACTIVE;
    }
#endif
    return status;
}

static void usb_proto_reset(void *ctx)
{
    (void)ctx;
#if CHBOOT_TRANS_USB_HID
    g_chboot_proto_dfu.reset(g_chboot_proto_dfu.proto_ctx);
#endif
}

const chboot_proto_ops_t g_chboot_proto_usb_ch585 = {
    .name = "usb_ch585",
    .init = usb_proto_init,
    .poll = usb_proto_poll,
    .reset = usb_proto_reset
};

const chboot_proto_ops_t *chboot_builtin_usb_proto(void)
{
#if CHBOOT_TRANS_USB_UF2
    return &g_chboot_proto_usb_ch585;
#else
    return &g_chboot_proto_dfu;
#endif
}

const chboot_link_ops_t g_chboot_link_usb_hid = {
    .name = "usb_hid",
    .max_mtu = CHBOOT_TRANS_USB_HID ? HID_SIZE : 0U,
    .channel = CHBOOT_CHANNEL_USB,
    .init = usb_init,
    .deinit = usb_deinit,
    .send = usb_send,
    .recv = usb_recv
};

#endif
