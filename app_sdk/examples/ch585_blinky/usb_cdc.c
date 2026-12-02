#include <string.h>

#include "CH58x_common.h"
#include "usb_cdc.h"

#define PACKET_SIZE 64U
#define DATA_OUT 0x01U
#define DATA_IN 0x82U
#define NOTIFY_IN 0x83U
#define USB_CDC_SET_LINE_CODING 0x20U
#define USB_CDC_GET_LINE_CODING 0x21U
#define USB_CDC_SET_CONTROL_LINE_STATE 0x22U
#define CDC_DTR 0x01U

static const uint8_t device_descriptor[] = {
    18, USB_DESCR_TYP_DEVICE, 0x10, 0x01, 0x02, 0x02, 0, PACKET_SIZE,
    0x86, 0x1A, 0x51, 0x58, 0x00, 0x01, 1, 2, 0, 1
};

static const uint8_t config_descriptor[] = {
    9, USB_DESCR_TYP_CONFIG, 67, 0, 2, 1, 0, 0x80, 0x30,
    9, USB_DESCR_TYP_INTERF, 0, 0, 1, 0x02, 0x02, 0x01, 0,
    5, USB_DESCR_TYP_CS_INTF, 0x00, 0x10, 0x01,
    4, USB_DESCR_TYP_CS_INTF, 0x02, 0x02,
    5, USB_DESCR_TYP_CS_INTF, 0x06, 0, 1,
    5, USB_DESCR_TYP_CS_INTF, 0x01, 0, 1,
    7, USB_DESCR_TYP_ENDP, NOTIFY_IN, 0x03, 16, 0, 8,
    9, USB_DESCR_TYP_INTERF, 1, 0, 2, 0x0A, 0, 0, 0,
    7, USB_DESCR_TYP_ENDP, DATA_OUT, 0x02, PACKET_SIZE, 0, 0,
    7, USB_DESCR_TYP_ENDP, DATA_IN, 0x02, PACKET_SIZE, 0, 0
};

static const uint8_t language_descriptor[] = {4, USB_DESCR_TYP_STRING, 0x09, 0x04};
static const uint8_t manufacturer_descriptor[] = {
    14, USB_DESCR_TYP_STRING, 'C', 0, 'H', 0, 'B', 0, 'o', 0, 'o', 0, 't', 0
};
static const uint8_t product_descriptor[] = {
    38, USB_DESCR_TYP_STRING, 'C', 0, 'H', 0, 'B', 0, 'o', 0, 'o', 0, 't', 0,
    ' ', 0, 'A', 0, 'p', 0, 'p', 0, ' ', 0, 'C', 0, 'o', 0, 'n', 0, 's', 0,
    'o', 0, 'l', 0, 'e', 0
};
static const uint8_t default_line_coding[] = {0x00, 0xC2, 0x01, 0, 0, 0, 8};

static uint8_t ep0_dma[PACKET_SIZE] __attribute__((aligned(4)));
static uint8_t ep1_dma[PACKET_SIZE] __attribute__((aligned(4)));
static uint8_t ep2_dma[PACKET_SIZE] __attribute__((aligned(4)));
static uint8_t ep3_dma[PACKET_SIZE] __attribute__((aligned(4)));

static uint8_t configuration;
static uint8_t line_coding[sizeof(default_line_coding)];
static uint8_t control_lines;
static uint8_t rx_pos;
static uint8_t rx_len;
static bool tx_busy;
static bool notify_busy;
static bool notify_due;

static enum {
    EP0_IDLE, EP0_DATA_IN, EP0_LINE_CODING_OUT, EP0_STATUS_OUT, EP0_STATUS_IN
} ep0_phase;
static enum {
    EP0_NO_ACTION, EP0_ADDRESS, EP0_CONFIGURATION, EP0_CONTROL_LINES
} ep0_action;
static uint8_t ep0_value;
static uint8_t ep0_reply[2];
static const uint8_t *ep0_data;
static uint16_t ep0_left;
static bool ep0_zlp;

static void rx_ready(void)
{
    if ((R8_UEP1_CTRL & MASK_UEP_R_RES) != UEP_R_RES_STALL) {
        R8_UEP1_CTRL &= (uint8_t)~MASK_UEP_R_RES;
    }
}

