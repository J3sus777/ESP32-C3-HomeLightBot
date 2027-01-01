#pragma once
#include <cstddef>
#define MALLOC_CAP_8BIT 1
static inline size_t heap_caps_get_total_size(int) { return 279 * 1024; }
static inline size_t heap_caps_get_free_size(int) { return 103 * 1024; }
static inline size_t heap_caps_get_minimum_free_size(int) { return 60 * 1024; }
static inline size_t heap_caps_get_largest_free_block(int) { return 70 * 1024; }
