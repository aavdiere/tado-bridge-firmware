/* Host stand-in for FreeRTOS.h (#90): just what src/radio_internal.h,
 * src/radio_csl.c and src/tls.c need, so that their tests compile them as
 * they are. Not the kernel's API beyond that. */
#ifndef HOST_SHIM_FREERTOS_H
#define HOST_SHIM_FREERTOS_H

#include <stddef.h>
#include <stdint.h>

typedef long          BaseType_t;
typedef uint32_t      TickType_t;
typedef struct shim_task *TaskHandle_t;

void  *pvPortCalloc(size_t n, size_t size);
void   vPortFree(void *p);
size_t xPortGetFreeHeapSize(void);
size_t xPortGetMinimumEverFreeHeapSize(void);

#define pdMS_TO_TICKS(ms) ((TickType_t)(ms)) /* 1 ms a tick, as src/FreeRTOSConfig.h */

#define pdFALSE ((BaseType_t)0)
#define pdTRUE  ((BaseType_t)1)

#endif
