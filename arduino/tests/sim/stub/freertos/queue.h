#pragma once
#include "freertos/FreeRTOS.h"
#include <cstring>
#include <deque>
#include <vector>
struct SimQueue { size_t max, item; std::deque<std::vector<char>> q; };
typedef SimQueue *QueueHandle_t;
static inline QueueHandle_t xQueueCreate(size_t n, size_t sz) { return new SimQueue{n, sz, {}}; }
static inline int xQueueSend(QueueHandle_t h, const void *p, TickType_t)
{
    if (h->q.size() >= h->max) return pdFALSE;
    const char *c = static_cast<const char *>(p);
    h->q.emplace_back(c, c + h->item);
    return pdTRUE;
}
static inline int xQueueReceive(QueueHandle_t h, void *p, TickType_t)
{
    if (h->q.empty()) return pdFALSE;
    memcpy(p, h->q.front().data(), h->item);
    h->q.pop_front();
    return pdTRUE;
}
static inline unsigned uxQueueMessagesWaiting(QueueHandle_t h) { return static_cast<unsigned>(h->q.size()); }