static void configure(uint8_t value)
{
    configuration = value;
    control_lines = 0U;
    rx_pos = 0U;
    rx_len = 0U;
    tx_busy = false;
    notify_busy = false;
    notify_due = value != 0U;
    R8_UEP1_CTRL = (value != 0U ? UEP_R_RES_ACK : UEP_R_RES_NAK) | UEP_T_RES_NAK;
    R8_UEP2_CTRL = UEP_R_RES_NAK | UEP_T_RES_NAK;
    R8_UEP3_CTRL = UEP_R_RES_NAK | UEP_T_RES_NAK;
    R8_UEP2_T_LEN = 0U;
    R8_UEP3_T_LEN = 0U;
}

static void bus_reset(void)
{
    R8_USB_DEV_AD = 0U;
    R8_UEP0_T_LEN = 0U;
    R8_UEP0_CTRL = UEP_R_RES_NAK | UEP_T_RES_NAK;
    ep0_phase = EP0_IDLE;
    memcpy(line_coding, default_line_coding, sizeof(line_coding));
    configure(0U);
}

static void ep0_send(uint8_t len, uint8_t out_response)
{
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    R8_UEP0_T_LEN = len;
    R8_UEP0_CTRL = (R8_UEP0_CTRL & RB_UEP_T_TOG) | RB_UEP_R_TOG |
                   out_response | UEP_T_RES_ACK;
}

static void ep0_status_in(void)
{
    ep0_phase = EP0_STATUS_IN;
    ep0_send(0U, UEP_R_RES_NAK);
}

static void ep0_send_next(void)
{
    uint8_t len = ep0_left < PACKET_SIZE ? (uint8_t)ep0_left : PACKET_SIZE;

    if (len != 0U) {
        memcpy(ep0_dma, ep0_data, len);
        ep0_data += len;
        ep0_left -= len;
    } else {
        ep0_zlp = false;
    }
    ep0_send(len, UEP_R_RES_NAK);
}

static void ep0_read_reply(const uint8_t *data, uint16_t size, uint16_t requested)
{
    ep0_data = data;
    ep0_left = size < requested ? size : requested;
    ep0_zlp = size < requested && ep0_left % PACKET_SIZE == 0U;
    ep0_phase = EP0_DATA_IN;
    ep0_send_next();
}

static bool descriptor_request(const USB_SETUP_REQ *req)
{
    const uint8_t *data;
    uint16_t size;

    switch (req->wValue) {
    case (USB_DESCR_TYP_DEVICE << 8):
        data = device_descriptor;
        size = sizeof(device_descriptor);
        break;
    case (USB_DESCR_TYP_CONFIG << 8):
        data = config_descriptor;
        size = sizeof(config_descriptor);
        break;
    case (USB_DESCR_TYP_STRING << 8):
        data = language_descriptor;
        size = sizeof(language_descriptor);
        break;
    case (USB_DESCR_TYP_STRING << 8) | 1:
        data = manufacturer_descriptor;
        size = sizeof(manufacturer_descriptor);
        break;
    case (USB_DESCR_TYP_STRING << 8) | 2:
        data = product_descriptor;
        size = sizeof(product_descriptor);
        break;
    default:
        return false;
    }
    ep0_read_reply(data, size, req->wLength);
    return true;
}

static volatile uint8_t *data_endpoint(uint16_t addr)
{
    switch (addr) {
    case DATA_OUT: return &R8_UEP1_CTRL;
    case DATA_IN: return &R8_UEP2_CTRL;
    case NOTIFY_IN: return &R8_UEP3_CTRL;
    default: return NULL;
    }
}

static bool endpoint_request(const USB_SETUP_REQ *req)
{
    volatile uint8_t *ctrl = data_endpoint(req->wIndex);
    bool out = req->wIndex == DATA_OUT;
    uint8_t mask = out ? MASK_UEP_R_RES : MASK_UEP_T_RES;
    uint8_t stall = out ? UEP_R_RES_STALL : UEP_T_RES_STALL;

    if (req->wValue != 0U || (ctrl != NULL && configuration == 0U)) {
        return false;
    }
    if (req->bRequestType == 0x82U && req->bRequest == USB_GET_STATUS && req->wLength == 2U) {
        if (ctrl == NULL && req->wIndex != 0U && req->wIndex != 0x80U) {
            return false;
        }
        ep0_reply[0] = ctrl != NULL && (*ctrl & mask) == stall;
        ep0_reply[1] = 0U;
        ep0_read_reply(ep0_reply, sizeof(ep0_reply), req->wLength);
        return true;
    }
    if (ctrl == NULL || req->bRequestType != 0x02U || req->wLength != 0U) {
        return false;
    }
    if (req->bRequest == USB_SET_FEATURE) {
        *ctrl = (*ctrl & (uint8_t)~mask) | stall;
    } else if (req->bRequest == USB_CLEAR_FEATURE) {
        if (out) {
            *ctrl = UEP_T_RES_NAK | (rx_len == 0U ? UEP_R_RES_ACK : UEP_R_RES_NAK);
        } else {
            bool busy = req->wIndex == DATA_IN ? tx_busy : notify_busy;

            *ctrl = UEP_R_RES_NAK | (busy ? UEP_T_RES_ACK : UEP_T_RES_NAK);
        }
    } else {
        return false;
    }
    ep0_status_in();
    return true;
}

