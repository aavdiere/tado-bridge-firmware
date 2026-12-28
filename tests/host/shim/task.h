/* Host stand-in for task.h (#90): the calls of src/radio_csl.c and
 * src/radio_rx.c. The test program defines those it needs. */
#ifndef HOST_SHIM_TASK_H
#define HOST_SHIM_TASK_H

#include "FreeRTOS.h"

BaseType_t xTaskNotifyWait(uint32_t clear_on_entry,
                           uint32_t clear_on_exit,
                           uint32_t *bits,
                           TickType_t ticks);

enum { eSetBits };
BaseType_t xTaskNotifyFromISR(TaskHandle_t task, uint32_t bits, int action, BaseType_t *woken);
TickType_t xTaskGetTickCount(void);

/* The test programs are single-threaded. */
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL()  ((void)0)

#endif
