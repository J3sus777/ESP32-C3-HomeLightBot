#include "power_monitor.h"

#include <atomic>
#include <ctime>

#include "esp_adc/adc_oneshot.h"
#include "esp_heap_caps.h"
#include "hlb_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_state.h"
#include "auth.h"
#include "config.h"
#include "esp_system.h"
#include "net_info.h"
#include "serial_cmd.h"
#include "storage.h"
#include "telegram.h"
#include "time_sync.h"

static const char *TAG = "power";

static adc_oneshot_unit_handle_t s_adc;
static adc_channel_t s_chan;
static bool s_stable_on = true;
static std::atomic<bool> s_clear_req{false};
static bool s_need_ts_fix = false;     // є події з невідомим Unix-часом
static bool s_last_out_pending = false; // тривалість останнього відключення ще не порахована

void log_heap(const char *where)
{
    ESP_LOGI("heap", "[%s] вільно %u, мінімум %u, найбільший блок %u", where,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

static int read_raw()
{
    int raw = 0;
    esp_err_t err = adc_oneshot_read(s_adc, s_chan, &raw);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Помилка читання АЦП: %s", esp_err_to_name(err));
        return -1;
    }
    return raw;
}

static int64_t now_ts_or_zero()
{
    return time_is_synced() ? static_cast<int64_t>(time(nullptr)) : 0;
}

bool power_monitor_init()
{
    adc_unit_t unit;
    ESP_ERROR_CHECK(adc_oneshot_io_to_channel(cfg::kPowerSensePin, &unit, &s_chan));
    adc_oneshot_unit_init_cfg_t unit_cfg = {};
    unit_cfg.unit_id = unit;
    unit_cfg.ulp_mode = ADC_ULP_MODE_DISABLE;
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit_cfg, &s_adc));
    adc_oneshot_chan_cfg_t ch_cfg = {};
    ch_cfg.atten = ADC_ATTEN_DB_12;           // діапазон ~0..3,3 В
    ch_cfg.bitwidth = ADC_BITWIDTH_12;        // значення 0..4095
    ESP_ERROR_CHECK(adc_oneshot_config_channel(s_adc, s_chan, &ch_cfg));

    // Кнопка BOOT і світлодіод
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << cfg::kBootButtonPin;
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    ESP_ERROR_CHECK(gpio_config(&io));
    io.pin_bit_mask = 1ULL << cfg::kLedPin;
    io.mode = GPIO_MODE_OUTPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&io));
    gpio_set_level(cfg::kLedPin, cfg::kLedActiveLow ? 1 : 0);

    // Початковий стан: kDebounceSamples однакових зчитувань поспіль
    bool last = false;
    uint8_t same = 0;
    for (int i = 0; i < 50 && same < cfg::kDebounceSamples; i++) {
        int raw = read_raw();
        bool on = raw >= cfg::kPowerThresholdRaw;
        same = (i == 0 || on != last) ? 1 : static_cast<uint8_t>(same + 1);
        last = on;
        if (same < cfg::kDebounceSamples) {
            vTaskDelay(pdMS_TO_TICKS(cfg::kPowerSampleMs));
        }
        if (i == 0 || same >= cfg::kDebounceSamples) {
            ESP_LOGI(TAG, "АЦП: %d (поріг %d)", raw, cfg::kPowerThresholdRaw);
        }
    }
    s_stable_on = last;
    ESP_LOGI(TAG, "Початковий стан мережі: %s", s_stable_on ? "ПРИСУТНЯ" : "ВІДСУТНЯ");
    return s_stable_on;
}

static void post(TgEventType type, int64_t ts, int64_t mono, int64_t off_ts, int64_t off_mono, bool startup_power,
                 const PowerState *lost = nullptr)
{
    TgEvent ev = {};
    ev.lost_boot_mono_us = lost ? lost->boot_mono_us : -1;
    ev.lost_boot_ts = lost ? time_resolve(lost->boot_ts, lost->boot_mono_us) : 0;
    ev.type = type;
    ev.ts = ts;
    ev.mono_us = mono;
    ev.off_ts = off_ts;
    ev.off_mono_us = off_mono;
    ev.startup_power_on = startup_power;
    ev.deferred = !g_have_ip;   // мережі немає в момент події — повідомлення буде відкладеним
    telegram_post(ev);
}

