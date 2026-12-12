// Спільний стан між задачами (захищений м'ютексом або атомарний)
#pragma once

#include <atomic>
#include <cstdint>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "storage.h"

struct PowerState {
    bool power_on;           // поточний стан мережі
    int64_t since_ts;        // з якого часу (Unix, 0 — ще невідомо)
    int64_t since_mono_us;   // те саме за esp_timer (для уточнення після SNTP)
    int64_t on_ts;           // час останнього відновлення (Unix, 0 — невідомо)
    int64_t on_mono_us;      // -1, якщо відновлення не в цьому завантаженні
    int64_t off_mono_us;     // момент відключення за esp_timer, -1 — не в цьому завантаженні
    OutageStats stats;       // те, що зберігається в NVS
    // Запуск уже без світла, початок відключення не збережено: відомий лише момент запуску
    bool off_lost;
    int64_t boot_ts;         // Unix-час запуску (0 — ще невідомо)
    int64_t boot_mono_us;    // esp_timer запуску
};

void state_init();

void state_get_power(PowerState *out);
void state_set_power(const PowerState &in);

void state_get_telegram(TelegramSettings *out);
void state_set_telegram(const TelegramSettings &in);
bool state_telegram_configured();

extern std::atomic<bool> g_have_ip;              // є IPv4-адреса в домашній мережі

// Одне TLS-з'єднання за раз (Telegram і завантаження графіка) — бережемо пам'ять
extern SemaphoreHandle_t g_tls_mutex;
