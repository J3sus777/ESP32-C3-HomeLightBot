// Журнал світла: останні зміни стану для лічильників і звіту.
// Без ESP-IDF: поточний час — параметром, перевіряється на комп'ютері (arduino/tests)
#pragma once

#include <cstddef>
#include <cstdint>

enum class LogState : uint8_t { Off = 0, On = 1, NoData = 2 };

constexpr size_t kLogMax = 400;
constexpr int64_t kLogEpoch = 1704067200;     // 01.01.2024 00:00 UTC
constexpr int64_t kLogGapSec = 15 * 60;       // коротшу перерву в роботі плати не рахуємо

// Запис — 4 байти: 30 бітів — секунди від kLogEpoch, 2 біти — стан, що почався в цю мить
struct PowerLog {
    size_t n;
    uint32_t rec[kLogMax];
};

inline int64_t plog_ts(uint32_t r) { return kLogEpoch + (r >> 2); }
inline LogState plog_state(uint32_t r) { return static_cast<LogState>(r & 3); }

// Дописати зміну; false — такий стан уже останній або час неможливий. Повний журнал губить найстаріше
bool plog_add(PowerLog &l, LogState st, int64_t ts);

// Що було відомо під час запуску плати (значення з NVS — до змін, зроблених після запуску)
struct PlogBoot {
    bool on;             // чи є світло
    bool frozen;         // пауза власника: зміни — «немає даних»
    uint8_t flag;        // outage_flag
    int64_t boot_ts;
    int64_t since_ts;    // відомий початок поточного стану (0 — невідомо)
    int64_t off_ts;
    int64_t on_ts;
    int64_t alive_ts;    // коли плата востаннє точно працювала (0 — невідомо)
};
// Дописати те, що сталося, поки плата не працювала або не встигла записати
void plog_boot(PowerLog &l, const PlogBoot &b);

// Скільки відключень почалося від from до to включно
unsigned plog_count(const PowerLog &l, int64_t from, int64_t to);
// Початок останнього відключення; світла немає — того, що було перед поточним. 0 — у журналі немає
int64_t plog_last_outage(const PowerLog &l, bool power_on);

// Звіт (HTML для Telegram). Today і Daily — з 00:00, Weekly — останні 7 днів до цієї хвилини, Monthly — з 1-го числа
enum class LogReport : uint8_t { Today, Daily, Weekly, Monthly };
void plog_report(const PowerLog &l, int64_t now, LogReport kind, char *buf, size_t size);

// Північ дня ts і перше число його місяця за місцевим часом
int64_t plog_day_start(int64_t ts);
int64_t plog_month_start(int64_t ts);
