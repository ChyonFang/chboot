#include "ch58x_gpio_id.h"

bool ch58x_gpio_valid(uint16_t gpio)
{
    return gpio < CH58X_PA(16) || (gpio >= CH58X_PB(0) && gpio < CH58X_PB(24));
}

void ch58x_gpio_mode(uint16_t gpio, GPIOModeTypeDef mode)
{
    uint32_t mask = 1UL << (gpio & 0xFFU);

    if (gpio < CH58X_PB(0)) {
        if (mode <= GPIO_ModeIN_PD) {
            R32_PIN_IN_DIS &= ~mask;
        }
        GPIOA_ModeCfg(mask, mode);
    } else {
        if (mode <= GPIO_ModeIN_PD) {
            if (gpio < CH58X_PB(16)) {
                R32_PIN_IN_DIS &= ~(mask << 16);
            } else {
                R16_PIN_CONFIG &= (uint16_t)~(mask >> 8);
            }
        }
        GPIOB_ModeCfg(mask, mode);
    }
}

bool ch58x_gpio_read(uint16_t gpio)
{
    uint32_t mask = 1UL << (gpio & 0xFFU);

    return (gpio < CH58X_PB(0) ? GPIOA_ReadPortPin(mask) : GPIOB_ReadPortPin(mask)) != 0U;
}

void ch58x_gpio_write(uint16_t gpio, bool high)
{
    uint32_t mask = 1UL << (gpio & 0xFFU);

    if (gpio < CH58X_PB(0)) {
        if (high) {
            GPIOA_SetBits(mask);
        } else {
            GPIOA_ResetBits(mask);
        }
    } else if (high) {
        GPIOB_SetBits(mask);
    } else {
        GPIOB_ResetBits(mask);
    }
}
