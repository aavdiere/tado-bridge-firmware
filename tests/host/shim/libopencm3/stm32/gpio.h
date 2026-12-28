/* Host stand-in for libopencm3's gpio.h (#90): the pin read of
 * src/radio_csl.c and src/radio_rx.c; the test program defines gpio_get(). */
#ifndef HOST_SHIM_GPIO_H
#define HOST_SHIM_GPIO_H

#include <stdint.h>

#define GPIOA 0x40020000u

uint16_t gpio_get(uint32_t gpioport, uint16_t gpios);

#endif
