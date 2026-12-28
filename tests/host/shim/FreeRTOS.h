/* Host stand-in for FreeRTOS.h (#90): just what src/radio_internal.h,
 * src/radio_csl.c and src/radio_rx.c need, so that test_radio_csl.c and
 * test_radio_rx.c compile them as they are. Not the kernel's API beyond that. */
#ifndef HOST_SHIM_FREERTOS_H
#define HOST_SHIM_FREERTOS_H

#include <stdint.h>

typedef long          BaseType_t;
typedef uint32_t      TickType_t;
typedef struct shim_task *TaskHandle_t;

#define pdFALSE ((BaseType_t)0)
#define pdTRUE  ((BaseType_t)1)

#define configMAX_SYSCALL_INTERRUPT_PRIORITY 0x50 /* src/FreeRTOSConfig.h */
#define portYIELD_FROM_ISR(woken)            ((void)(woken))

#endif
