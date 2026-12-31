// Детекція наявності електромережі (АЦП), фіксація відключень, кнопка BOOT
#pragma once

#include <cstddef>
#include <cstdint>

#include "power_log.h"

struct PowerState;

bool power_monitor_init();          // АЦП + початковий стабільний стан (до старту Wi-Fi)
void power_monitor_start();         // стан при запуску + задача power_task
void power_monitor_request_clear(); // очистити статистику (виконується в power_task)
// Telegram уже розіслав: вимкнення (час за esp_timer) і появу світла (Unix-час) — після перезапуску не повторюємо
void power_monitor_off_told(int64_t off_mono_us);
void power_monitor_on_told(int64_t on_ts);
// Надіслати ще раз усе, про що не сповістили; false — нічого такого немає
bool power_monitor_resend_unsent();

// Лічильники з журналу світла (power_log.h)
struct PowerLogInfo {
    unsigned today;           // відключень, що почалися сьогодні
    unsigned month;           // … з 1-го числа
    int64_t last_outage_ts;   // початок останнього відключення; світла немає — попереднього. 0 — немає в журналі
};
void power_log_info(PowerLogInfo *out);
void power_log_report(LogReport kind, char *buf, size_t size);   // текст кнопок «Звіт»

void log_heap(const char *where);

// З якого часу поточний стан мережі: "12.12.2026 00:50" / "час уточнюється" / "невідомо (…)"
void power_fmt_since(const PowerState &st, char *buf, size_t size);
// Скільки вже триває поточний стан — світло є або немає, с; -1 — невідомо
int64_t power_state_age_s(const PowerState &st);
// Те саме текстом: "3 год 15 хв" / "щонайменше 2 год"; false — точний початок невідомий
bool power_fmt_state_duration(const PowerState &st, char *buf, size_t size);
