#include "power_monitor.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "esp_adc/adc_oneshot.h"
#include "esp_heap_caps.h"
#include "hlb_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "app_state.h"
#include "auth.h"
#include "config.h"
#include "esp_system.h"
#include "net_info.h"
#include "power_log.h"
#include "serial_cmd.h"
#include "storage.h"
#include "telegram.h"
#include "time_sync.h"

static const char *TAG = "power";

static adc_oneshot_unit_handle_t s_adc;
static adc_channel_t s_chan;
static bool s_stable_on = true;
static std::atomic<bool> s_clear_req{false};
static std::atomic<int64_t> s_told_mono{-2};   // off_mono_us вимкнення, яке розіслав Telegram; -2 — нічого
static std::atomic<int64_t> s_told_on{0};      // час появи світла, яку розіслав Telegram; 0 — нічого
static OutageRec s_unsent[kUnsentMax];         // відключення минулися, а сповістити про них ще не вдалося
static std::atomic<size_t> s_unsent_n{0};      // змінює лише power_task
static std::atomic<bool> s_resend{false};
static bool s_need_ts_fix = false;     // є події з невідомим Unix-часом
// Відключення з минулого завантаження, тривалість якого можна порахувати лише після SNTP
static int64_t s_pend_off_ts = 0;      // 0 — нічого не чекаємо
static int64_t s_pend_on_mono = -1;

// Зміну стану підтверджуємо, коли вона протрималася cfg::kConfirmMs: блимання не рахуємо
static PowerState s_before;            // стан до непідтвердженої зміни
static int64_t s_before_pend_off = 0;
static int64_t s_before_pend_on = -1;
static TgEvent s_hold;                 // сповіщення, що чекає підтвердження
static int64_t s_hold_until = 0;       // esp_timer; 0 — нічого не чекаємо
static bool s_hold_frozen = false;     // зміна сталася під час паузи власника

// Журнал: пише лише power_task, читає ще й telegram — під s_log_mtx
static SemaphoreHandle_t s_log_mtx;
static PowerLog s_log;
struct LogPend {
    LogState st;
    int64_t ts;
    int64_t mono;
};
static LogPend s_log_pend[32];         // зміни, що чекають на синхронізацію годинника
static size_t s_log_pend_n = 0;
static PlogBoot s_boot;                // стан під час запуску: запишемо, коли знатимемо час
static int64_t s_boot_mono = 0;
static bool s_boot_wait = false;
static bool s_was_frozen = false;
static int64_t s_log_retry = -1;       // esp_timer: коли повторити невдалий запис у NVS, -1 — усе збережено
static int64_t s_alive_next = 0;       // esp_timer: коли знову записати alive_ts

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

