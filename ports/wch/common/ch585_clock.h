#ifndef CH585_CLOCK_H
#define CH585_CLOCK_H

#include "chboot_config.h"

#if CHBOOT_CLOCK_HZ == 60000000U
#if CHBOOT_TRANS_UART_ENABLE && CHBOOT_TRANS_UART_BAUDRATE == 921600U
/* PLL / 6 gives 928571 baud with a UART divisor of 7. */
#define CH585_CLOCK_HZ 52000000U
#else
#define CH585_CLOCK_HZ 62400000U
#endif
#else
#define CH585_CLOCK_HZ CHBOOT_CLOCK_HZ
#endif

#ifndef FREQ_SYS
#define FREQ_SYS CH585_CLOCK_HZ
#endif

#endif