static bool standard_request(const USB_SETUP_REQ *req)
{
    switch (req->bRequestType) {
    case 0x00U:
        if (req->wIndex != 0U || req->wLength != 0U) {
            return false;
        }
        if (req->bRequest == USB_SET_ADDRESS && req->wValue <= MASK_USB_ADDR) {
            ep0_action = EP0_ADDRESS;
        } else if (req->bRequest == USB_SET_CONFIGURATION && req->wValue <= 1U) {
            ep0_action = EP0_CONFIGURATION;
        } else {
            return false;
        }
        ep0_value = (uint8_t)req->wValue;
        ep0_status_in();
        return true;
    case 0x80U:
        if (req->bRequest == USB_GET_DESCRIPTOR && req->wLength != 0U) {
            return descriptor_request(req);
        }
        if (req->wIndex == 0U && req->wValue == 0U) {
            if (req->bRequest == USB_GET_CONFIGURATION && req->wLength == 1U) {
                ep0_read_reply(&configuration, sizeof(configuration), req->wLength);
                return true;
            }
            if (req->bRequest == USB_GET_STATUS && req->wLength == 2U) {
                ep0_reply[0] = 0U;
                ep0_reply[1] = 0U;
                ep0_read_reply(ep0_reply, sizeof(ep0_reply), req->wLength);
                return true;
            }
        }
        return false;
    case 0x01U:
    case 0x81U:
        if (configuration == 0U || req->wIndex > 1U || req->wValue != 0U) {
            return false;
        }
        if (req->bRequestType == 0x01U && req->bRequest == USB_SET_INTERFACE && req->wLength == 0U) {
            ep0_status_in();
            return true;
        }
        if (req->bRequestType == 0x81U &&
            ((req->bRequest == USB_GET_INTERFACE && req->wLength == 1U) ||
             (req->bRequest == USB_GET_STATUS && req->wLength == 2U))) {
            ep0_reply[0] = 0U;
            ep0_reply[1] = 0U;
            ep0_read_reply(ep0_reply, req->wLength, req->wLength);
            return true;
        }
        return false;
    case 0x02U:
    case 0x82U:
        return endpoint_request(req);
    default:
        return false;
    }
}

static bool acm_request(const USB_SETUP_REQ *req)
{
    if (configuration == 0U || req->wIndex != 0U) {
        return false;
    }
    if (req->bRequestType == 0xA1U && req->bRequest == USB_CDC_GET_LINE_CODING &&
        req->wValue == 0U && req->wLength == sizeof(line_coding)) {
        ep0_read_reply(line_coding, sizeof(line_coding), req->wLength);
        return true;
    }
    if (req->bRequestType == 0x21U && req->bRequest == USB_CDC_SET_LINE_CODING &&
        req->wValue == 0U && req->wLength == sizeof(line_coding)) {
        ep0_phase = EP0_LINE_CODING_OUT;
        R8_UEP0_CTRL = RB_UEP_R_TOG | RB_UEP_T_TOG | UEP_R_RES_ACK | UEP_T_RES_NAK;
        return true;
    }
    if (req->bRequestType == 0x21U && req->bRequest == USB_CDC_SET_CONTROL_LINE_STATE &&
        req->wLength == 0U) {
        ep0_action = EP0_CONTROL_LINES;
        ep0_value = (uint8_t)req->wValue;
        ep0_status_in();
        return true;
    }
    return false;
}

static void setup(void)
{
    USB_SETUP_REQ req;

    __asm__ volatile("fence iorw, iorw" ::: "memory");
    memcpy(&req, ep0_dma, sizeof(req));
    ep0_phase = EP0_IDLE;
    ep0_action = EP0_NO_ACTION;
    R8_UEP0_CTRL = RB_UEP_R_TOG | RB_UEP_T_TOG | UEP_R_RES_NAK | UEP_T_RES_NAK;
    if (!standard_request(&req) && !acm_request(&req)) {
        R8_UEP0_CTRL = UEP_R_RES_STALL | UEP_T_RES_STALL;
    }
}

