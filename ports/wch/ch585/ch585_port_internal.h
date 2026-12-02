#ifndef CH585_PORT_INTERNAL_H
#define CH585_PORT_INTERNAL_H

#include "ch585_clock.h"
#include "chboot_port.h"
#include "chboot_types.h"
#include "ch58x_gpio_id.h"

chboot_err_t ch585_flash_init(void);
void ch585_spi0_shutdown(void);
chboot_err_t ch585_uart_log_init(void);
void ch585_uart_shutdown(void);

#endif
