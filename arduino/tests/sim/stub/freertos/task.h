#pragma once
#include "freertos/FreeRTOS.h"
typedef struct SimTask *TaskHandle_t;
int xTaskCreate(void (*fn)(void *), const char *name, uint32_t stack, void *arg, int prio, TaskHandle_t *out);
void vTaskDelay(TickType_t ms);
void vTaskDelayUntil(TickType_t *wake, TickType_t ms);
uint32_t ulTaskNotifyTake(int clear, TickType_t ms);
void xTaskNotifyGive(TaskHandle_t t);
TickType_t xTaskGetTickCount();