static void ep0_in_done(void)
{
    if (ep0_phase == EP0_DATA_IN) {
        if (ep0_left != 0U || ep0_zlp) {
            R8_UEP0_CTRL ^= RB_UEP_T_TOG;
            ep0_send_next();
        } else {
            ep0_phase = EP0_STATUS_OUT;
            R8_UEP0_CTRL = RB_UEP_R_TOG | UEP_R_RES_ACK | UEP_T_RES_NAK;
        }
    } else if (ep0_phase == EP0_STATUS_IN) {
        R8_UEP0_CTRL = UEP_R_RES_NAK | UEP_T_RES_NAK;
        ep0_phase = EP0_IDLE;
        switch (ep0_action) {
        case EP0_ADDRESS:
            R8_USB_DEV_AD = ep0_value;
            break;
        case EP0_CONFIGURATION:
            configure(ep0_value);
            break;
        case EP0_CONTROL_LINES:
            if (((control_lines ^ ep0_value) & CDC_DTR) != 0U) {
                notify_due = true;
                rx_pos = 0U;
                rx_len = 0U;
                rx_ready();
                if ((R8_UEP2_CTRL & MASK_UEP_T_RES) != UEP_T_RES_STALL) {
                    R8_UEP2_CTRL = (R8_UEP2_CTRL & (uint8_t)~MASK_UEP_T_RES) | UEP_T_RES_NAK;
                }
                tx_busy = false;
            }
            control_lines = ep0_value;
            break;
        default:
            break;
        }
    }
}

static void ep0_out_done(uint8_t len)
{
    if (ep0_phase == EP0_LINE_CODING_OUT && len == sizeof(line_coding)) {
        memcpy(line_coding, ep0_dma, sizeof(line_coding));
        ep0_status_in();
    } else if (ep0_phase == EP0_STATUS_OUT && len == 0U) {
        ep0_phase = EP0_IDLE;
        R8_UEP0_CTRL = UEP_R_RES_NAK | UEP_T_RES_NAK;
    } else {
        ep0_phase = EP0_IDLE;
        R8_UEP0_CTRL = UEP_R_RES_STALL | UEP_T_RES_STALL;
    }
}

static void transfer_done(uint8_t status, uint8_t flags)
{
    uint8_t token = status & (MASK_UIS_TOKEN | MASK_UIS_ENDP);

    if ((flags & RB_U_IS_NAK) != 0U) {
        return;
    }
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    switch (token) {
    case UIS_TOKEN_IN | 0:
        if ((status & RB_UIS_SETUP_ACT) == 0U || ep0_phase == EP0_STATUS_IN) {
            ep0_in_done();
        }
        break;
    case UIS_TOKEN_OUT | 0:
        if ((status & RB_UIS_SETUP_ACT) == 0U && (flags & RB_U_TOG_OK) != 0U) {
            ep0_out_done(R8_USB_RX_LEN);
        }
        break;
    case UIS_TOKEN_OUT | 1:
        if ((flags & RB_U_TOG_OK) != 0U) {
            R8_UEP1_CTRL ^= RB_UEP_R_TOG;
            rx_len = R8_USB_RX_LEN;
            rx_pos = 0U;
            if (rx_len != 0U) {
                R8_UEP1_CTRL = (R8_UEP1_CTRL & (uint8_t)~MASK_UEP_R_RES) | UEP_R_RES_NAK;
            }
        }
        break;
    case UIS_TOKEN_IN | 2:
        R8_UEP2_CTRL = ((R8_UEP2_CTRL ^ RB_UEP_T_TOG) & (uint8_t)~MASK_UEP_T_RES) | UEP_T_RES_NAK;
        tx_busy = false;
        break;
    case UIS_TOKEN_IN | 3:
        R8_UEP3_CTRL = ((R8_UEP3_CTRL ^ RB_UEP_T_TOG) & (uint8_t)~MASK_UEP_T_RES) | UEP_T_RES_NAK;
        notify_busy = false;
        break;
    default:
        break;
    }
}