// Годинник могли підвести назад — тоді 0, а не «49710 днів»
static uint32_t span_s(int64_t from_ts, int64_t to_ts)
{
    return static_cast<uint32_t>(clock_span_s(from_ts, to_ts));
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

// prev_* — початок стану, що закінчився: для PowerOff — поява світла, для PowerOn — відключення
static TgEvent make_event(TgEventType type, int64_t ts, int64_t mono, int64_t prev_ts, int64_t prev_mono,
                          bool startup_power, const PowerState *lost = nullptr)
{
    TgEvent ev = {};
    ev.lost_boot_mono_us = lost ? lost->boot_mono_us : -1;
    ev.lost_boot_ts = lost ? time_resolve(lost->boot_ts, lost->boot_mono_us) : 0;
    ev.type = type;
    ev.ts = ts;
    ev.mono_us = mono;
    ev.off_ts = prev_ts;
    ev.off_mono_us = prev_mono;
    ev.startup_power_on = startup_power;
    return ev;
}

static void log_push(LogState st, int64_t ts, int64_t mono)
{
    constexpr size_t kMax = sizeof(s_log_pend) / sizeof(s_log_pend[0]);
    if (s_log_pend_n == kMax) {   // губимо найстаріше відключення цілком: вимкнення і появу світла
        memmove(s_log_pend, s_log_pend + 2, (kMax - 2) * sizeof(s_log_pend[0]));
        s_log_pend_n -= 2;
    }
    s_log_pend[s_log_pend_n++] = {st, ts, mono};
}

// Дописати в журнал усе, що сталося, — щойно відомий час
static void log_flush()
{
    if (!time_is_synced()) {
        return;
    }
    bool changed = false;
    if (s_boot_wait || s_log_pend_n) {
        xSemaphoreTake(s_log_mtx, portMAX_DELAY);
        const size_t n = s_log.n;
        const uint32_t last = n ? s_log.rec[n - 1] : 0;
        if (s_boot_wait) {
            s_boot.boot_ts = time_resolve(0, s_boot_mono);
            plog_boot(s_log, s_boot);
            s_boot_wait = false;
        }
        for (size_t i = 0; i < s_log_pend_n; i++) {
            plog_add(s_log, s_log_pend[i].st, time_resolve(s_log_pend[i].ts, s_log_pend[i].mono));
        }
        s_log_pend_n = 0;
        changed = s_log.n != n || (s_log.n && s_log.rec[s_log.n - 1] != last);
        xSemaphoreGive(s_log_mtx);
    }
    const int64_t now = esp_timer_get_time();
    if (changed || (s_log_retry >= 0 && now >= s_log_retry)) {
        s_log_retry = storage_save_log(s_log.rec, s_log.n) == ESP_OK ? -1 : now + 60 * 1000000LL;
    }
}

static LogState log_last()
{
    return s_log_pend_n ? s_log_pend[s_log_pend_n - 1].st : s_log.n ? plog_state(s_log.rec[s_log.n - 1]) : LogState::NoData;
}

static void log_poll()
{
    log_flush();
    const bool frozen = telegram_stats_frozen();
    if (frozen) {
        s_was_frozen = true;
    } else if (s_was_frozen && !s_hold_until) {   // пауза закінчилася — далі знову рахуємо
        s_was_frozen = false;
        PowerState st;
        state_get_power(&st);
        if (!st.power_on && log_last() == LogState::NoData) {
            st.stats.outage_cnt++;   // світло зникло під час паузи: у журналі відключення починається зараз
            state_set_power(st);
            storage_save_stats(st.stats);
        }
        log_push(st.power_on ? LogState::On : LogState::Off, now_ts_or_zero(), esp_timer_get_time());
        log_flush();
    }
    const int64_t now = esp_timer_get_time();
    if (time_is_synced() && now >= s_alive_next) {
        s_alive_next = now + static_cast<int64_t>(cfg::kAliveSaveMs) * 1000;
        storage_save_alive(static_cast<int64_t>(time(nullptr)));
    }
}

void power_log_info(PowerLogInfo *out)
{
    PowerState st;
    state_get_power(&st);
    const int64_t now = static_cast<int64_t>(time(nullptr));
    const int64_t today = plog_day_start(now);
    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    out->today = plog_count(s_log, today, now);
    out->month = plog_count(s_log, plog_month_start(now), now);
    out->last_outage_ts = plog_last_outage(s_log, st.power_on);
    // Світло щойно зникло, зміна ще підтверджується
    if (!st.power_on && s_log.n && plog_state(s_log.rec[s_log.n - 1]) == LogState::On &&
        time_resolve(st.stats.off_ts, st.off_mono_us) >= today) {
        out->today++;
        out->month++;
    }
    xSemaphoreGive(s_log_mtx);
}

void power_log_report(LogReport kind, char *buf, size_t size)
{
    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    plog_report(s_log, static_cast<int64_t>(time(nullptr)), kind, buf, size);
    xSemaphoreGive(s_log_mtx);
}

// Світло з'явилося: поки сповіщення не розіслано, відключення зберігаємо — плата може перезапуститися
static void remember_unsent(const TgEvent &ev)
{
    const OutageRec r = {time_resolve(ev.off_ts, ev.off_mono_us), time_resolve(ev.ts, ev.mono_us)};
    TelegramSettings tg;
    state_get_telegram(&tg);
    if (r.off_ts <= 0 || r.on_ts <= 0 || !tg.chat_id[0]) {
        return;   // без точного часу після перезапуску сказати буде нічого
    }
    if (s_unsent_n == kUnsentMax) {
        memmove(s_unsent, s_unsent + 1, (kUnsentMax - 1) * sizeof(s_unsent[0]));
        s_unsent_n--;
    }
    s_unsent[s_unsent_n++] = r;
    storage_save_unsent(s_unsent, s_unsent_n);
}

static void post_unsent()
{
    for (size_t i = 0; i < s_unsent_n; i++) {
        telegram_post(make_event(TgEventType::PowerOn, s_unsent[i].on_ts, -1, s_unsent[i].off_ts, -1, true));
    }
}

bool power_monitor_resend_unsent()
{
    s_resend = s_unsent_n > 0;
    return s_resend;
}

// Зміна стану: сповістимо, якщо протримається cfg::kConfirmMs
static void hold_event(const TgEvent &ev, const PowerState &before)
{
    s_before = before;
    s_hold = ev;
    s_hold_frozen = telegram_stats_frozen();
    s_hold_until = esp_timer_get_time() + static_cast<int64_t>(cfg::kConfirmMs) * 1000;
}

// Стан повернувся раніше — це блимання: лишаємо все, як було
static void cancel_hold()
{
    s_hold_until = 0;
    s_pend_off_ts = s_before_pend_off;
    s_pend_on_mono = s_before_pend_on;
    s_need_ts_fix = true;   // мітки могли уточнитися, поки чекали
    state_set_power(s_before);
    storage_save_stats(s_before.stats);
    ESP_LOGI(TAG, "Блимання до %u с — не рахуємо", (unsigned)(cfg::kConfirmMs / 1000));
}

// Зафіксувати відключення в стані та NVS (без повідомлення)
static void record_outage(PowerState &st, int64_t ts, int64_t mono)
{
    st.power_on = false;
    st.since_ts = ts;
    st.since_mono_us = mono;
    st.off_mono_us = mono;
    st.stats.off_ts = ts;
    st.stats.outage_flag = 2;   // 1 стане, коли сповіщення розішлють
    if (telegram_stats_frozen()) {
        ESP_LOGI(TAG, "Пауза — відключення не рахуємо в статистиці");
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
    const PowerState before = st;
    s_before_pend_off = s_pend_off_ts;
    s_before_pend_on = s_pend_on_mono;
    int64_t mono = esp_timer_get_time();
    int64_t ts = now_ts_or_zero();
    record_outage(st, ts, mono);
    state_set_power(st);

    hold_event(make_event(TgEventType::PowerOff, ts, mono, before.on_ts, before.on_mono_us, false), before);
    ESP_LOGW(TAG, "СВІТЛО ВИМКНУЛИ (відключення №%u)", (unsigned)st.stats.outage_cnt);
    storage_save_stats(st.stats);
}

static void handle_power_on()
{
    PowerState st;
    state_get_power(&st);
    const PowerState before = st;
    s_before_pend_off = s_pend_off_ts;
    s_before_pend_on = s_pend_on_mono;
    int64_t mono = esp_timer_get_time();
    int64_t ts = now_ts_or_zero();

    // Тривалість: за Unix-часом або esp_timer. На паузі не оновлюємо
    int64_t off = time_resolve(st.stats.off_ts, st.off_mono_us);
    uint32_t keep_last = st.stats.last_out_s;
    bool paused = telegram_stats_frozen();
    if (ts > 0 && off > 0) {
        st.stats.last_out_s = span_s(off, ts);
    } else if (st.off_mono_us >= 0) {
        st.stats.last_out_s = static_cast<uint32_t>((mono - st.off_mono_us) / 1000000);
    } else if (st.off_lost) {
        st.stats.last_out_s = 0;   // тривалість невідома назавжди — не вигадуємо
    } else if (!paused) {
        s_pend_off_ts = st.stats.off_ts;
        s_pend_on_mono = mono;
        s_need_ts_fix = true;
    }
    if (paused) {
        st.stats.last_out_s = keep_last;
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
    st.stats.on_ts = ts;
    st.stats.outage_flag = 0;
    if (ts == 0) {
        s_need_ts_fix = true;
    }
    state_set_power(st);

    hold_event(make_event(TgEventType::PowerOn, ts, mono, off, off_mono, true, was_lost ? &lost : nullptr), before);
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
    if (st.stats.on_ts == 0 && st.on_mono_us >= 0) {
        st.stats.on_ts = time_resolve(0, st.on_mono_us);
    }
    if (s_pend_off_ts > 0) {
        st.stats.last_out_s = span_s(s_pend_off_ts, time_resolve(0, s_pend_on_mono));
        s_pend_off_ts = 0;
    }
    state_set_power(st);
    s_need_ts_fix = false;
    storage_save_stats(st.stats);
    ESP_LOGI(TAG, "Мітки часу уточнено після синхронізації");
}

static void handle_clear()
{
    if (s_hold_until || !s_clear_req.exchange(false)) {
        return;   // зміна ще підтверджується — очистимо за кілька секунд
    }
    PowerState st;
    state_get_power(&st);
    // Поточне відключення (якщо триває) не забуваємо: воно лишається зі справжнім початком
    st.stats.outage_cnt = st.power_on ? 0 : 1;
    st.stats.last_out_s = 0;
    s_pend_off_ts = 0;
    if (st.power_on) {
        st.stats.off_ts = 0;
        st.stats.outage_flag = 0;
    }
    state_set_power(st);
    storage_save_stats(st.stats);
    // Журнал — заново з поточного стану
    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    s_log.n = 0;
    xSemaphoreGive(s_log_mtx);
    s_log_pend_n = 0;
    s_boot_wait = false;
    if (st.power_on) {
        log_push(LogState::On, now_ts_or_zero(), esp_timer_get_time());
    } else {
        log_push(LogState::Off, st.stats.off_ts, st.off_lost ? st.boot_mono_us : st.off_mono_us);
    }
    log_flush();
    ESP_LOGI(TAG, "Статистику очищено");
}

void power_monitor_request_clear()
{
    s_clear_req = true;
}

void power_monitor_off_told(int64_t off_mono_us)
{
    s_told_mono = off_mono_us;
}

void power_monitor_on_told(int64_t on_ts)
{
    s_told_on = on_ts;
}

// Telegram розіслав сповіщення про світло — запам'ятовуємо, щоб не повторити після перезапуску
static void handle_told()
{
    const int64_t on = s_told_on.exchange(0);
    if (on > 0 && s_unsent_n > 0) {
        size_t n = 0;
        for (size_t i = 0; i < s_unsent_n; i++) {
            if (s_unsent[i].on_ts > on) {
                s_unsent[n++] = s_unsent[i];
            }
        }
        if (n != s_unsent_n) {
            s_unsent_n = n;
            storage_save_unsent(s_unsent, n);
        }
    }
    const int64_t told = s_told_mono.exchange(-2);
    if (told == -2) {
        return;
    }
    PowerState st;
    state_get_power(&st);
    if (!st.power_on && st.stats.outage_flag == 2 && st.off_mono_us == told) {
        st.stats.outage_flag = 1;
        state_set_power(st);
        storage_save_stats(st.stats);
    }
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
                if (s_hold_until) {
                    cancel_hold();
                } else if (on) {
                    handle_power_on();
                } else {
                    handle_power_off();
                }
            }
        }

        if (s_hold_until && esp_timer_get_time() >= s_hold_until) {
            s_hold_until = 0;
            const bool on = s_hold.type == TgEventType::PowerOn;
            if (on) {
                remember_unsent(s_hold);
            }
            log_push(s_hold_frozen ? LogState::NoData : on ? LogState::On : LogState::Off, s_hold.ts, s_hold.mono_us);
            telegram_post(s_hold);
        }
        fix_timestamps();
        log_poll();
        handle_clear();
        handle_told();
        if (s_resend.exchange(false)) {
            post_unsent();
        }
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

    const esp_reset_reason_t why = esp_reset_reason();
    const bool was_unpowered = why == ESP_RST_POWERON || why == ESP_RST_BROWNOUT;

    s_log_mtx = xSemaphoreCreateMutex();
    configASSERT(s_log_mtx);
    s_log.n = storage_load_log(s_log.rec, kLogMax);
    s_was_frozen = telegram_stats_frozen();
    s_boot.on = s_stable_on;
    s_boot.frozen = s_was_frozen;
    s_boot.flag = stats.outage_flag;
    s_boot.off_ts = stats.off_ts;
    s_boot.on_ts = stats.on_ts;
    storage_load_alive(&s_boot.alive_ts);
    s_boot_mono = mono;
    s_boot_wait = true;

    // Відключення, про які не встигли повідомити до перезапуску
    s_unsent_n = storage_load_unsent(s_unsent);
    if (!stats.outage_flag && stats.off_ts > 0 && stats.on_ts > stats.off_ts && s_log.n &&
        plog_state(s_log.rec[s_log.n - 1]) == LogState::Off && stats.on_ts > plog_ts(s_log.rec[s_log.n - 1]) &&
        !s_was_frozen && (s_unsent_n == 0 || s_unsent[s_unsent_n - 1].on_ts < stats.on_ts - 5)) {
        // Плата перезапустилася, поки поява світла підтверджувалася: про неї ще не сповіщали
        TgEvent ev = {};
        ev.off_ts = stats.off_ts;
        ev.ts = stats.on_ts;
        ev.mono_us = ev.off_mono_us = -1;
        remember_unsent(ev);
    }
    post_unsent();

    if (stats.outage_flag && s_stable_on) {
        // Світло дали, поки плата не працювала (сів акумулятор або саме перезапускалася)
        ESP_LOGW(TAG, "Світло з'явилося, поки плата не працювала");
        st.power_on = true;
        st.on_ts = ts;
        st.on_mono_us = mono;
        if (telegram_stats_frozen()) {
            // пауза: «Останнє відключення» не змінюємо
        } else if (stats.off_ts <= 0) {
            st.stats.last_out_s = 0;   // початок не зберігся — тривалість невідома
        } else if (ts > 0) {
            st.stats.last_out_s = span_s(stats.off_ts, ts);
        } else {
            s_pend_off_ts = stats.off_ts;
            s_pend_on_mono = mono;
            s_need_ts_fix = true;
        }
        st.stats.on_ts = ts;
        st.stats.outage_flag = 0;
        state_set_power(st);
        storage_save_stats(st.stats);
        TgEvent ev = make_event(TgEventType::BatteryDead, ts, mono, stats.off_ts, -1, true);
        ev.was_unpowered = was_unpowered;
        remember_unsent(ev);
        telegram_post(ev);
    } else if (s_stable_on) {
        st.power_on = true;
        if (why != ESP_RST_POWERON && stats.on_ts > 0) {
            // Плата лише перезапустилася, світло не зникало — рахуємо від збереженого часу
            st.since_ts = st.on_ts = stats.on_ts;
            st.since_mono_us = -1;
        } else {   // перший запуск або плату знеструмлювали: світло є відтоді, як вона ввімкнулася
            st.on_ts = st.stats.on_ts = ts;
            st.on_mono_us = mono;
            storage_save_stats(st.stats);
        }
        state_set_power(st);
        TgEvent ev = make_event(TgEventType::Startup, ts, mono, st.since_ts, st.since_mono_us, true);
        telegram_post(ev);
    } else {
        st.power_on = false;
        if (!stats.outage_flag) {
            record_outage(st, ts, mono);
            storage_save_stats(st.stats);
        } else {
            // Перезапуск під час відключення: відлік від збереженого off_ts
            st.since_ts = stats.off_ts;
            st.since_mono_us = -1;
            st.off_lost = stats.off_ts == 0;   // початок не встигли зберегти — втрачено
        }
        state_set_power(st);
        if (stats.outage_flag == 2 || (!stats.outage_flag && why != ESP_RST_POWERON)) {
            // Плата перезапустилася в мить вимкнення або не встигла про нього повідомити — сповіщаємо, як звичайно
            telegram_post(make_event(TgEventType::PowerOff, st.stats.off_ts, st.off_mono_us, stats.on_ts, -1, false));
        } else {
            telegram_post(make_event(TgEventType::Startup, ts, mono, st.stats.off_ts, st.off_mono_us, false));
        }
    }

    s_boot.since_ts = st.since_ts;
    xTaskCreate(power_task, "power", cfg::kPowerTaskStack, nullptr, cfg::kPowerTaskPrio, nullptr);
}

void power_fmt_since(const PowerState &st, char *buf, size_t size)
{
    if (!st.power_on && st.off_lost) {
        int64_t boot = time_resolve(st.boot_ts, st.boot_mono_us);
        if (boot > 0) {
            char t[24];
            fmt_datetime(boot, t, sizeof(t));
            snprintf(buf, size, "невідомо, о %s уже не було", t);
        } else {
            snprintf(buf, size, "невідомо");
        }
        return;
    }
    fmt_datetime(time_resolve(st.since_ts, st.since_mono_us), buf, size);
}

int64_t power_state_age_s(const PowerState &st)
{
    const int64_t since = st.power_on ? time_resolve(st.since_ts, st.since_mono_us)
                                      : time_resolve(st.stats.off_ts, st.off_mono_us);
    if (since > 0 && time_is_synced()) {
        return span_s(since, static_cast<int64_t>(time(nullptr)));
    }
    const int64_t mono = st.power_on ? st.since_mono_us : st.off_mono_us;
    return mono >= 0 ? (esp_timer_get_time() - mono) / 1000000 : -1;
}

bool power_fmt_state_duration(const PowerState &st, char *buf, size_t size)
{
    const int64_t age = power_state_age_s(st);
    if (age >= 0) {
        fmt_duration(age, buf, size);
    } else if (!st.power_on && st.off_lost) {
        char d[48];
        fmt_duration((esp_timer_get_time() - st.boot_mono_us) / 1000000, d, sizeof(d));
        snprintf(buf, size, "щонайменше %s", d);
    } else {
        snprintf(buf, size, "час уточнюється");
    }
    return age >= 0;
}
