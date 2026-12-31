#pragma once
#include "driver/gpio.h"
typedef void *adc_oneshot_unit_handle_t;
typedef int adc_channel_t;
typedef int adc_unit_t;
struct adc_oneshot_unit_init_cfg_t { adc_unit_t unit_id; int ulp_mode; };
struct adc_oneshot_chan_cfg_t { int atten, bitwidth; };
#define ADC_ULP_MODE_DISABLE 0
#define ADC_ATTEN_DB_12 0
#define ADC_BITWIDTH_12 0
static inline esp_err_t adc_oneshot_io_to_channel(int, adc_unit_t *u, adc_channel_t *c) { *u = *c = 0; return ESP_OK; }
static inline esp_err_t adc_oneshot_new_unit(const adc_oneshot_unit_init_cfg_t *, adc_oneshot_unit_handle_t *h) { *h = nullptr; return ESP_OK; }
static inline esp_err_t adc_oneshot_config_channel(adc_oneshot_unit_handle_t, adc_channel_t, const adc_oneshot_chan_cfg_t *) { return ESP_OK; }
esp_err_t adc_oneshot_read(adc_oneshot_unit_handle_t, adc_channel_t, int *raw);
