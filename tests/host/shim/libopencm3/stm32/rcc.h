/* Host stand-in for libopencm3's rcc.h, for src/radio_rx.c. */
#ifndef HOST_SHIM_RCC_H
#define HOST_SHIM_RCC_H

#define rcc_periph_clock_enable(clock) ((void)0)

#endif
