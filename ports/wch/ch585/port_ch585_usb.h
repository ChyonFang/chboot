#ifndef PORT_CH585_USB_H
#define PORT_CH585_USB_H

#include "chboot_transport.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CHBOOT_CH585_HID_REPORT_SIZE 64U

extern const chboot_proto_ops_t g_chboot_proto_usb_ch585;

#ifdef __cplusplus
}
#endif

#endif