// Зафіксувати відключення в стані та NVS (без повідомлення)
static void record_outage(PowerState &st, int64_t ts, int64_t mono)
{
    st.power_on = false;
    st.since_ts = ts;
    st.since_mono_us = mono;
    st.off_mono_us = mono;
    st.stats.off_ts = ts;
    st.stats.outage_flag = 1;
    if (telegram_paused()) {
        ESP_LOGI(TAG, "Пауза (/pause) — відключення не рахуємо в статистиці");
    } else {
        st.stats.outage_cnt++;
    }
    if (ts == 0) {
        s_need_ts_fix = true;
    }
}

static void handle_power_off()
{
    PowerState st;
    state_get_power(&st);
    int64_t mono = esp_timer_get_time();
    int64_t ts = now_ts_or_zero();
    record_outage(st, ts, mono);
    state_set_power(st);

    post(TgEventType::PowerOff, ts, mono, 0, -1, false);
    ESP_LOGW(TAG, "СВІТЛО ВИМКНУЛИ (відключення №%u)", (unsigned)st.stats.outage_cnt);
    storage_save_stats(st.stats);
}

static void handle_power_on()
{
    PowerState st;
    state_get_power(&st);
    int64_t mono = esp_timer_get_time();
    int64_t ts = now_ts_or_zero();

    // Тривалість: за Unix-часом або esp_timer. На паузі не оновлюємо
    int64_t off = time_resolve(st.stats.off_ts, st.off_mono_us);
    uint32_t keep_last = st.stats.last_out_s;
    bool paused = telegram_paused();
    if (ts > 0 && off > 0) {
        st.stats.last_out_s = static_cast<uint32_t>(ts - off);
        s_last_out_pending = false;
    } else if (st.off_mono_us >= 0) {
        st.stats.last_out_s = static_cast<uint32_t>((mono - st.off_mono_us) / 1000000);
        s_last_out_pending = false;
    } else if (st.off_lost) {
        st.stats.last_out_s = 0;   // тривалість невідома назавжди — не вигадуємо
        s_last_out_pending = false;
    } else {
        s_last_out_pending = true;
        s_need_ts_fix = true;
    }
    if (paused) {
        st.stats.last_out_s = keep_last;
        s_last_out_pending = false;
    }
    int64_t off_mono = st.off_mono_us;
    PowerState lost = st;
    bool was_lost = st.off_lost;
    st.off_lost = false;

    st.power_on = true;
    st.since_ts = ts;
    st.since_mono_us = mono;
    st.on_ts = ts;
    st.on_mono_us = mono;
    st.stats.outage_flag = 0;
    if (ts == 0) {
        s_need_ts_fix = true;
    }
    state_set_power(st);

    post(TgEventType::PowerOn, ts, mono, off, off_mono, true, was_lost ? &lost : nullptr);
    ESP_LOGW(TAG, "СВІТЛО З'ЯВИЛОСЯ (тривалість %u с)", (unsigned)st.stats.last_out_s);
    storage_save_stats(st.stats);
}

// Коли SNTP спрацював — перераховуємо мітки, збережені як «невідомо»
static void fix_timestamps()
{
    if (!s_need_ts_fix || !time_is_synced()) {
        return;
    }
    PowerState st;
    state_get_power(&st);
    st.since_ts = time_resolve(st.since_ts, st.since_mono_us);
    st.on_ts = time_resolve(st.on_ts, st.on_mono_us);
    st.boot_ts = time_resolve(st.boot_ts, st.boot_mono_us);
    if (st.stats.off_ts == 0 && st.off_mono_us >= 0) {
        st.stats.off_ts = time_resolve(0, st.off_mono_us);
    }
    if (s_last_out_pending && st.on_ts > 0 && st.stats.off_ts > 0) {
        st.stats.last_out_s = static_cast<uint32_t>(st.on_ts - st.stats.off_ts);
        s_last_out_pending = false;
    }
    state_set_power(st);
    s_need_ts_fix = false;
    storage_save_stats(st.stats);
    ESP_LOGI(TAG, "Мітки часу уточнено після синхронізації");
}

