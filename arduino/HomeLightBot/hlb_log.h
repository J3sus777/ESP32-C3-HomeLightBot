// ESP_LOGx проєкту -> Serial Monitor (у ядрі Arduino журнал IDF лише з помилками).
// Підключати ОСТАННІМ серед заголовків.
#pragma once

#include <cstdarg>

#include "esp_log.h"

void hlb_log_init();   // після Serial.begin(): помилки бібліотек ESP-IDF теж ідуть у Serial
void hlb_log(char level, const char *tag, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

#undef ESP_LOGE
#undef ESP_LOGW
#undef ESP_LOGI
#undef ESP_LOGD
#undef ESP_LOGV
#define ESP_LOGE(tag, fmt, ...) hlb_log('E', tag, fmt, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) hlb_log('W', tag, fmt, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) hlb_log('I', tag, fmt, ##__VA_ARGS__)
// Налагоджувальні повідомлення не виводимо, але формат перевіряє компілятор
#define ESP_LOGD(tag, fmt, ...) do { if (0) hlb_log('D', tag, fmt, ##__VA_ARGS__); } while (0)
#define ESP_LOGV(tag, fmt, ...) do { if (0) hlb_log('V', tag, fmt, ##__VA_ARGS__); } while (0)