static void notify_serial_state(void)
{
    static const uint8_t notification[] = {0xA1, 0x20, 0, 0, 0, 0, 2, 0, 0, 0};

    if (!notify_due || notify_busy || (R8_UEP3_CTRL & MASK_UEP_T_RES) == UEP_T_RES_STALL) {
        return;
    }
    memcpy(ep3_dma, notification, sizeof(notification));
    ep3_dma[8] = (control_lines & CDC_DTR) != 0U ? 0x03U : 0U;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    R8_UEP3_T_LEN = sizeof(notification);
    R8_UEP3_CTRL &= (uint8_t)~MASK_UEP_T_RES;
    notify_due = false;
    notify_busy = true;
}

void usb_cdc_poll(void)
{
    uint8_t flags = R8_USB_INT_FG;

    if ((flags & RB_UIF_BUS_RST) != 0U) {
        bus_reset();
        R8_USB_INT_FG = RB_UIF_BUS_RST | RB_UIF_TRANSFER;
        return;
    }
    if ((flags & RB_UIF_TRANSFER) != 0U) {
        uint8_t status = R8_USB_INT_ST;

        /* SETUP can latch while the preceding token still owns INT_ST. */
        if ((status & MASK_UIS_TOKEN) != UIS_TOKEN_SETUP) {
            transfer_done(status, flags);
            R8_USB_INT_FG = RB_UIF_TRANSFER;
        }
        if ((R8_USB_INT_ST & RB_UIS_SETUP_ACT) != 0U) {
            setup();
            R8_USB_INT_FG = RB_UIF_TRANSFER;
        }
    }
    notify_serial_state();
}

void usb_cdc_init(void)
{
    PFIC_DisableIRQ(USB_IRQn);
    PWR_PeriphClkCfg(ENABLE, BIT_SLP_CLK_USB);
    R8_USB_CTRL = RB_UC_RESET_SIE | RB_UC_CLR_ALL;
    R8_USB_CTRL = 0U;
    R8_UDEV_CTRL = RB_UD_PD_DIS;
    R8_UEP4_1_MOD = RB_UEP1_RX_EN;
    R8_UEP2_3_MOD = RB_UEP2_TX_EN | RB_UEP3_TX_EN;
    R8_UEP567_MOD = 0U;
    R32_UEP0_DMA = (uint32_t)(uintptr_t)ep0_dma;
    R32_UEP1_DMA = (uint32_t)(uintptr_t)ep1_dma;
    R32_UEP2_DMA = (uint32_t)(uintptr_t)ep2_dma;
    R32_UEP3_DMA = (uint32_t)(uintptr_t)ep3_dma;
    bus_reset();
    R8_USB_INT_FG = 0xFFU;
    R8_USB_INT_EN = RB_UIE_BUS_RST | RB_UIE_TRANSFER;
    R16_PIN_CONFIG = (R16_PIN_CONFIG & (uint16_t)~RB_UDP_PU_EN) | RB_PIN_USB_EN;
    R8_UDEV_CTRL = RB_UD_PD_DIS | RB_UD_PORT_EN;
    R8_USB_CTRL = RB_UC_DEV_PU_EN | RB_UC_INT_BUSY | RB_UC_DMA_EN;
}

void usb_cdc_detach(void)
{
    R8_USB_INT_EN = 0U;
    R8_UDEV_CTRL = 0U;
    R8_USB_CTRL = 0U;
    R16_PIN_CONFIG &= (uint16_t)~(RB_PIN_USB_EN | RB_UDP_PU_EN);
    PFIC_ClearPendingIRQ(USB_IRQn);
}

bool usb_cdc_active(void)
{
    return configuration != 0U && (control_lines & CDC_DTR) != 0U;
}

bool usb_cdc_tx_idle(void)
{
    return !tx_busy;
}

int usb_cdc_read(void)
{
    uint8_t byte;

    if (rx_len == 0U) {
        return -1;
    }
    byte = ep1_dma[rx_pos++];
    if (rx_pos == rx_len) {
        rx_len = 0U;
        rx_ready();
    }
    return byte;
}

size_t usb_cdc_write(const uint8_t *data, size_t len)
{
    if (!usb_cdc_active() || tx_busy || len == 0U ||
        (R8_UEP2_CTRL & MASK_UEP_T_RES) == UEP_T_RES_STALL) {
        return 0U;
    }
    /* Short packets terminate bulk reads even when the console becomes idle. */
    if (len >= PACKET_SIZE) {
        len = PACKET_SIZE - 1U;
    }
    memcpy(ep2_dma, data, len);
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    R8_UEP2_T_LEN = (uint8_t)len;
    R8_UEP2_CTRL &= (uint8_t)~MASK_UEP_T_RES;
    tx_busy = true;
    return len;
}
