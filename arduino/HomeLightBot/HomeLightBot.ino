/*
 * HomeLightBot v2.1.1 (Arduino) — прошивка для ESP32-C3 SuperMini, версія для Arduino IDE
 *
 * Стежить за електромережею, сповіщає в Telegram, знає графік відключень ДТЕК.
 *
 * Arduino IDE: плата "ESP32C3 Dev Module" (esp32 3.3.x / 4.0.x), USB CDC On Boot: Enabled,
 * Partition Scheme: Minimal SPIFFS (1.9MB APP with OTA) — для оновлення через веб-інтерфейс. Сторонні бібліотеки не потрібні.
 * Налаштування і перший запуск — README.md у корені проєкту; команди Serial Monitor — help.
 *
 * Окремий продукт, натхненний проєктом Light Watcher v1.6:
 *   https://github.com/Stanislav-developer/Light_Watcher
 *   Автори оригіналу: Stanislav Turii (https://github.com/Stanislav-developer)
 *                     Noctyon (https://github.com/Noctyon)
 *
 * MIT License (повний текст — файл LICENSE)
 *
 * Copyright (c) 2026 Stanislav (Light Watcher)
 * Copyright (c) 2026 J3sus777 (HomeLightBot)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include <Arduino.h>

#include "esp_event.h"

#include "app_state.h"
#include "auth.h"
#include "config.h"
#include "net_info.h"
#include "ota.h"
#include "ping.h"
#include "power_monitor.h"
#include "schedule.h"
#include "serial_cmd.h"
#include "storage.h"
#include "telegram.h"
#include "time_sync.h"
#include "web_server.h"
#include "hlb_log.h"   // останнім: перевизначає ESP_LOGx після заголовків Arduino

static const char *TAG = "app_main";

void setup()
{
    Serial.begin(115200);
    hlb_log_init();
    delay(1500);   // час, щоб Serial Monitor встиг під'єднатися після перезапуску

    ESP_LOGI(TAG, "Запуск HomeLightBot v%s (Arduino), причина: %s", cfg::kFwVersion, reset_reason_str());

    ESP_ERROR_CHECK(storage_init());
    state_init();
    auth_init();

    TelegramSettings tg;
    storage_load_telegram(&tg);
    state_set_telegram(tg);

    time_sync_init_tz();

    // Пріоритет: детекція світла -> Wi-Fi -> Telegram -> веб-інтерфейс
    power_monitor_init();
    telegram_init();
    ota_init();      // після telegram_init: сповіщення про результат оновлення
    schedule_init();
    ping_init();

    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(err);
    }

    net_start();
    time_sync_start();

    power_monitor_start();
    telegram_start();
    schedule_start();
    ESP_ERROR_CHECK(web_server_start());

    log_heap("старт завершено");
    ESP_LOGI(TAG, "Команди Serial Monitor: help, status, reboot, ap, scan, wifi, ping, wifi_reset, settings_reset (повний список — help)");
}

void loop()
{
    net_loop();          // таймер точки доступу, повтори підключення, mDNS
    serial_cmd_poll();   // команди з Serial Monitor
    delay(50);
}
