// Бот Cloudflare: пінг GET <Worker>/ping?key=<ключ> із заданою періодичністю.
// Без пінгу 15 хв Worker сам сповіщає в Telegram (cloudflare_algoritm.md).
#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

#include "config.h"

struct PingInfo {
    bool enabled;                       // адресу задано
    char url[cfg::kPingUrlMaxLen + 1];  // адреса Worker'а, як її ввели
    char key_hint[8];                   // останні 4 символи ключа (сам ключ не віддаємо)
    int64_t last_ok_ts;                 // Unix-час останнього успішного пінгу (0 — невідомо)
    int64_t last_ok_mono_us;            // те саме за esp_timer (-1 — ще не було в цьому завантаженні)
    int64_t last_try_mono_us;           // остання спроба (-1 — ще не було)
    bool last_ok;                       // результат останньої спроби
    char error[160];                    // текст останньої помилки (кирилиця — 2 байти на літеру)
    uint32_t ok_count, fail_count;      // з запуску
    uint32_t interval_ms;               // періодичність пінгу
};

void ping_init();   // налаштування з NVS — до старту задач

// Адреса: https://… без пробілів, '?', '#'. Ключ: лише латинські літери й цифри.
bool ping_url_valid(const char *url);
bool ping_key_valid(const char *key);

// Зберегти (NVS) і застосувати. Порожня адреса — вимкнути пінг; порожній ключ — залишити поточний.
esp_err_t ping_set(const char *url, const char *key);
// Періодичність пінгу, мс (cfg::kPingIntervalMinMs…kPingIntervalMaxMs); зберігається в NVS
bool ping_interval_valid(uint32_t ms);
esp_err_t ping_set_interval(uint32_t ms);

void ping_get_info(PingInfo *out);
void ping_request_now();   // пінг якнайшвидше (кнопка «Перевірити», команда ping)
void ping_poll();          // з задачі графіка раз на 10 с; сам вирішує, чи час пінгувати
// Тестове сповіщення «Немає зв'язку з Cloudflare» з реальними даними (команда cf_test)
void ping_post_test_event();

// Рядок стану: "вимкнено" / "останній успішний о 21:40 (3 хв. тому)" / "помилка: …"
void ping_status_text(char *buf, size_t size);
