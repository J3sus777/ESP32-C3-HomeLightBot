#pragma once
#include <cstddef>
#include "esp_err.h"
typedef int nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;
esp_err_t sim_nvs_get(const char *key, void *out, size_t *len);
esp_err_t sim_nvs_set(const char *key, const void *in, size_t len);
esp_err_t nvs_erase_key(nvs_handle_t, const char *key);
static inline esp_err_t nvs_open(const char *, nvs_open_mode_t, nvs_handle_t *h) { *h = 1; return ESP_OK; }
static inline void nvs_close(nvs_handle_t) {}
static inline esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
#define SIM_NVS(T, N) \
    static inline esp_err_t nvs_get_##N(nvs_handle_t, const char *k, T *v) { size_t l = sizeof(T); return sim_nvs_get(k, v, &l); } \
    static inline esp_err_t nvs_set_##N(nvs_handle_t, const char *k, T v) { return sim_nvs_set(k, &v, sizeof(T)); }
SIM_NVS(uint8_t, u8)
SIM_NVS(uint32_t, u32)
SIM_NVS(int64_t, i64)
static inline esp_err_t nvs_get_blob(nvs_handle_t, const char *k, void *v, size_t *l) { return sim_nvs_get(k, v, l); }
static inline esp_err_t nvs_set_blob(nvs_handle_t, const char *k, const void *v, size_t l) { return sim_nvs_set(k, v, l); }
#include <cstring>
static inline esp_err_t nvs_get_str(nvs_handle_t, const char *k, char *v, size_t *l) { return sim_nvs_get(k, v, l); }
static inline esp_err_t nvs_set_str(nvs_handle_t, const char *k, const char *v) { return sim_nvs_set(k, v, strlen(v) + 1); }
