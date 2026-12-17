/* Host stand-in for task.h (#90): the one call src/radio_csl.c makes. The
 * test program defines it (a tick of its virtual clock). */
#ifndef HOST_SHIM_TASK_H
#define HOST_SHIM_TASK_H

#include "FreeRTOS.h"

BaseType_t xTaskNotifyWait(uint32_t clear_on_entry,
                           uint32_t clear_on_exit,
                           uint32_t *bits,
                           TickType_t ticks);

#endif
