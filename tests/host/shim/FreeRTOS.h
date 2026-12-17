/* Host stand-in for FreeRTOS.h (#90): just what src/radio_internal.h and
 * src/radio_csl.c need, so that tests/host/test_radio_csl.c compiles the
 * port as it is. Not the kernel's API beyond that. */
#ifndef HOST_SHIM_FREERTOS_H
#define HOST_SHIM_FREERTOS_H

#include <stdint.h>

typedef long          BaseType_t;
typedef uint32_t      TickType_t;
typedef struct shim_task *TaskHandle_t;

#define pdFALSE ((BaseType_t)0)
#define pdTRUE  ((BaseType_t)1)

#endif
