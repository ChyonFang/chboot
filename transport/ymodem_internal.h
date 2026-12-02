#ifndef CHBOOT_YMODEM_INTERNAL_H
#define CHBOOT_YMODEM_INTERNAL_H

#include "chboot_transport.h"

#define CHBOOT_PROTO_COMPLETE 2

bool chboot_ymodem_busy(void);
int chboot_ymodem_input(uint8_t byte);
int chboot_ymodem_tick(void);

#endif
