#ifndef FREERTOS_CONFIG_H
#define FREERTOS_CONFIG_H

#define configUSE_PREEMPTION                     1
#define configUSE_PORT_OPTIMISED_TASK_SELECTION  0
#define configTICK_RATE_HZ                       1000
#define configMAX_PRIORITIES                     6
#define configMINIMAL_STACK_SIZE                 ((unsigned short)256)
#define configTOTAL_HEAP_SIZE                    ((size_t)(96 * 1024))
#define configMAX_TASK_NAME_LEN                  12
#define configTICK_TYPE_WIDTH_IN_BITS            TICK_TYPE_WIDTH_32_BITS
#define configUSE_MUTEXES                        1
#define configUSE_IDLE_HOOK                      1
#define configUSE_TICK_HOOK                      1
#define configUSE_TRACE_FACILITY                 1
#define configSUPPORT_DYNAMIC_ALLOCATION         1
#define configSUPPORT_STATIC_ALLOCATION          0
#define configUSE_TIMERS                         0

#define INCLUDE_vTaskDelay                       1
#define INCLUDE_xTaskGetCurrentTaskHandle        1
#define INCLUDE_xTaskGetSchedulerState           1

extern void assert_failed(const char *file, int line);
#define configASSERT(x)  do { if (!(x)) assert_failed(__FILE__, __LINE__); } while (0)
#endif
