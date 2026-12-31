#pragma once
#include <cstdint>
#include <cstdlib>
typedef uint32_t TickType_t;
typedef int BaseType_t;
typedef unsigned UBaseType_t;
#define pdTRUE 1
#define pdFALSE 0
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) (static_cast<TickType_t>(ms))
#define configASSERT(x) do { if (!(x)) abort(); } while (0)
