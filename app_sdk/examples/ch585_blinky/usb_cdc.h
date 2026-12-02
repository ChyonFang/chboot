#ifndef APP_USB_CDC_H
#define APP_USB_CDC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void usb_cdc_init(void);
void usb_cdc_detach(void);
void usb_cdc_poll(void);
bool usb_cdc_active(void);
bool usb_cdc_tx_idle(void);
int usb_cdc_read(void);
size_t usb_cdc_write(const uint8_t *data, size_t len);

#endif
