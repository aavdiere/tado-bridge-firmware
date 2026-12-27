/* Host stand-in for task.h (#90): the calls src/radio_csl.c and src/tls.c
 * make. The test program defines those it uses (its virtual clock). */
#ifndef HOST_SHIM_TASK_H
#define HOST_SHIM_TASK_H

#include "FreeRTOS.h"

BaseType_t xTaskNotifyWait(uint32_t clear_on_entry,
                           uint32_t clear_on_exit,
                           uint32_t *bits,
                           TickType_t ticks);
TickType_t xTaskGetTickCount(void);

#endif
