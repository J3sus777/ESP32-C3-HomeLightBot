// Час: SNTP, часовий пояс Києва, форматування
#pragma once

#include <cstddef>
#include <cstdint>

void time_sync_init_tz();   // TZ — до старту мережі
void time_sync_start();     // SNTP — після net_start() (netif уже створено)

bool time_is_synced();

// Запасне джерело часу, якщо NTP недоступний: заголовок Date ("Tue, 29 Dec 2026 16:05:01 GMT")
void time_set_from_http_date(const char *date);

// Остання успішна синхронізація з NTP у цьому завантаженні: esp_timer (-1 — не було) і Unix-час
int64_t time_last_sync_mono();
int64_t time_last_sync_ts();

// Літній час (за TZ з config.h): 1 — діє літній, 0 — зимовий, -1 — час ще не синхронізовано
int time_dst_active();
// "так" / "ні, зимовий" / "невідомо (...)"
const char *time_dst_text();
// Момент наступного переходу на літній/зимовий час після from (Unix); 0 — переходів немає
int64_t time_next_dst_change(int64_t from);
// Дата наступного переходу "ДД.ММ.РРРР" і напрямок; false — невідомо.
bool time_next_dst_date(char *buf, size_t size, bool *to_summer);

// Активний NTP-сервер (або пріоритетний з позначкою «очікування»)
void time_ntp_server(char *buf, size_t size);

// Unix-час події: ts або перерахунок з esp_timer (mono_us >= 0); 0 — невідомо
int64_t time_resolve(int64_t ts, int64_t mono_us);

// "ДД.ММ.РРРР ГГ:ХХ" або "час уточнюється"
void fmt_datetime(int64_t ts, char *buf, size_t size);
// "ГГ:ХХ" або "час уточнюється"
void fmt_hhmm(int64_t ts, char *buf, size_t size);
// Тривалість: "2 дні 3 год" / "1 год 25 хв" / "7 хв" / "менше хвилини"
void fmt_duration(int64_t seconds, char *buf, size_t size);
// Скільки минуло за годинником: з 12:59 до 22:02 — рівно 9 год 3 хв, хоч би які були секунди
int64_t clock_span_s(int64_t from_ts, int64_t to_ts);
