// Детекція наявності електромережі (АЦП), фіксація відключень, кнопка BOOT
#pragma once

#include <cstddef>

struct PowerState;

bool power_monitor_init();          // АЦП + початковий стабільний стан (до старту Wi-Fi)
void power_monitor_start();         // стартова логіка v1.6 + задача power_task
void power_monitor_request_clear(); // очистити статистику (виконується в power_task)

void log_heap(const char *where);

// З якого часу поточний стан мережі: "12.12.2026 00:50" / "час уточнюється" / "невідомо (…)"
void power_fmt_since(const PowerState &st, char *buf, size_t size);
// Тривалість поточного відключення; false — світло є
bool power_fmt_outage_duration(const PowerState &st, char *buf, size_t size);
