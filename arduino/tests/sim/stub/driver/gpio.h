#pragma once
#include <cstdint>
#include "esp_err.h"
typedef enum { GPIO_NUM_8 = 8, GPIO_NUM_9 = 9 } gpio_num_t;
struct gpio_config_t { uint64_t pin_bit_mask; int mode, pull_up_en; };
#define GPIO_MODE_INPUT 1
#define GPIO_MODE_OUTPUT 2
#define GPIO_PULLUP_ENABLE 1
#define GPIO_PULLUP_DISABLE 0
static inline esp_err_t gpio_config(const gpio_config_t *) { return ESP_OK; }
static inline int gpio_get_level(gpio_num_t) { return 1; }
static inline esp_err_t gpio_set_level(gpio_num_t, uint32_t) { return ESP_OK; }
