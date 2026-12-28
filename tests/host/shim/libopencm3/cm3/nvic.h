/* Host stand-in for libopencm3's nvic.h, for src/radio_rx.c. */
#ifndef HOST_SHIM_NVIC_H
#define HOST_SHIM_NVIC_H

#define nvic_clear_pending_irq(irq)      ((void)0)
#define nvic_enable_irq(irq)             ((void)0)
#define nvic_set_priority(irq, priority) ((void)(priority))

#endif
