#pragma once
#include <cstring>
static inline void esp_fill_random(void *p, size_t n) { memset(p, 7, n); }