static void handle_clear()
{
    if (!s_clear_req.exchange(false)) {
        return;
    }
    PowerState st;
    state_get_power(&st);
    st.stats.outage_cnt = 0;
    st.stats.last_out_s = 0;
    // Поточне відключення (якщо триває) не забуваємо, щоб порахувати його тривалість
    if (st.power_on) {
        st.stats.off_ts = 0;
        st.stats.outage_flag = 0;
    }
    state_set_power(st);
    storage_save_stats(st.stats);
    ESP_LOGI(TAG, "Статистику очищено");
}

void power_monitor_request_clear()
{
    s_clear_req = true;
}

static void set_led(bool on)
{
    gpio_set_level(cfg::kLedPin, (on ^ cfg::kLedActiveLow) ? 1 : 0);
}

// Кнопка BOOT (дія після відпускання): 1–4 с — точка доступу; 5–9 с — settings_reset;
// 10 с+ — забути Wi-Fi і перезапуститися.
static void button_poll()
{
    static uint32_t held_ms = 0;
    static uint32_t blink = 0;
    bool pressed = gpio_get_level(cfg::kBootButtonPin) == 0;

    if (pressed) {
        held_ms += cfg::kPowerSampleMs;
        uint32_t n = held_ms / cfg::kPowerSampleMs;
        if (held_ms == cfg::kApHoldMs) {
            ESP_LOGW(TAG, "BOOT: відпустіть — увімкнеться точка доступу. 5 с — скидання Telegram і пароля, "
                          "10 с — забути Wi-Fi");
        } else if (held_ms == cfg::kResetSettingsHoldMs) {
            ESP_LOGW(TAG, "BOOT 5 с: відпустіть — буде скинуто Telegram, пароль веб-інтерфейсу і пароль "
                          "точки доступу (до стандартного)");
        } else if (held_ms == cfg::kResetWifiHoldMs) {
            ESP_LOGW(TAG, "BOOT 10 с: відпустіть — плата забуде мережу Wi-Fi і перезавантажиться");
        }
        if (held_ms >= cfg::kResetWifiHoldMs) {
            set_led(n % 2);          // швидке блимання
        } else if (held_ms >= cfg::kResetSettingsHoldMs) {
            set_led((n / 3) % 2);    // повільне блимання
        } else if (held_ms >= cfg::kApHoldMs) {
            set_led(true);
        }
        return;
    }

    if (held_ms >= cfg::kResetWifiHoldMs) {
        ESP_LOGW(TAG, "Мережу Wi-Fi забуто — перезавантаження, після нього увімкнеться точка доступу");
        net_clear_credentials();
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    } else if (held_ms >= cfg::kApHoldMs && held_ms < cfg::kResetSettingsHoldMs) {
        net_request_ap(true);
    }
    if (held_ms >= cfg::kResetSettingsHoldMs && held_ms < cfg::kResetWifiHoldMs) {
        app_reset_settings();
    }
    if (held_ms > 0) {
        set_led(false);
    }
    held_ms = 0;

    if (net_ap_active()) {
        set_led((++blink / (1000 / cfg::kPowerSampleMs)) % 2);
    } else if (blink) {
        blink = 0;
        set_led(false);
    }
}

static void power_task(void *)
{
    uint8_t same = 0;
    bool last = s_stable_on;
    TickType_t wake = xTaskGetTickCount();
    int64_t last_heap_log = esp_timer_get_time();

    for (;;) {
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(cfg::kPowerSampleMs));

        int raw = read_raw();
        if (raw >= 0) {
            bool on = raw >= cfg::kPowerThresholdRaw;
            same = (on == last) ? static_cast<uint8_t>(same < 255 ? same + 1 : same) : 1;
            last = on;
            if (same >= cfg::kDebounceSamples && on != s_stable_on) {
                s_stable_on = on;
                ESP_LOGI(TAG, "АЦП: %d", raw);
                if (on) {
                    handle_power_on();
                } else {
                    handle_power_off();
                }
            }
        }

        fix_timestamps();
        handle_clear();
        button_poll();

        int64_t now = esp_timer_get_time();
        if (now - last_heap_log >= static_cast<int64_t>(cfg::kHeapLogPeriodMs) * 1000) {
            last_heap_log = now;
            log_heap("періодично");
        }
    }
}

