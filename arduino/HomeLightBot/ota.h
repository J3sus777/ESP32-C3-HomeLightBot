// Оновлення прошивки через веб-інтерфейс: зараз або в запланований час.
// Перед оновленням — пауза і сповіщення; після запуску — результат
#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

constexpr size_t kOtaVerLen = 32;   // "2.0.0 (a1b2c3d4)" — версія і початок SHA-256 образу

struct OtaInfo {
    bool supported;            // схема розділів має місце для другої прошивки
    uint32_t max_size;         // найбільший розмір прошивки, байт
    char running[kOtaVerLen];  // поточна прошивка
    char staged[kOtaVerLen];   // завантажена й запланована ("" — немає)
    int64_t sched_ts;          // коли оновити (0 — не заплановано)
    bool busy;                 // зараз завантажується або застосовується
};

void ota_init();   // після telegram_init: результат попереднього оновлення
void ota_get_info(OtaInfo *out);

// Завантаження з веб-інтерфейсу: begin -> write… -> finish (або abort)
esp_err_t ota_begin(size_t size, char *err, size_t err_size);
esp_err_t ota_write(const void *data, size_t len, char *err, size_t err_size);
// when_ts: 0 — оновити зараз, інакше — Unix-час запланованого оновлення
esp_err_t ota_finish(int64_t when_ts, char *err, size_t err_size);
void ota_abort();

esp_err_t ota_cancel_scheduled();
esp_err_t ota_apply_now();   // застосувати вже завантажену (заплановану) прошивку
void ota_poll();             // із задачі sched: настав запланований час / запит на застосування

// Розмір прошивки, що працює, і її розділу, байт (0 — невідомо)
void ota_flash_usage(uint32_t *used, uint32_t *total);

// Для текстів сповіщень
void ota_versions(char *from, char *to, size_t size);   // з якої на яку версію
