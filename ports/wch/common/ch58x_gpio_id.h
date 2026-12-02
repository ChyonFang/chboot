#ifndef CH58X_GPIO_ID_H
#define CH58X_GPIO_ID_H

#include <stdbool.h>
#include <stdint.h>

#include "CH58x_common.h"

#define CH58X_PA(pin) ((uint16_t)(pin))
#define CH58X_PB(pin) ((uint16_t)(0x100U | (pin)))

bool ch58x_gpio_valid(uint16_t gpio);
void ch58x_gpio_mode(uint16_t gpio, GPIOModeTypeDef mode);
bool ch58x_gpio_read(uint16_t gpio);
void ch58x_gpio_write(uint16_t gpio, bool high);

#endif