void power_monitor_start()
{
    OutageStats stats;
    storage_load_stats(&stats);

    PowerState st;
    state_get_power(&st);
    st.stats = stats;
    int64_t mono = esp_timer_get_time();
    int64_t ts = now_ts_or_zero();
    st.since_ts = ts;
    st.since_mono_us = mono;
    st.on_mono_us = -1;
    st.off_mono_us = -1;
    st.boot_ts = ts;
    st.boot_mono_us = mono;
    st.off_lost = false;
    if (ts == 0) {
        s_need_ts_fix = true;
    }

    ESP_LOGI(TAG, "Статистика: відключень %u, прапорець відключення %u, останнє %u с",
             (unsigned)stats.outage_cnt, stats.outage_flag, (unsigned)stats.last_out_s);

    if (stats.outage_flag && s_stable_on) {
        // Відключення без відновлення: плата вимкнулась, бо розрядився акумулятор
        ESP_LOGW(TAG, "Акумулятор розрядився під час відключення — живлення відновлено");
        st.power_on = true;
        st.on_ts = ts;
        st.on_mono_us = mono;
        if (telegram_paused()) {
            // пауза: «Останнє відключення» не змінюємо
        } else if (ts > 0 && stats.off_ts > 0) {
            st.stats.last_out_s = static_cast<uint32_t>(ts - stats.off_ts);
        } else {
            s_last_out_pending = true;
            s_need_ts_fix = true;
        }
        st.stats.outage_flag = 0;
        state_set_power(st);
        storage_save_stats(st.stats);
        post(TgEventType::BatteryDead, ts, mono, stats.off_ts, -1, true);
    } else {
        st.power_on = s_stable_on;
        if (!s_stable_on) {
            if (!stats.outage_flag) {
                record_outage(st, ts, mono);
                storage_save_stats(st.stats);
            } else {
                // Перезапуск під час відключення: відлік від збереженого off_ts
                st.since_ts = stats.off_ts;
                st.since_mono_us = -1;
                st.off_lost = stats.off_ts == 0;   // початок не встигли зберегти — втрачено
            }
        }
        state_set_power(st);
        post(TgEventType::Startup, ts, mono, st.stats.off_ts, st.off_mono_us, s_stable_on);
    }

    xTaskCreate(power_task, "power", cfg::kPowerTaskStack, nullptr, cfg::kPowerTaskPrio, nullptr);
}

void power_fmt_since(const PowerState &st, char *buf, size_t size)
{
    if (!st.power_on && st.off_lost) {
        int64_t boot = time_resolve(st.boot_ts, st.boot_mono_us);
        if (boot > 0) {
            char t[24];
            fmt_datetime(boot, t, sizeof(t));
            snprintf(buf, size, "невідомо (плата запустилася вже без світла %s)", t);
        } else {
            snprintf(buf, size, "невідомо (плата запустилася вже без світла)");
        }
        return;
    }
    fmt_datetime(time_resolve(st.since_ts, st.since_mono_us), buf, size);
}

bool power_fmt_outage_duration(const PowerState &st, char *buf, size_t size)
{
    if (st.power_on) {
        buf[0] = '\0';
        return false;
    }
    int64_t off = time_resolve(st.stats.off_ts, st.off_mono_us);
    if (off > 0 && time_is_synced()) {
        fmt_duration(static_cast<int64_t>(time(nullptr)) - off, buf, size);
    } else if (st.off_mono_us >= 0) {
        fmt_duration((esp_timer_get_time() - st.off_mono_us) / 1000000, buf, size);
    } else if (st.off_lost) {
        char d[48];
        fmt_duration((esp_timer_get_time() - st.boot_mono_us) / 1000000, d, sizeof(d));
        snprintf(buf, size, "невідомо (понад %s)", d);
    } else {
        snprintf(buf, size, "час уточнюється");
    }
    return true;
}
