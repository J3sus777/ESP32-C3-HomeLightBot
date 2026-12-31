#pragma once
#include "freertos/FreeRTOS.h"
// Задачі симулятора перемикаються лише в очікуванні, тож м'ютекс — лише перевірка на повторне захоплення
struct SimMutex { bool taken; };
typedef SimMutex *SemaphoreHandle_t;
static inline SemaphoreHandle_t xSemaphoreCreateMutex() { return new SimMutex{false}; }
static inline int xSemaphoreTake(SemaphoreHandle_t m, TickType_t) { if (m->taken) abort(); m->taken = true; return pdTRUE; }
static inline int xSemaphoreGive(SemaphoreHandle_t m) { m->taken = false; return pdTRUE; }
