/* Host stand-in for libopencm3's exti.h, for src/radio_rx.c: the test
 * program calls the interrupts itself, so nothing is set up. */
#ifndef HOST_SHIM_EXTI_H
#define HOST_SHIM_EXTI_H

#define EXTI0 (1u << 0)
#define EXTI1 (1u << 1)

#define exti_reset_request(lines)        ((void)(lines))
#define exti_enable_request(lines)       ((void)(lines))
#define exti_disable_request(lines)      ((void)(lines))
#define exti_select_source(lines, port)  ((void)(lines), (void)(port))
#define exti_set_trigger(line, trigger)  ((void)(line))

void exti0_isr(void);
void exti1_isr(void);

#endif
