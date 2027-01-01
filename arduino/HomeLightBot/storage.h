// Збереження в NVS (namespace "lw")
#pragma once

#include <cstddef>
#include <cstdint>
#include <ctime>

#include "esp_err.h"

#include "config.h"

struct TelegramSettings {
    char token[cfg::kTokenMaxLen + 1];
    char chat_id[cfg::kChatIdMaxLen + 1];
    char group_id[cfg::kChatIdMaxLen + 1];
};

struct OutageStats {
    uint32_t outage_cnt;   // кількість відключень
    int64_t off_ts;        // Unix-час останнього відключення (0 — невідомо)
    int64_t on_ts;         // Unix-час останньої появи світла (0 — невідомо)
    uint8_t outage_flag;   // 0 — світло є; 1 — немає, і про це вже повідомили; 2 — немає, ще не повідомили
    uint32_t last_out_s;   // тривалість останнього відключення, с
};

// Відключення, про які ще не вдалося повідомити (не було інтернету): список переживає перезапуск
struct OutageRec {
    int64_t off_ts;
    int64_t on_ts;
};
constexpr size_t kUnsentMax = 12;

constexpr size_t kPwHashLen = 32;
constexpr size_t kPwSaltLen = 16;

esp_err_t storage_init();

esp_err_t storage_load_telegram(TelegramSettings *out);
esp_err_t storage_save_telegram(const TelegramSettings &in);
esp_err_t storage_clear_telegram();

esp_err_t storage_load_stats(OutageStats *out);
esp_err_t storage_save_stats(const OutageStats &in);
size_t storage_load_unsent(OutageRec out[kUnsentMax]);   // скільки записів прочитано
esp_err_t storage_save_unsent(const OutageRec *in, size_t n);

// Журнал світла (записи power_log.h)
size_t storage_load_log(uint32_t *out, size_t max);   // скільки записів прочитано
esp_err_t storage_save_log(const uint32_t *in, size_t n);
// Коли плата востаннє точно працювала (Unix-час, 0 — невідомо)
esp_err_t storage_load_alive(int64_t *ts);
esp_err_t storage_save_alive(int64_t ts);

// Повертає ESP_ERR_NVS_NOT_FOUND, якщо пароль ще не задано
esp_err_t storage_load_password(uint8_t hash[kPwHashLen], uint8_t salt[kPwSaltLen]);
esp_err_t storage_save_password(const uint8_t hash[kPwHashLen], const uint8_t salt[kPwSaltLen]);
esp_err_t storage_clear_password();
// PIN-код команд Telegram (той самий формат: SHA-256 + сіль)
esp_err_t storage_load_pin(uint8_t hash[kPwHashLen], uint8_t salt[kPwSaltLen]);
esp_err_t storage_save_pin(const uint8_t hash[kPwHashLen], const uint8_t salt[kPwSaltLen]);
esp_err_t storage_clear_pin();

// Графік відключень: черга ("6.1") і збережений графік (blob модуля schedule)
// Розташування для графіка: "kyiv", "kyiv-region" або "off" (синхронізацію вимкнено)
esp_err_t storage_load_sched_region(char *buf, size_t size);
esp_err_t storage_save_sched_region(const char *region);
esp_err_t storage_load_sched_group(char *buf, size_t size);
esp_err_t storage_save_sched_group(const char *group);
esp_err_t storage_load_sched_cache(void *buf, size_t size);   // помилка, якщо розмір не збігається
esp_err_t storage_save_sched_cache(const void *buf, size_t size);
esp_err_t storage_clear_sched_cache();
esp_err_t storage_load_sched_daily(int64_t *day);   // північ дня, за який уже надіслано щоденний графік
esp_err_t storage_save_sched_daily(int64_t day);

// Wi-Fi: домашня мережа і пароль точки доступу для налаштування
esp_err_t storage_load_wifi(char *ssid, size_t ssid_size, char *pass, size_t pass_size);
esp_err_t storage_save_wifi(const char *ssid, const char *pass);
esp_err_t storage_clear_wifi();
esp_err_t storage_load_ap_pass(char *buf, size_t size);
esp_err_t storage_save_ap_pass(const char *pass);
esp_err_t storage_clear_ap_pass();

// Останній відомий стан літнього часу (0/1) — щоб помітити перехід і після перезапуску
esp_err_t storage_load_dst(uint8_t *dst);
esp_err_t storage_save_dst(uint8_t dst);

// Unix-час останньої успішної синхронізації з NTP (зберігається не частіше cfg::kNtpPersistSec)
esp_err_t storage_load_ntp_ok(int64_t *ts);
esp_err_t storage_save_ntp_ok(int64_t ts);

// Останнє успішне завантаження графіка (Unix-час, 0 — невідомо)
esp_err_t storage_load_sched_ok(int64_t *ts);
esp_err_t storage_save_sched_ok(int64_t ts);
// Аварійні / екстрені відключення (біти kSchedEmerg*) — без повторних сповіщень після перезапуску
// Пауза бота: до якого Unix-часу; 0 — немає, INT64_MAX — поки власник не зніме
esp_err_t storage_load_pause(int64_t *until);
esp_err_t storage_save_pause(int64_t until);
// Загальні значення за ключем (ключ до 15 символів)
esp_err_t storage_get_i64(const char *key, int64_t *v);
esp_err_t storage_set_i64(const char *key, int64_t v);
esp_err_t storage_get_str(const char *key, char *buf, size_t size);
esp_err_t storage_set_str(const char *key, const char *v);
esp_err_t storage_erase(const char *key);
esp_err_t storage_clear_settings();   // усі налаштування; статистика й журнал відключень лишаються
esp_err_t storage_load_emerg(uint8_t *flags);
esp_err_t storage_save_emerg(uint8_t flags);
// Останній пост каналу ДТЕК, про який уже сповістили
esp_err_t storage_load_emerg_post(uint32_t *id);
esp_err_t storage_save_emerg_post(uint32_t id);
// Район Київської області: 1…7, 0 — не вибрано
esp_err_t storage_load_sched_district(uint8_t *n);
esp_err_t storage_save_sched_district(uint8_t n);

// Бот Cloudflare: адреса Worker'а і ключ пінгу (порожня адреса — пінг вимкнено)
esp_err_t storage_load_ping(char *url, size_t url_size, char *key, size_t key_size);
esp_err_t storage_save_ping(const char *url, const char *key);
esp_err_t storage_load_ping_interval(uint32_t *ms);   // 0 — не задано
esp_err_t storage_save_ping_interval(uint32_t ms);
