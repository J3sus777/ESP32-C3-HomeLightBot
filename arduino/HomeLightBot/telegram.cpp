#include "telegram.h"

#include <atomic>
#include <cinttypes>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <ctime>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "hlb_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "app_state.h"
#include "auth.h"
#include "ota.h"
#include "storage.h"
#include "config.h"
#include "dtek_channel.h"
#include "net_info.h"
#include "power_monitor.h"
#include "ping.h"
#include "schedule.h"
#include "time_sync.h"

static const char *TAG = "telegram";

static QueueHandle_t s_queue;
static TaskHandle_t s_task;
static esp_http_client_handle_t s_client;

// Статичні буфери — без великих об'єктів на стеку і без динамічних рядків у циклі
static char s_rx[cfg::kTgRxBufSize];
static size_t s_rx_len;
static bool s_rx_trunc;
static char s_tx[cfg::kTgTxBufSize];
static char s_msg[cfg::kTgMsgSize];
static char s_url[192];

static TelegramSettings s_tg;          // копія налаштувань для задачі
static int64_t s_last_update_id = 0;
static bool s_offset_synced = false;
static std::atomic<bool> s_settings_changed{true};
static std::atomic<bool> s_test_req{false};
static std::atomic<int> s_test_result{static_cast<int>(TgTestResult::None)};

// Пауза: сповіщення не надсилаються, команди працюють
static constexpr int64_t kPauseForever = INT64_MAX;
static std::atomic<int64_t> s_pause_until{0};
static std::atomic<bool> s_resume_req{false};
static uint8_t s_missed_done = 0;      // хто вже отримав повідомлення після паузи: 1 — власник, 2 — група
static bool s_missed_power = false;    // на паузі світло вмикали або вимикали (лише задача telegram)
static bool s_missed_ota = false;      // те саме, але паузу ставило оновлення: про кожне відключення ще розкажемо
static std::atomic<bool> s_pause_ota{false};   // паузу поставило оновлення прошивки, а не власник
static void set_pause(int64_t until);

static TgEvent s_cur;
static bool s_has_cur = false;
static std::atomic<int64_t> s_last_on_mono{-1};   // esp_timer останньої появи світла, поставленої в чергу

static int64_t mono_ms() { return esp_timer_get_time() / 1000; }

static bool low_heap() { return heap_caps_get_free_size(MALLOC_CAP_8BIT) < cfg::kLowHeapBytes; }

// ---------------------------------------------------------------------------
// HTTP
// ---------------------------------------------------------------------------
static esp_err_t http_event(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(evt->header_key, "Date")) {
        time_set_from_http_date(evt->header_value);   // спрацює, лише якщо NTP недоступний
    }
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
        size_t room = sizeof(s_rx) - 1 - s_rx_len;
        size_t n = static_cast<size_t>(evt->data_len);
        if (n > room) {
            n = room;
            s_rx_trunc = true;
        }
        memcpy(s_rx + s_rx_len, evt->data, n);
        s_rx_len += n;
        s_rx[s_rx_len] = '\0';
    }
    return ESP_OK;
}

static void close_client()
{
    if (s_client) {
        esp_http_client_cleanup(s_client);
        s_client = nullptr;
    }
}

void telegram_close_idle()
{
    if (s_client) {
        esp_http_client_close(s_client);   // наступний запит під'єднається знову
    }
}

static bool ensure_client()
{
    if (s_client) {
        return true;
    }
    esp_http_client_config_t c = {};
    c.url = cfg::kTgHost;
    c.timeout_ms = cfg::kTgHttpTimeoutMs;
    c.crt_bundle_attach = esp_crt_bundle_attach;   // перевірка сертифіката api.telegram.org
    c.event_handler = http_event;
    c.buffer_size = 1024;
    c.buffer_size_tx = 1024;
    c.disable_auto_redirect = true;
    s_client = esp_http_client_init(&c);
    if (!s_client) {
        ESP_LOGE(TAG, "esp_http_client_init не вдалося (мало пам'яті?)");
        return false;
    }
    return true;
}

// Повертає HTTP-статус або -1 при мережевій помилці. Відповідь — у s_rx.
static int http_call(const char *method_and_query, const char *json_body)
{
    snprintf(s_url, sizeof(s_url), "%s/bot%s/%s", cfg::kTgHost, s_tg.token, method_and_query);
    int status = -1;
    // Друга спроба — лише якщо збій на повторно використаному з'єднанні (keep-alive закрито)
    for (int attempt = 0; attempt < 2; attempt++) {
        // М'ютекс — на весь запит: поза ним інша задача може закрити з'єднання (telegram_close_idle)
        xSemaphoreTake(g_tls_mutex, portMAX_DELAY);   // графік може саме завантажуватися
        bool reused = s_client != nullptr;
        if (!ensure_client()) {
            xSemaphoreGive(g_tls_mutex);
            break;
        }
        esp_http_client_set_url(s_client, s_url);
        if (json_body) {
            esp_http_client_set_method(s_client, HTTP_METHOD_POST);
            esp_http_client_set_header(s_client, "Content-Type", "application/json");
            esp_http_client_set_post_field(s_client, json_body, static_cast<int>(strlen(json_body)));
        } else {
            esp_http_client_set_method(s_client, HTTP_METHOD_GET);
            esp_http_client_delete_header(s_client, "Content-Type");
            esp_http_client_set_post_field(s_client, nullptr, 0);
        }
        s_rx_len = 0;
        s_rx_trunc = false;
        s_rx[0] = '\0';

        esp_err_t err = esp_http_client_perform(s_client);
        if (err == ESP_OK) {
            status = esp_http_client_get_status_code(s_client);
            if (low_heap()) {
                // Мало пам'яті — не тримаємо TLS-з'єднання між запитами
                esp_http_client_close(s_client);
            }
            xSemaphoreGive(g_tls_mutex);
            break;
        }
        ESP_LOGW(TAG, "Запит не вдався: %s", esp_err_to_name(err));
        close_client();
        xSemaphoreGive(g_tls_mutex);
        if (!reused || !g_have_ip) {
            break;
        }
    }
    log_heap("telegram");
    return status;
}

// Telegram відхиляє весь текст з обрізаним символом UTF-8 (HTTP 400) — прибираємо такі байти
static void utf8_fix(char *s)
{
    char *o = s;
    for (const char *p = s; *p;) {
        const uint8_t c = static_cast<uint8_t>(*p);
        const int n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        int k = 1;
        while (k < n && (static_cast<uint8_t>(p[k]) & 0xC0) == 0x80) {
            k++;
        }
        if (k < n || n == 0) {   // символ обрізано або зайвий байт
            p += k;
            continue;
        }
        memmove(o, p, static_cast<size_t>(n));
        o += n;
        p += n;
    }
    *o = '\0';
}

// Повертає HTTP-статус sendMessage (200 — успіх) або -1 при мережевій помилці.
// markup — кнопки (звільняється тут); reply_to — id повідомлення для відповіді; silent — без звуку
static int send_text(const char *chat_id, const char *text, cJSON *markup = nullptr, int64_t reply_to = 0,
                     bool silent = false)
{
    if (text == s_msg) {
        utf8_fix(s_msg);
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        cJSON_Delete(markup);
        return -1;
    }
    cJSON_AddStringToObject(root, "chat_id", chat_id);
    cJSON_AddStringToObject(root, "text", text);
    cJSON_AddStringToObject(root, "parse_mode", "HTML");
    cJSON_AddTrueToObject(root, "disable_web_page_preview");
    if (silent) {
        cJSON_AddTrueToObject(root, "disable_notification");
    }
    if (markup) {
        cJSON_AddItemToObject(root, "reply_markup", markup);
    }
    if (reply_to > 0) {
        cJSON *rp = cJSON_AddObjectToObject(root, "reply_parameters");
        if (rp) {
            cJSON_AddNumberToObject(rp, "message_id", static_cast<double>(reply_to));
            cJSON_AddTrueToObject(rp, "allow_sending_without_reply");
        }
    }
    bool ok = cJSON_PrintPreallocated(root, s_tx, sizeof(s_tx), false);
    cJSON_Delete(root);
    if (!ok) {
        ESP_LOGE(TAG, "Повідомлення завелике для буфера");
        return 400;
    }
    int status = http_call("sendMessage", s_tx);
    if (status != 200) {
        ESP_LOGW(TAG, "sendMessage -> HTTP %d", status);
        if (status >= 400 && s_rx_len > 0) {
            ESP_LOGW(TAG, "Відповідь: %.200s", s_rx);
        }
    }
    return status;
}

static void html_escape(const char *in, char *out, size_t size);

// 400/403 — помилка адресата: повтор не допоможе
static bool permanent_failure(int status) { return status == 400 || status == 403; }

// ---------------------------------------------------------------------------
// Тексти повідомлень
// ---------------------------------------------------------------------------
static void append(char *buf, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void append(char *buf, size_t size, const char *fmt, ...)
{
    size_t n = strlen(buf);
    if (n >= size) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + n, size - n, fmt, ap);
    va_end(ap);
}

// Стан світла скрізь називаємо однаково
static constexpr const char *kLightOn = "Світло присутнє";
static constexpr const char *kLightOff = "Світло відсутнє";

// "13:01" — сьогодні; "23:40 учора"; "13:01 27.12"; "" — час невідомий
static void clock_text(int64_t ts, char *buf, size_t size)
{
    sched_clock_text(ts, static_cast<int64_t>(time(nullptr)), buf, size);
}

// «🔴 13:01 — Світло відсутнє»; часу не знаємо — «🔴 Світло відсутнє»
static void append_title(int64_t ts, const char *mark, const char *what, const char *tail)
{
    char at[32];
    clock_text(ts, at, sizeof(at));
    append(s_msg, sizeof(s_msg), "%s <b>%s%s%s%s</b>", mark, at, at[0] ? " — " : "", what, tail);
}

// «💡 Світло було 5 год 20 хв (з 07:41)» / «💡 Світла не було 9 год 24 хв (з 13:01)»; невідомо — рядка немає
static void append_was(const char *what, int64_t from_ts, int64_t from_mono, int64_t to_ts, int64_t to_mono)
{
    const int64_t from = time_resolve(from_ts, from_mono);
    const int64_t to = time_resolve(to_ts, to_mono);
    int64_t sec = -1;
    if (from > 0 && to > 0) {
        sec = to < from ? -1 : clock_span_s(from, to);
    } else if (from_mono >= 0 && to_mono >= 0) {
        sec = (to_mono - from_mono) / 1000000;
    }
    if (sec < 0) {
        return;
    }
    if (sec < 60 && !strcmp(what, "Світла не було")) {
        append(s_msg, sizeof(s_msg), "\n💡 Зникало менш ніж на хвилину");
        return;
    }
    char d[48];
    char at[32];
    fmt_duration(sec, d, sizeof(d));
    clock_text(from, at, sizeof(at));
    append(s_msg, sizeof(s_msg), "\n💡 %s %s", what, d);
    if (at[0]) {
        append(s_msg, sizeof(s_msg), " (з %s)", at);
    }
}

// Рядок ⏳ на цю мить
static void append_hint(bool power_on, int64_t off_ts)
{
    char h[160];
    if (schedule_hint(power_on, off_ts, h, sizeof(h))) {
        append(s_msg, sizeof(s_msg), "\n%s", h);
    }
}

// «🗓 Вимкнули за графіком» — за часом вимкнення; поза графіком і під час екстрених відключень рядка немає
static void append_off_verdict(int64_t off_ts)
{
    if (schedule_emergency()) {
        return;
    }
    const SchedKind k = schedule_classify(off_ts).kind;
    if (k == SchedKind::Planned || k == SchedKind::Possible) {
        append(s_msg, sizeof(s_msg), "\n🗓 %s", k == SchedKind::Planned ? "Вимкнули за графіком" : "За графіком могли вимкнути");
    }
}

// «🗓 Дали на 25 хв пізніше, ніж за графіком» — лише якщо різниця помітна
static void append_restore_verdict(int64_t off_ts, int64_t on_ts)
{
    if (schedule_emergency()) {
        return;
    }
    const RestoreVerdict v = schedule_classify_restore(off_ts, on_ts);
    char d[48];
    fmt_duration(v.diff_s / 60 * 60, d, sizeof(d));   // 22:25:40 за годинником — це 25 хв, а не 26
    if (v.kind == RestoreKind::OnTime) {
        append(s_msg, sizeof(s_msg), "\n🗓 Увімкнули за графіком");
    } else if (v.kind == RestoreKind::Late) {
        append(s_msg, sizeof(s_msg), "\n🗓 Дали на %s пізніше, ніж за графіком", d);
    }   // раніше графіка — скаже рядок ⏳: «За графіком 13:00–22:00 без світла, тож можуть вимкнути»
}

static bool older_than(int64_t ts, int64_t sec)
{
    return ts > 0 && time_is_synced() && static_cast<int64_t>(time(nullptr)) - ts > sec;
}

// Чому сповіщення про світло не пішло протягом хвилини (cfg::kTgLateSec)
enum class Why : uint8_t { None, Wifi, Inet, Unknown };
static int64_t s_no_ip_us = -1;         // коли востаннє не було Wi-Fi (esp_timer)
static Why s_skipped_why = Why::None;   // чому не пішло «світло відсутнє», замість якого пишемо «світло присутнє»

static Why late_why(const TgEvent &ev)
{
    if (ev.mono_us < 0) {   // подія до перезапуску: чи був тоді Wi-Fi, уже не знаємо
        return older_than(ev.ts, cfg::kTgLateSec) ? Why::Unknown : Why::None;
    }
    if (esp_timer_get_time() - ev.mono_us < cfg::kTgLateSec * 1000000) {
        return Why::None;
    }
    return s_no_ip_us > ev.mono_us ? Why::Wifi : Why::Inet;
}

static void append_why(Why why)
{
    if (why != Why::None) {
        append(s_msg, sizeof(s_msg), "\n📵 %s",
               why == Why::Wifi ? "Мережа WiFi була відсутня" : why == Why::Inet ? "Інтернет був відсутній"
                                                                                 : "Зв'язку не було");
    }
}

// Після цієї зміни світло більше не змінювалося — прогноз за графіком ще доречний
static bool still_so(const TgEvent &ev)
{
    PowerState st;
    state_get_power(&st);
    return st.power_on == (ev.type != TgEventType::PowerOff) &&
           llabs(time_resolve(st.since_ts, st.since_mono_us) - time_resolve(ev.ts, ev.mono_us)) < 5;
}

static int64_t today_midnight()
{
    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return static_cast<int64_t>(mktime(&tm));
}

// «Без світла: 02:30–12:00, 13:00–22:00 / Разом 18 год 30 хв.»; none — рядок, якщо відключень немає
static void append_day(const char *label, const char *none, int day_offset)
{
    char day[256];
    int off_min = 0;
    if (!schedule_day_text(day_offset, day, sizeof(day), &off_min)) {
        append(s_msg, sizeof(s_msg), day_offset ? "\nНа завтра графіка ще немає." : "\nНа сьогодні графіка немає.");
    } else if (off_min == 0) {
        append(s_msg, sizeof(s_msg), "\n%s", none);
    } else {
        char d[48];
        fmt_duration(off_min * 60, d, sizeof(d));
        append(s_msg, sizeof(s_msg), "\n%s: %s\nРазом %s.", label, day, d);
    }
}

// Графік, який змінили: нові й змінені проміжки — жирним, прибрані — окремим рядком
static void append_changed_day(int day_offset)
{
    static char day[640];       // лише задача Telegram
    char gone[256];
    int off_min = 0;
    if (!schedule_day_text(day_offset, day, sizeof(day), &off_min, gone, sizeof(gone))) {
        append(s_msg, sizeof(s_msg), day_offset ? "\nНа завтра графіка ще немає." : "\nНа сьогодні графіка немає.");
        return;
    }
    if (off_min == 0) {
        append(s_msg, sizeof(s_msg), "\nТепер відключень немає.");
    } else {
        char d[48];
        fmt_duration(off_min * 60, d, sizeof(d));
        append(s_msg, sizeof(s_msg), "\n%s\nРазом %s.", day, d);
    }
    if (gone[0]) {
        append(s_msg, sizeof(s_msg), "\nПрибрали %s", gone);
    }
}

static void append_state(const PowerState &st, bool hint);

static void build_event_text(const TgEvent &ev)
{
    char t1[32];
    char t2[96];
    s_msg[0] = '\0';
    int64_t ts = time_resolve(ev.ts, ev.mono_us);

    switch (ev.type) {
    case TgEventType::PowerOff:
        append_title(ts, "🔴", kLightOff, "");
        append_was("Світло було", ev.off_ts, ev.off_mono_us, ev.ts, ev.mono_us);
        append_why(late_why(ev));
        if (still_so(ev)) {
            append_off_verdict(ts);
            append_hint(false, ts);
        }
        break;

    case TgEventType::PowerOn:
        append_title(ts, "🟢", kLightOn, "!");
        if (ev.lost_boot_mono_us >= 0) {
            fmt_duration((ev.mono_us - ev.lost_boot_mono_us) / 1000000, t2, sizeof(t2));
            append(s_msg, sizeof(s_msg), "\n💡 Не було щонайменше %s, коли вимкнули — невідомо", t2);
        } else {
            append_was("Світла не було", ev.off_ts, ev.off_mono_us, ev.ts, ev.mono_us);
        }
        append_why(late_why(ev) != Why::None ? late_why(ev) : s_skipped_why);
        if (still_so(ev)) {
            append_restore_verdict(time_resolve(ev.off_ts, ev.off_mono_us), ts);
            append_hint(true, 0);
        }
        break;

    case TgEventType::BatteryDead:
        append_title(ts, "🟢", kLightOn, "!");
        append_was("Світла не було", ev.off_ts, -1, ev.ts, ev.mono_us);
        if (ev.off_ts <= 0) {
            append(s_msg, sizeof(s_msg), "\n💡 Скільки не було — невідомо");
        }
        if (ev.was_unpowered) {
            append(s_msg, sizeof(s_msg), "\n🔋 Акумулятор розрядився");
        } else {
            append_why(late_why(ev));
        }
        if (still_so(ev)) {
            append_restore_verdict(ev.off_ts, ts);
            append_hint(true, 0);
        }
        break;

    case TgEventType::Reminder: {
        // Хвилини рахуємо в момент надсилання — повідомлення могло трохи почекати в черзі
        int64_t left = ev.sched_start - static_cast<int64_t>(time(nullptr));
        fmt_duration(left > 60 ? left : 60, t2, sizeof(t2));
        char h[160];
        sched_window_text(ev.sched_start, ev.sched_end, ev.sched_possible, h, sizeof(h));
        append(s_msg, sizeof(s_msg), "⏰ <b>За %s %s світло</b>\n%s", t2,
               ev.sched_possible ? "можуть вимкнути" : "вимкнуть", h);
        break;
    }

    case TgEventType::SchedDaily: {
        append(s_msg, sizeof(s_msg), "📅 <b>Графік на сьогодні</b>, черга %s", ev.sched_group);
        append_day("Без світла", "Відключень немає.", 0);
        char tmp[256];
        if (schedule_day_text(1, tmp, sizeof(tmp))) {   // на завтра — лише якщо вже опублікували
            append_day("Завтра без світла", "Завтра відключень немає.", 1);
        }
        break;
    }

    case TgEventType::SchedUpdate: {
        if (ev.sched_flags & kSchedChangeToday) {
            append(s_msg, sizeof(s_msg), "🔄 <b>Графік на сьогодні змінили</b>, черга %s", ev.sched_group);
            append_changed_day(0);
        }
        if (ev.sched_flags & (kSchedChangeTomorrow | kSchedNewTomorrow)) {
            append(s_msg, sizeof(s_msg), "%s📅 <b>%s</b>, черга %s", s_msg[0] ? "\n\n" : "",
                   (ev.sched_flags & kSchedNewTomorrow) ? "Графік на завтра" : "Графік на завтра змінили", ev.sched_group);
            if (ev.sched_flags & kSchedNewTomorrow) {
                append_day("Без світла", "Відключень немає.", 1);
            } else {
                append_changed_day(1);
            }
        }
        break;
    }

    case TgEventType::DstChange:
        fmt_hhmm(static_cast<int64_t>(time(nullptr)), t1, sizeof(t1));
        append(s_msg, sizeof(s_msg), "🕐 <b>Перейшли на %s час</b>\nГодинник переведено на годину %s, зараз %s.",
               ev.dst_summer ? "літній" : "зимовий", ev.dst_summer ? "вперед" : "назад", t1);
        break;

    case TgEventType::NtpLost:
        fmt_duration(ev.ntp_elapsed_s, t2, sizeof(t2));
        append(s_msg, sizeof(s_msg),
               "⚠️ <b>Годинник плати давно не звірявся</b>\nУже %s немає зв'язку з сервером часу, тож час у "
               "повідомленнях може трохи збиватися. Перевірте, чи роутер не блокує NTP (UDP 123).", t2);
        break;

    case TgEventType::EmergOn:
    case TgEventType::EmergOff: {
        const char *kind = (ev.sched_flags & kSchedEmergAvar) ? "аварійні" : "екстрені";
        if (ev.type == TgEventType::EmergOff) {
            if (ev.sched_flags & kSchedEmergExpired) {
                append(s_msg, sizeof(s_msg),
                       "ℹ️ <b>ДТЕК давно не згадує про %s відключення</b>\nПро скасування теж не писали, але далі "
                       "орієнтуюся на графік.", kind);
            } else {
                append(s_msg, sizeof(s_msg), "✅ <b>%s відключення скасували</b>\nЗнову діє графік.",
                       (ev.sched_flags & kSchedEmergAvar) ? "Аварійні" : "Екстрені");
            }
            break;
        }
        append(s_msg, sizeof(s_msg),
               (ev.sched_flags & kSchedEmergOngoing) ? "⚡ <b>У вашому районі досі діють %s відключення</b>"
                                                     : "⚡ <b>ДТЕК оголосив %s відключення</b>",
               kind);
        append(s_msg, sizeof(s_msg), "\nГрафік зараз не діє: світло можуть вимкнути й увімкнути будь-коли.");
        char tmp[8];
        const uint32_t post = ev.sched_possible ? 0 : schedule_emerg_text(ev.sched_flags & (kSchedEmergAvar | kSchedEmergExtra), tmp, sizeof(tmp));
        if (post) {
            append(s_msg, sizeof(s_msg), "\n%s%lu", cfg::kDtekPostUrl, (unsigned long)post);
        }
        break;
    }

    case TgEventType::OtaScheduled:
    case TgEventType::OtaCancel:
    case TgEventType::OtaStart:
    case TgEventType::OtaDone: {
        char from[kOtaVerLen];
        char to[kOtaVerLen];
        ota_versions(from, to, sizeof(from));
        // Відбиток збірки «2.0.2 (a1b2c3d4)» потрібен, лише якщо номер версії той самий
        if (strncmp(from, to, strcspn(from, " ") + 1) != 0) {
            from[strcspn(from, " ")] = '\0';
            to[strcspn(to, " ")] = '\0';
        }
        if (ev.type == TgEventType::OtaScheduled) {
            fmt_datetime(ev.sched_start, t1, sizeof(t1));
            append(s_msg, sizeof(s_msg), "🗓 <b>Оновлюся %s</b>\n%s → %s, це займе 1–2 хв.", t1, from, to);
        } else if (ev.type == TgEventType::OtaCancel) {
            append(s_msg, sizeof(s_msg), "Оновлення скасовано.");
        } else if (ev.type == TgEventType::OtaStart) {
            append(s_msg, sizeof(s_msg), "🔄 <b>Оновлююся</b>\n%s → %s, повернуся за 1–2 хв.", from, to);
        } else if (ev.sched_flags) {
            append(s_msg, sizeof(s_msg), "✅ <b>Оновився, усе працює</b>\n%s → %s", from, to);
        } else {
            append(s_msg, sizeof(s_msg), "⚠️ <b>Оновитися не вдалося</b>\nПрацюю на старій версії %s.", to);
        }
        break;
    }

    case TgEventType::LoginFail:
        append(s_msg, sizeof(s_msg),
               "🚨 <b>Хтось підбирає пароль до налаштувань плати</b>\n%d неправильні паролі поспіль з адреси %s. "
               "Вхід закрито на %u хв.\nЯкщо це не ви — змініть пароль Wi-Fi.",
               cfg::kMaxLoginFails, ev.ip[0] ? ev.ip : "невідомо", (unsigned)(cfg::kLoginLockSec / 60));
        break;

    case TgEventType::CfLost: {
        fmt_duration(ev.ntp_elapsed_s, t2, sizeof(t2));
        PingInfo pi;
        ping_get_info(&pi);
        append(s_msg, sizeof(s_msg),
               "⚠️ <b>Cloudflare не бачить плату вже %s</b>\nСама плата працює, тож сповіщення «Плата не на "
               "зв'язку» від Cloudflare — хибне.", t2);
        if (pi.error[0]) {
            append(s_msg, sizeof(s_msg), "\nПричина: %s.", pi.error);
        }
        break;
    }

    case TgEventType::CfRestored:
        fmt_duration(ev.ntp_elapsed_s, t2, sizeof(t2));
        append(s_msg, sizeof(s_msg), "✅ <b>Cloudflare знову бачить плату</b>\nНе бачив %s.", t2);
        break;

    case TgEventType::SchedLost: {
        fmt_duration(ev.ntp_elapsed_s, t2, sizeof(t2));
        SchedInfo si;
        schedule_get_info(&si);
        append(s_msg, sizeof(s_msg),
               "⚠️ <b>Графік не оновлюється вже %s</b>\nВін міг застаріти, тож не дуже на нього покладайтеся.", t2);
        if (si.error[0]) {
            append(s_msg, sizeof(s_msg), "\nПричина: %s.", si.error);
        }
        break;
    }

    case TgEventType::LowMemory:
        append(s_msg, sizeof(s_msg),
               "⚠️ <b>Платі бракує пам'яті</b>\nВільно %u з %u КБ. Якщо повториться, відкрийте /status і перезавантажте плату.",
               (unsigned)((ev.mem_total - ev.mem_used) / 1024), (unsigned)(ev.mem_total / 1024));
        break;

    case TgEventType::Startup: {
        const esp_reset_reason_t why = esp_reset_reason();
        const bool crash = why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT || why == ESP_RST_WDT;
        append(s_msg, sizeof(s_msg), "%s\n", crash ? "⚠️ Плата зависла й перезапустилася" : "👋 Я на зв'язку");
        PowerState st;
        state_get_power(&st);
        if (power_state_age_s(st) < 60) {   // щойно ввімкнули плату — відколи є світло, ми не бачили
            append(s_msg, sizeof(s_msg), "%s %s%s", st.power_on ? "🟢" : "🔴", st.power_on ? kLightOn : kLightOff,
                   st.power_on ? "" : ", працюю від акумулятора");
        } else {
            append_state(st, false);
        }
        break;
    }
    }
}

// Службові сповіщення — лише власнику; у групу — тільки про світло і графік
static bool is_power_event(TgEventType t)
{
    return t == TgEventType::PowerOff || t == TgEventType::PowerOn || t == TgEventType::BatteryDead;
}

static bool is_public_event(TgEventType t)
{
    return is_power_event(t) || t == TgEventType::Reminder || t == TgEventType::SchedDaily ||
           t == TgEventType::SchedUpdate || t == TgEventType::EmergOn || t == TgEventType::EmergOff;
}

// Уночі все, крім самого світла, надсилаємо без звуку
static bool quiet_now()
{
    const time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    return tm.tm_hour >= cfg::kQuietFromHour || tm.tm_hour < cfg::kQuietToHour;
}

static bool pause_active()
{
    int64_t u = s_pause_until.load();
    return u != 0 && (u == kPauseForever || static_cast<int64_t>(time(nullptr)) < u);
}

// Групу перетворено на супергрупу: Telegram дає новий id — запам'ятовуємо
static bool adopt_migrated_group()
{
    const char *p = strstr(s_rx, "\"migrate_to_chat_id\":");
    const long long id = p ? strtoll(p + 21, nullptr, 10) : 0;
    if (id == 0) {
        return false;
    }
    snprintf(s_tg.group_id, sizeof(s_tg.group_id), "%lld", id);
    state_set_telegram(s_tg);
    storage_save_telegram(s_tg);
    ESP_LOGW(TAG, "Група стала супергрупою, новий Group ID %s", s_tg.group_id);
    return true;
}

// Сповіщення про вимкнення ще не пішло, а світло щойно дали: чекаємо, поки це підтвердиться (cfg::kConfirmMs)
static bool off_outdated(const TgEvent &ev)
{
    if (ev.type != TgEventType::PowerOff || ev.sent_mask || s_last_on_mono > ev.mono_us) {
        return false;
    }
    PowerState st;
    state_get_power(&st);
    return st.power_on;
}

// Надсилає подію в чат і групу; true — коли всі адресати отримали
static bool send_event(TgEvent &ev)
{
    bool ota_ev = ev.type == TgEventType::OtaScheduled || ev.type == TgEventType::OtaCancel ||
                  ev.type == TgEventType::OtaStart || ev.type == TgEventType::OtaDone;
    if (pause_active() && !ota_ev) {
        if (is_power_event(ev.type)) {
            s_skipped_why = Why::None;
            s_missed_power = true;   // скажемо, як є, щойно пауза закінчиться
            s_missed_done = 0;
            if (s_pause_ota) {
                s_missed_ota = true;
            } else if (ev.type != TgEventType::PowerOff) {   // власник просив тиші — минуле не повторюємо
                power_monitor_on_told(time_resolve(ev.ts, ev.mono_us));
            }
        }
        ESP_LOGI(TAG, "Пауза — подію %d не надсилаємо", static_cast<int>(ev.type));
        return true;
    }
    if (ev.type == TgEventType::Reminder &&
        (static_cast<int64_t>(time(nullptr)) >= ev.sched_start || schedule_emergency())) {
        ESP_LOGW(TAG, "Попередження про відключення застаріло (не встигли надіслати або графік не діє) — пропущено");
        return true;
    }
    if ((ev.type == TgEventType::SchedDaily || ev.type == TgEventType::SchedUpdate) &&
        ev.sched_start != today_midnight()) {
        ESP_LOGW(TAG, "Повідомлення про графік за минулу добу — пропущено");
        return true;
    }
    // Інтернету не було, а світло вже дали: вистачить одного повідомлення «світло присутнє, не було …»
    if (ev.type == TgEventType::PowerOff && !ev.sent_mask && s_last_on_mono > ev.mono_us) {
        ESP_LOGI(TAG, "Світло вже з'явилося — окремо про вимкнення не пишемо");
        s_skipped_why = late_why(ev);   // причину скаже повідомлення про появу світла
        return true;
    }
    build_event_text(ev);
    const bool silent = !is_power_event(ev.type) && quiet_now();
    bool to_group = s_tg.group_id[0] != '\0' && is_public_event(ev.type) && !ev.owner_only;

    if (!(ev.sent_mask & 1)) {
        int st = send_text(s_tg.chat_id, s_msg, nullptr, 0, silent);
        if (st == 200 || permanent_failure(st)) {
            ev.sent_mask |= 1;
            if (st != 200) {
                ESP_LOGE(TAG, "Чат %s відхилив повідомлення (HTTP %d) — перевірте chat ID і напишіть боту /start",
                         s_tg.chat_id, st);
            }
        }
    }
    if (to_group && !(ev.sent_mask & 2)) {
        int st = send_text(s_tg.group_id, s_msg, nullptr, 0, silent);
        if (st == 400 && adopt_migrated_group()) {
            st = send_text(s_tg.group_id, s_msg, nullptr, 0, silent);
        }
        if (st == 200 || permanent_failure(st)) {
            ev.sent_mask |= 2;
            if (st != 200) {
                ESP_LOGE(TAG, "Група %s відхилила повідомлення (HTTP %d) — чи додано бота в групу?",
                         s_tg.group_id, st);
            }
        }
    }
    bool done = (ev.sent_mask & 1) && (!to_group || (ev.sent_mask & 2));
    if (done) {
        ESP_LOGI(TAG, "Подію %d надіслано", static_cast<int>(ev.type));
        if (ev.type == TgEventType::PowerOff) {
            power_monitor_off_told(ev.mono_us);
        } else if (is_power_event(ev.type)) {
            power_monitor_on_told(time_resolve(ev.ts, ev.mono_us));
            s_skipped_why = Why::None;
        }
        if (ev.type == TgEventType::OtaDone && ev.sched_possible) {
            set_pause(0);   // паузу ставило оновлення — знімаємо
        }
    }
    return done;
}

// ---------------------------------------------------------------------------
// Команди
// ---------------------------------------------------------------------------
// Стан плати й керування нею (/status) — лише власник, в особистому чаті й з PIN-кодом
enum class Cmd : uint8_t { None, Question, Help, Info, Status, PowerInfo, Unknown, Cancel, Pin, Button };

static char s_bot_name[40];   // username бота (getMe) — щоб у групі не відповідати на /cmd@ІншийБот

struct Incoming {
    Cmd cmd;
    bool in_group;
    char chat_id[cfg::kChatIdMaxLen + 1];
    char name[80];
    int64_t msg_id;
    char arg[16];      // PIN-код або дані кнопки
    char cb_id[48];    // id callback_query (натискання кнопки)
};

// Що виконати після PIN-коду: дані кнопки, "" — /status
static bool s_pend = false;
static char s_pend_arg[16];
static int64_t s_pend_expires_ms = 0;
// Після правильного PIN-коду /status і кнопки працюють без нового (esp_timer)
static int64_t s_access_until_us = 0;
static uint32_t s_access_gen = 0;   // PIN-код змінили або скинули — доступ закрито

static bool access_ok()
{
    return esp_timer_get_time() < s_access_until_us && s_access_gen == auth_pin_gen() && auth_has_pin();
}

static void access_drop()
{
    s_access_until_us = 0;
    s_pend = false;
}

static void copy_str(char *dst, size_t size, const char *src)
{
    snprintf(dst, size, "%s", src ? src : "");
}

// Лише цифри (1–15 символів) — так виглядає відповідь з PIN-кодом
static bool all_digits(const char *s)
{
    size_t n = 0;
    for (; s[n]; n++) {
        if (s[n] < '0' || s[n] > '9' || n >= 15) {
            return false;
        }
    }
    return n > 0;
}

static void html_escape(const char *in, char *out, size_t size)
{
    size_t n = 0;
    for (; *in && n + 6 < size; in++) {
        const char *rep = nullptr;
        switch (*in) {
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '&': rep = "&amp;"; break;
        default: break;
        }
        if (rep) {
            size_t l = strlen(rep);
            memcpy(out + n, rep, l);
            n += l;
        } else {
            out[n++] = *in;
        }
    }
    out[n] = '\0';
}

// «Світло?», «Є світло?», «СВІТЛО Є??»; у групі — лише зі знаком питання
static bool is_light_question(const char *text, bool in_group)
{
    static const char *const kWords[] = {"світло", "є світло", "світло є", "чи є світло", "а світло є", nullptr};
    char low[64];
    if (strlen(text) >= sizeof(low)) {
        return false;
    }
    dtek_lower(text, low);
    size_t n = strlen(low);
    bool asked = false;
    while (n > 0 && strchr("?! .", low[n - 1])) {
        asked = asked || low[n - 1] == '?';
        low[--n] = '\0';
    }
    for (const char *const *w = kWords; *w; w++) {
        if (!strcmp(low, *w)) {
            return asked || !in_group;
        }
    }
    return false;
}

static Cmd parse_cmd(const char *text, bool in_group)
{
    if (is_light_question(text, in_group)) {
        return Cmd::Question;
    }
    if (!in_group && all_digits(text)) {
        return Cmd::Pin;
    }
    if (text[0] != '/') {
        return in_group ? Cmd::None : Cmd::Unknown;
    }
    // "/status@MyBot" -> "/status"; у групі команду іншому боту ігноруємо
    char cmd[24];
    size_t i = 0;
    for (; text[i] && text[i] != '@' && text[i] != ' ' && i + 1 < sizeof(cmd); i++) {
        cmd[i] = text[i];
    }
    cmd[i] = '\0';
    if (in_group && text[i] == '@' && s_bot_name[0]) {
        const char *to = text + i + 1;
        size_t n = strlen(s_bot_name);
        if (strncasecmp(to, s_bot_name, n) != 0 || (to[n] && to[n] != ' ')) {
            return Cmd::None;
        }
    }
    if (!strcmp(cmd, "/help") || !strcmp(cmd, "/start")) return Cmd::Help;
    if (!strcmp(cmd, "/info")) return Cmd::Info;
    if (!strcmp(cmd, "/status")) return Cmd::Status;
    if (!strcmp(cmd, "/powerinfo")) return Cmd::PowerInfo;
    if (!strcmp(cmd, "/cancel") && !in_group) return Cmd::Cancel;   // PIN-код питаємо лише в особистому чаті
    return in_group ? Cmd::None : Cmd::Unknown;   // у групі чужі команди не коментуємо
}

static int64_t max_update_id_by_scan()
{
    int64_t max_id = s_last_update_id;
    const char *p = s_rx;
    while ((p = strstr(p, "\"update_id\":")) != nullptr) {
        p += 12;
        int64_t id = strtoll(p, nullptr, 10);
        if (id > max_id) {
            max_id = id;
        }
    }
    return max_id;
}

// Розбір відповіді getUpdates у масив вхідних команд
static int parse_updates(Incoming *out, int max_out)
{
    int count = 0;
    cJSON *root = cJSON_ParseWithLength(s_rx, s_rx_len);
    if (!root) {
        // Відповідь не вмістилась у буфер — пропускаємо ці оновлення, щоб не зациклитись
        int64_t id = max_update_id_by_scan();
        if (id > s_last_update_id) {
            ESP_LOGW(TAG, "Відповідь getUpdates не розібрано (обрізана: %d), пропуск до %" PRId64, s_rx_trunc, id);
            s_last_update_id = id;
        }
        return 0;
    }
    long long owner = strtoll(s_tg.chat_id, nullptr, 10);
    long long group = s_tg.group_id[0] ? strtoll(s_tg.group_id, nullptr, 10) : 0;

    const cJSON *result = cJSON_GetObjectItemCaseSensitive(root, "result");
    const cJSON *upd;
    cJSON_ArrayForEach(upd, result) {
        const cJSON *uid = cJSON_GetObjectItemCaseSensitive(upd, "update_id");
        if (cJSON_IsNumber(uid) && static_cast<int64_t>(uid->valuedouble) > s_last_update_id) {
            s_last_update_id = static_cast<int64_t>(uid->valuedouble);
        }
        // Натискання кнопки (callback_query)
        const cJSON *cb = cJSON_GetObjectItemCaseSensitive(upd, "callback_query");
        const cJSON *msg = cJSON_GetObjectItemCaseSensitive(cb ? cb : upd, "message");
        const cJSON *text = cb ? cJSON_GetObjectItemCaseSensitive(cb, "data")
                               : cJSON_GetObjectItemCaseSensitive(msg, "text");
        const cJSON *chat = cJSON_GetObjectItemCaseSensitive(msg, "chat");
        const cJSON *cid = cJSON_GetObjectItemCaseSensitive(chat, "id");
        if (!cJSON_IsString(text) || !cJSON_IsNumber(cid) || count >= max_out) {
            continue;
        }
        long long chat_id = static_cast<long long>(cid->valuedouble);
        bool from_owner = chat_id == owner;
        bool from_group = group != 0 && chat_id == group;
        if (!from_owner && !from_group) {
            ESP_LOGW(TAG, "Повідомлення з невідомого чату %lld проігноровано", chat_id);
            continue;
        }
        const cJSON *from = cJSON_GetObjectItemCaseSensitive(cb ? cb : msg, "from");
        char chat_str[cfg::kChatIdMaxLen + 1];
        snprintf(chat_str, sizeof(chat_str), "%lld", chat_id);
        const char *t = text->valuestring;
        // Команда чекала, поки не було інтернету, — відповідь уже нікому не потрібна
        const cJSON *date = cJSON_GetObjectItemCaseSensitive(msg, "date");
        if (!cb && cJSON_IsNumber(date) &&
            static_cast<int64_t>(time(nullptr)) - static_cast<int64_t>(date->valuedouble) > cfg::kTgCmdMaxAgeSec) {
            continue;
        }
        const Cmd cmd = cb ? Cmd::Button : parse_cmd(t, from_group);
        if (cmd == Cmd::None) {
            continue;
        }
        Incoming &in = out[count++];
        memset(&in, 0, sizeof(in));
        in.cmd = cmd;
        in.in_group = from_group;
        copy_str(in.chat_id, sizeof(in.chat_id), chat_str);
        const cJSON *mid = cJSON_GetObjectItemCaseSensitive(msg, "message_id");
        in.msg_id = cJSON_IsNumber(mid) ? static_cast<int64_t>(mid->valuedouble) : 0;
        if (cmd == Cmd::Pin || cmd == Cmd::Button) {
            copy_str(in.arg, sizeof(in.arg), t);
        }
        const cJSON *cbid = cJSON_GetObjectItemCaseSensitive(cb, "id");
        if (cJSON_IsString(cbid)) {
            copy_str(in.cb_id, sizeof(in.cb_id), cbid->valuestring);
        }
        const cJSON *fname = cJSON_GetObjectItemCaseSensitive(from, "first_name");
        html_escape(cJSON_IsString(fname) ? fname->valuestring : "", in.name, sizeof(in.name));
        in.name[strcspn(in.name, " ")] = '\0';   // для привітання досить імені
        ESP_LOGI(TAG, "Команда %d з чату %s", static_cast<int>(cmd), in.chat_id);
    }
    cJSON_Delete(root);
    return count;
}

static void append_state_hint(const PowerState &st)
{
    // Початок відключення втрачено — вважаємо, що воно почалося не пізніше запуску плати
    const int64_t off = time_resolve(st.stats.off_ts, st.off_mono_us);
    append_hint(st.power_on, off > 0 ? off : time_resolve(st.boot_ts, st.boot_mono_us));
}

// «🕐 Час відключення: 13:30 (5 год 3 хв)», «🕐 Час увімкнення: 22:02 (40 хв тому)»
static void append_since(const PowerState &st)
{
    const int64_t off = time_resolve(st.stats.off_ts, st.off_mono_us);
    char d[64];
    char at[32];
    power_fmt_state_duration(st, d, sizeof(d));
    clock_text(st.power_on ? time_resolve(st.since_ts, st.since_mono_us) : off, at, sizeof(at));
    const int64_t age = power_state_age_s(st);
    append(s_msg, sizeof(s_msg), "\n🕐 Час %s: %s (%s%s)", st.power_on ? "увімкнення" : "відключення",
           at[0] ? at : "невідомо", at[0] && age >= 0 && age < 60 ? "щойно" : d,
           st.power_on && age >= 60 ? " тому" : "");
}

// «🔴 Світло відсутнє», ⏳ (якщо hint), «🕐 Час відключення: 13:30 (5 год 3 хв)»
static void append_state(const PowerState &st, bool hint)
{
    append(s_msg, sizeof(s_msg), "%s <b>%s</b>", st.power_on ? "🟢" : "🔴", st.power_on ? kLightOn : kLightOff);
    if (hint) {
        append_state_hint(st);
    }
    append_since(st);
}

static void build_question_reply()
{
    PowerState st;
    state_get_power(&st);
    s_msg[0] = '\0';
    append_state(st, true);
}

// Графік одного дня у /powerinfo і /status
static void append_powerinfo_day(int day_offset)
{
    char day[256];
    int off_min = 0;
    const bool tomorrow = day_offset != 0;
    if (!schedule_day_text(day_offset, day, sizeof(day), &off_min)) {
        append(s_msg, sizeof(s_msg), "\nНа %s графік відключень відсутній", tomorrow ? "завтра" : "сьогодні");
    } else if (off_min == 0) {
        append(s_msg, sizeof(s_msg), "\n%s відключень немає", tomorrow ? "Завтра" : "Сьогодні");
    } else {
        append(s_msg, sizeof(s_msg), "\nГрафік відключень%s: %s", tomorrow ? " на завтра" : "", day);
    }
}

// /powerinfo — світло, відключення за сьогодні, графік
static void build_powerinfo_reply()
{
    PowerState st;
    state_get_power(&st);
    s_msg[0] = '\0';
    append_state(st, true);
    PowerLogInfo li;
    power_log_info(&li);
    if (li.today) {
        append(s_msg, sizeof(s_msg), "\n📊 К-сть відключень за сьогодні: %u", li.today);
    } else {
        append(s_msg, sizeof(s_msg), "\n📊 Сьогодні %s", st.power_on ? "не вимикали" : "нових вимкнень не було");
    }
    if (li.last_outage_ts > 0) {
        char d[48];
        char at[32];
        fmt_duration(clock_span_s(li.last_outage_ts, static_cast<int64_t>(time(nullptr))), d, sizeof(d));
        clock_text(li.last_outage_ts, at, sizeof(at));
        append(s_msg, sizeof(s_msg), "\n⏱️ %s відключення: %s (%s тому)", st.power_on ? "Останнє" : "Попереднє", at, d);
    }
    if (telegram_stats_frozen()) {
        append(s_msg, sizeof(s_msg), "\nНа паузі відключення не рахую");
    }
    SchedInfo si;
    schedule_get_info(&si);
    if (si.group[0]) {
        append(s_msg, sizeof(s_msg), "\n\n🗓 <b>Черга %s</b>", si.group);
        append_powerinfo_day(0);
        append_powerinfo_day(1);
    } else {
        append(s_msg, sizeof(s_msg), "\n\nОберіть чергу. Відкрийте /status");
    }
}

// ---------------------------------------------------------------------------
// Кнопки

// Простий POST з JSON-тілом (deleteMessage, answerCallbackQuery): помилки не критичні
static void post_json(const char *method, cJSON *root)
{
    if (!root) {
        return;
    }
    bool ok = cJSON_PrintPreallocated(root, s_tx, sizeof(s_tx), false);
    cJSON_Delete(root);
    if (ok) {
        int st = http_call(method, s_tx);
        if (st != 200) {
            ESP_LOGW(TAG, "%s -> HTTP %d", method, st);
        }
    }
}

static void answer_callback(const char *cb_id, const char *text, bool alert)
{
    cJSON *r = cJSON_CreateObject();
    if (r) {
        cJSON_AddStringToObject(r, "callback_query_id", cb_id);
        if (text) {
            cJSON_AddStringToObject(r, "text", text);
            cJSON_AddBoolToObject(r, "show_alert", alert);
        }
    }
    post_json("answerCallbackQuery", r);
}

// Прибрати повідомлення з PIN-кодом із чату
static void delete_message(const char *chat_id, int64_t msg_id)
{
    cJSON *r = cJSON_CreateObject();
    if (r) {
        cJSON_AddStringToObject(r, "chat_id", chat_id);
        cJSON_AddNumberToObject(r, "message_id", static_cast<double>(msg_id));
    }
    post_json("deleteMessage", r);
}

static void add_btn(cJSON *row, const char *text, const char *data)
{
    cJSON *btn = cJSON_CreateObject();
    cJSON_AddStringToObject(btn, "text", text);
    cJSON_AddStringToObject(btn, "callback_data", data);
    cJSON_AddItemToArray(row, btn);
}

static cJSON *add_row(cJSON *rows)
{
    cJSON *row = cJSON_CreateArray();
    cJSON_AddItemToArray(rows, row);
    return row;
}

// Кнопки черг (поточна позначена ✅). Київ (60 черг) — у два кроки: десяток, потім черга (економія буфера)
static cJSON *queue_keyboard(const char *region, const char *cur, int from)
{
    cJSON *m = cJSON_CreateObject();
    cJSON *rows = cJSON_AddArrayToObject(m, "inline_keyboard");
    cJSON *row = nullptr;
    char label[24];
    char data[16];
    bool kyiv = !strcmp(region, "kyiv");
    if (kyiv && from == 0) {
        for (int a = 1; a <= 60; a += 10) {
            if ((a - 1) % 30 == 0) {
                row = cJSON_CreateArray();
                cJSON_AddItemToArray(rows, row);
            }
            int cn = atoi(cur);
            snprintf(label, sizeof(label), "%s%d–%d", cn >= a && cn < a + 10 ? "✅ " : "", a, a + 9);
            snprintf(data, sizeof(data), "r:%d", a);
            add_btn(row, label, data);
        }
    } else {
        int lo = kyiv ? from : 1;
        int hi = kyiv ? from + 9 : 6;
        int subs = kyiv ? 1 : 2;   // у Києві в графіку лише підчерги .1
        int i = 0;
        for (int a = lo; a <= hi; a++) {
            for (int b = 1; b <= subs; b++, i++) {
                if (i % (kyiv ? 5 : 4) == 0) {
                    row = cJSON_CreateArray();
                    cJSON_AddItemToArray(rows, row);
                }
                char g[8];
                snprintf(g, sizeof(g), "%d.%d", a, b);
                snprintf(label, sizeof(label), "%s%s", strcmp(g, cur) ? "" : "✅ ", g);
                snprintf(data, sizeof(data), "q:%s", g);
                add_btn(row, label, data);
            }
        }
    }
    row = cJSON_CreateArray();
    cJSON *btn = cJSON_CreateObject();
    cJSON_AddStringToObject(btn, "text", "Скасувати");
    cJSON_AddStringToObject(btn, "callback_data", "q:x");
    cJSON_AddItemToArray(row, btn);
    cJSON_AddItemToArray(rows, row);
    return m;
}

// Власнику (1) і в групу (2), крім тих, хто вже є в done; повертає, хто отримав (3 — усі)
static uint8_t broadcast(const char *text, uint8_t done = 0)
{
    const auto ok = [](int st) { return st == 200 || permanent_failure(st); };
    if (!(done & 1) && ok(send_text(s_tg.chat_id, text))) {
        done |= 1;
    }
    if (!(done & 2) && (!s_tg.group_id[0] || ok(send_text(s_tg.group_id, text)))) {
        done |= 2;
    }
    return done;
}

// «до 21:00» / «до 21:00 30.12»
static void pause_until_text(int64_t u, char *buf, size_t size)
{
    const time_t t = static_cast<time_t>(u);
    const time_t now = time(nullptr);
    struct tm a;
    struct tm b;
    localtime_r(&t, &a);
    localtime_r(&now, &b);
    strftime(buf, size, a.tm_yday == b.tm_yday && a.tm_year == b.tm_year ? "до %H:%M" : "до %H:%M %d.%m", &a);
}

static void set_pause(int64_t until)
{
    s_pause_until = until;
    s_pause_ota = false;
    storage_save_pause(until);
}

// Поточний стан розіслано: якщо світла немає, після перезапуску про це не повторюємо
static void mark_state_told()
{
    PowerState st;
    state_get_power(&st);
    if (!st.power_on) {
        power_monitor_off_told(st.off_mono_us);
    }
}

// Зняти паузу: by_owner — власник, інакше — минув час
static void end_pause(bool by_owner)
{
    set_pause(0);
    ESP_LOGW(TAG, "Паузу знято (%s)", by_owner ? "власник" : "минув час");
    build_question_reply();   // заразом кажемо, як є зі світлом: за час паузи могло змінитися
    char state[384];
    copy_str(state, sizeof(state), s_msg);
    snprintf(s_msg, sizeof(s_msg), "▶️ Пауза закінчилася, знову пишу про світло.\n\n%s", state);
    s_missed_done = broadcast(s_msg);
    s_missed_power = s_missed_done != 3 || s_missed_ota;   // хто не отримав — тому стан надішле report_missed_power()
    if (!s_missed_power) {
        mark_state_told();
    }
}

// Поки бот мовчав (пауза, оновлення прошивки), світло вимкнули або ввімкнули — повідомляємо, як є зараз
static void report_missed_power()
{
    static int64_t next_ms = 0;
    if (!s_missed_power || pause_active() || mono_ms() < next_ms) {
        return;
    }
    if (s_missed_ota) {
        s_missed_ota = false;
        PowerState st;
        state_get_power(&st);
        if (power_monitor_resend_unsent() && st.power_on) {   // останнє з них скаже й про поточний стан
            s_missed_power = false;
            return;
        }
    }
    build_question_reply();
    s_missed_done = broadcast(s_msg, s_missed_done);
    if (s_missed_done != 3) {
        next_ms = mono_ms() + cfg::kTgRetryMs;
        return;
    }
    s_missed_power = false;
    s_missed_done = 0;
    mark_state_told();
}

// Кнопки тривалості паузи
static cJSON *pause_keyboard()
{
    static const struct { const char *label; const char *data; } kBtns[] = {
        {"1 год", "p:60"}, {"3 год", "p:180"}, {"6 год", "p:360"},
        {"12 год", "p:720"}, {"24 год", "p:1440"}, {"Поки не зніму", "p:0"}, {"Скасувати", "p:x"},
    };
    static const int kRowEnd[] = {3, 5, 6, 7};
    cJSON *m = cJSON_CreateObject();
    cJSON *rows = cJSON_AddArrayToObject(m, "inline_keyboard");
    int i = 0;
    for (int end : kRowEnd) {
        cJSON *row = cJSON_CreateArray();
        for (; i < end; i++) {
            cJSON *btn = cJSON_CreateObject();
            cJSON_AddStringToObject(btn, "text", kBtns[i].label);
            cJSON_AddStringToObject(btn, "callback_data", kBtns[i].data);
            cJSON_AddItemToArray(row, btn);
        }
        cJSON_AddItemToArray(rows, row);
    }
    return m;
}

// ---------------------------------------------------------------------------
// Захист від спаму командами в групі
static int64_t s_spam_ts[cfg::kTgSpamLimit + 1];   // моменти останніх команд, мс
static int s_spam_n = 0;
static int64_t s_spam_until_ms = 0;

// true — ігнорувати команду; 11-та команда за хвилину вмикає блокування
static bool spam_blocked(const char *chat_id)
{
    int64_t now = mono_ms();
    if (now < s_spam_until_ms) {
        return true;
    }
    // Ковзне вікно: kTgSpamLimit + 1 останніх моментів
    if (s_spam_n < cfg::kTgSpamLimit + 1) {
        s_spam_ts[s_spam_n++] = now;
    } else {
        memmove(s_spam_ts, s_spam_ts + 1, sizeof(s_spam_ts[0]) * cfg::kTgSpamLimit);
        s_spam_ts[cfg::kTgSpamLimit] = now;
    }
    if (s_spam_n <= cfg::kTgSpamLimit || now - s_spam_ts[0] > static_cast<int64_t>(cfg::kTgSpamWindowSec) * 1000) {
        return false;
    }
    s_spam_until_ms = now + static_cast<int64_t>(cfg::kTgSpamBlockSec) * 1000;
    s_spam_n = 0;
    char until[16] = "";
    if (time_is_synced()) {
        fmt_hhmm(static_cast<int64_t>(time(nullptr)) + cfg::kTgSpamBlockSec, until, sizeof(until));
    }
    ESP_LOGW(TAG, "Захист від спаму: більше %d команд за хвилину — не відповідаємо %u хв", cfg::kTgSpamLimit,
             (unsigned)(cfg::kTgSpamBlockSec / 60));
    snprintf(s_msg, sizeof(s_msg), "🤐 Забагато команд за хвилину, помовчу до %s.\nПро світло напишу, як завжди.",
             until[0] ? until : "зняття блокування");
    send_text(chat_id, s_msg);
    return true;
}

static void json_str_field(const char *key, char *out, size_t size);

static const char *const kNoPin =
    "PIN-код не задано. Задайте його: веб-інтерфейс → «Безпека» → «PIN-код для Telegram»";

static void ack(const Incoming &in)
{
    if (in.cb_id[0]) {
        answer_callback(in.cb_id, nullptr, false);
    }
}

// Коротка відповідь: спливний напис, а якщо натискання вже підтверджено (питали PIN-код) — повідомлення
static void note(const Incoming &in, const char *text)
{
    if (in.cb_id[0]) {
        answer_callback(in.cb_id, text, false);
    } else {
        send_text(in.chat_id, text);
    }
}

// Кнопки «Київ» / «Київська область» (поточне — з ✅)
static cJSON *region_keyboard(const char *cur)
{
    cJSON *m = cJSON_CreateObject();
    cJSON *rows = cJSON_AddArrayToObject(m, "inline_keyboard");
    cJSON *row = add_row(rows);
    add_btn(row, strcmp(cur, "kyiv") ? "Київ" : "✅ Київ", "g:kyiv");
    add_btn(row, strcmp(cur, "kyiv-region") ? "Київська область" : "✅ Київська область", "g:kyiv-region");
    add_btn(add_row(rows), "Скасувати", "g:x");
    return m;
}

static cJSON *confirm_keyboard(const char *yes, const char *no)
{
    cJSON *m = cJSON_CreateObject();
    cJSON *row = add_row(cJSON_AddArrayToObject(m, "inline_keyboard"));
    add_btn(row, "Так", yes);
    add_btn(row, "Ні", no);
    return m;
}

// Звіти відкриті для всіх, без PIN-коду. «rep» — під /powerinfo
static constexpr const char *kReportBtn = "rep";
static constexpr const char *kReportMenuBtn = "rep:?";

static cJSON *report_keyboard()
{
    cJSON *m = cJSON_CreateObject();
    add_btn(add_row(cJSON_AddArrayToObject(m, "inline_keyboard")), "📊 Звіт відключень за сьогодні", kReportBtn);
    return m;
}

static cJSON *report_menu_keyboard()
{
    cJSON *m = cJSON_CreateObject();
    cJSON *rows = cJSON_AddArrayToObject(m, "inline_keyboard");
    add_btn(add_row(rows), "Щоденний звіт", "rep:d");
    add_btn(add_row(rows), "Тижневий звіт", "rep:w");
    add_btn(add_row(rows), "Місячний звіт", "rep:m");
    return m;
}

// Райони області (поточний — з ✅)
static cJSON *district_keyboard(int cur)
{
    cJSON *m = cJSON_CreateObject();
    cJSON *rows = cJSON_AddArrayToObject(m, "inline_keyboard");
    cJSON *row = nullptr;
    for (int i = 1; i <= kDtekDistricts + 1; i++) {
        const int n = i <= kDtekDistricts ? i : 0;   // «Вся область» — останньою
        if (i % 2) {
            row = add_row(rows);
        }
        char label[48];
        char data[8];
        snprintf(label, sizeof(label), "%s%s", n == cur ? "✅ " : "", n ? dtek_district_name(n) : "Вся область");
        snprintf(data, sizeof(data), "a:%d", n);
        add_btn(row, label, data);
    }
    add_btn(add_row(rows), "Скасувати", "a:x");
    return m;
}

static cJSON *status_keyboard(bool oblast)
{
    cJSON *m = cJSON_CreateObject();
    cJSON *rows = cJSON_AddArrayToObject(m, "inline_keyboard");
    add_btn(add_row(rows), "📊 Звіт", kReportMenuBtn);
    cJSON *row = add_row(rows);
    add_btn(row, "🔢 Змінити чергу", "m:q");
    if (oblast) {   // райони є лише в області
        row = add_row(rows);
    }
    add_btn(row, "📍 Змінити регіон", "m:g");
    if (oblast) {
        add_btn(row, "🏘 Змінити р-н", "m:a");
    }
    row = add_row(rows);
    if (pause_active()) {
        add_btn(row, "▶️ Зняти паузу", "m:u");
    } else {
        add_btn(row, "⏸ Пауза", "m:p");
    }
    add_btn(row, "🔄 Перезавантаження", "m:b");
    row = add_row(rows);
    add_btn(row, "🛡 Cloudflare тест", "m:t");
    add_btn(row, "🗓 ДТЕК тест", "m:d");
    add_btn(add_row(rows), "🗑 Очистити статистику", "m:c");
    return m;
}

// Що бот може в групі: права — getChatMember, доступ до всіх повідомлень — getMe
static const char *tg_state_text()
{
    if (!s_tg.group_id[0]) {
        return "працює, групу не задано";
    }
    int st = -1;
    for (int i = 0; i < 2; i++) {
        char q[128];
        snprintf(q, sizeof(q), "getChatMember?chat_id=%s&user_id=%.*s", s_tg.group_id,
                 static_cast<int>(strcspn(s_tg.token, ":")), s_tg.token);   // id бота — цифри токена до «:»
        st = http_call(q, nullptr);
        if (st != 400 || !adopt_migrated_group()) {
            break;
        }
    }
    if (st == 400 || st == 403) {
        return "працює, але бота немає в групі";
    }
    char who[16] = "";
    if (st == 200) {
        json_str_field("status", who, sizeof(who));
    }
    if (!strcmp(who, "administrator") || !strcmp(who, "creator")) {
        return "працює, у групі бот — адміністратор";
    }
    const bool gone = !strcmp(who, "restricted") && strstr(s_rx, "\"is_member\":false");
    if (!strcmp(who, "left") || !strcmp(who, "kicked") || gone) {
        return "працює, але бота немає в групі";
    }
    if ((!strcmp(who, "member") || !strcmp(who, "restricted")) && http_call("getMe", nullptr) == 200) {
        return strstr(s_rx, "\"can_read_all_group_messages\":true") ? "працює, у групі бот — звичайний учасник"
                                                                    : "працює, у групі не бачить запитання „Світло?“";
    }
    return "працює, права в групі перевірити не вдалося";
}

// Стан джерела: коли востаннє відповіло; err — не порожній, якщо остання спроба невдала
static void append_link(const char *name, int64_t last_ts, int64_t ago_s, const char *err)
{
    char at[32];
    clock_text(last_ts, at, sizeof(at));
    append(s_msg, sizeof(s_msg), "\n%s: ", name);
    if (err[0]) {
        append(s_msg, sizeof(s_msg), "не відповідає");
        if (at[0]) {
            append(s_msg, sizeof(s_msg), ", востаннє о %s", at);
        }
        append(s_msg, sizeof(s_msg), ": %s", err);
    } else if (at[0]) {
        char d[48];
        if (ago_s < 60) {
            snprintf(d, sizeof(d), "%d с", ago_s > 0 ? static_cast<int>(ago_s) : 0);
        } else {
            fmt_duration(ago_s, d, sizeof(d));
        }
        append(s_msg, sizeof(s_msg), "остання відповідь %s (%s тому)", at, d);
    } else {
        append(s_msg, sizeof(s_msg), "ще не відповідав");
    }
}

static void append_cloudflare()
{
    PingInfo pi;
    ping_get_info(&pi);
    if (!pi.enabled) {
        append(s_msg, sizeof(s_msg), "\n🛡 Cloudflare: не налаштовано");
        return;
    }
    const bool failed = pi.last_try_mono_us >= 0 && !pi.last_ok;
    append_link("🛡 Cloudflare", time_resolve(pi.last_ok_ts, pi.last_ok_mono_us),
                (esp_timer_get_time() - pi.last_ok_mono_us) / 1000000, failed ? pi.error : "");
}

// Звідки плата знає про відключення: дзеркало графіка і Telegram-канал ДТЕК
static void append_dtek(const SchedInfo &si)
{
    if (!si.group[0]) {
        append(s_msg, sizeof(s_msg), "\n🗓 Дзеркало ДТЕК: чергу не вибрано\n📢 Канал ДТЕК: чергу не вибрано");
        return;
    }
    const int64_t now = static_cast<int64_t>(time(nullptr));
    append_link("🗓 Дзеркало ДТЕК", si.fetched_ts, now - si.fetched_ts, si.error);
    char err[64];
    const int64_t ts = schedule_channel_info(err, sizeof(err));
    append_link("📢 Канал ДТЕК", ts, now - ts, err);
}

// /status — стан плати, графік, зв'язок
static void build_status_reply()
{
    const char *tg = tg_state_text();   // запити до Telegram — до складання тексту
    s_msg[0] = '\0';
    if (pause_active()) {
        const int64_t u = s_pause_until.load();
        char t[32] = "";
        if (u != kPauseForever) {
            pause_until_text(u, t, sizeof(t));
        }
        append(s_msg, sizeof(s_msg), "⏸ На паузі%s %s\n", t[0] ? "" : ",", t[0] ? t : "поки не знімете");
    }
    SchedInfo si;
    schedule_get_info(&si);
    append(s_msg, sizeof(s_msg), "📟 <b>Стан системи</b>\n📍 Регіон: %s",
           si.region[0] ? schedule_region_name(si.region) : "не вибрано");
    if (!strcmp(si.region, "kyiv-region")) {   // райони є лише в області
        const int district = schedule_district();
        append(s_msg, sizeof(s_msg), "\n🏘 Район: %s", district ? dtek_district_name(district) : "не вибрано (вся область)");
    }
    PowerState st;
    state_get_power(&st);
    append(s_msg, sizeof(s_msg), "\n\n⚡ <b>Світло та графік</b>\n%s %s",
           st.power_on ? "🟢" : "🔴", st.power_on ? kLightOn : kLightOff);
    append_since(st);
    append_state_hint(st);
    append(s_msg, sizeof(s_msg), "\n🔢 Черга: %s\n📊 Відключень: ", si.group[0] ? si.group : "не вибрано");
    PowerLogInfo li;
    power_log_info(&li);
    if (li.month || st.stats.outage_cnt) {
        append(s_msg, sizeof(s_msg), "%u за місяць, %u всього", li.month, static_cast<unsigned>(st.stats.outage_cnt));
    } else {
        append(s_msg, sizeof(s_msg), "ще не було");
    }
    if (si.group[0]) {
        append_powerinfo_day(0);
        append_powerinfo_day(1);
    }

    const int rssi = net_get_rssi();
    append(s_msg, sizeof(s_msg), "\n\n🌐 <b>Зв'язок</b>\n📶 Wi-Fi: %d dBm (%s)", rssi,
           rssi >= -60 ? "сильний" : rssi >= -75 ? "в межах норми" : rssi >= -85 ? "слабкий" : "дуже слабкий");
    append_cloudflare();
    append_dtek(si);
    append(s_msg, sizeof(s_msg), "\n💬 Telegram: %s", tg);

    const unsigned total = static_cast<unsigned>(heap_caps_get_total_size(MALLOC_CAP_8BIT));
    const unsigned used = total - static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT));
    append(s_msg, sizeof(s_msg), "\n\n⚙️ <b>Плата</b>\n🧠 RAM: зайнято %u з %u КБ (%u %%)", used / 1024, total / 1024,
           total ? (used / 1024 * 100 + total / 2048) / (total / 1024) : 0);
    uint32_t fw = 0;
    uint32_t part = 0;
    ota_flash_usage(&fw, &part);
    if (fw && part) {
        const auto tenths = [](uint32_t b) { return static_cast<unsigned>((static_cast<uint64_t>(b) * 10 + 524288) / 1048576); };
        append(s_msg, sizeof(s_msg), "\n💾 Flash: прошивка займає %u,%u з %u,%u МБ (%u %%)", tenths(fw) / 10, tenths(fw) % 10,
               tenths(part) / 10, tenths(part) % 10,
               static_cast<unsigned>((static_cast<uint64_t>(fw) * 100 + part / 2) / part));
    }
    char t[48];
    fmt_datetime(static_cast<int64_t>(time(nullptr)), t, sizeof(t));
    append(s_msg, sizeof(s_msg), "\n🕐 Час: %s", t);
    bool to_summer = false;
    if (time_next_dst_date(t, sizeof(t), &to_summer)) {
        append(s_msg, sizeof(s_msg), "\n%s час, на %s перейдемо %s", to_summer ? "❄️ Зимовий" : "☀️ Літній",
               to_summer ? "літній" : "зимовий", t);
    }
    fmt_duration(esp_timer_get_time() / 1000000, t, sizeof(t));
    append(s_msg, sizeof(s_msg), "\n⏱️ Працює: %s", t);
}

// Кнопки «Cloudflare тест» і «ДТЕК тест»: ті самі перевірки, що у веб-інтерфейсі. Їх виконує задача графіка,
// а результат надсилаємо, щойно він буде
static int64_t s_cf_until_ms = 0;   // 0 — не чекаємо
static int64_t s_cf_seen_us;        // остання спроба пінгу на момент натискання
static int64_t s_dtek_until_ms = 0;

static void start_cf_test(const Incoming &in)
{
    PingInfo pi;
    ping_get_info(&pi);
    if (!pi.enabled) {
        note(in, "Cloudflare не налаштовано: веб-інтерфейс → «Налаштування синхронізації»");
        return;
    }
    note(in, "Перевіряю зв'язок…");
    if (!s_cf_until_ms) {
        s_cf_seen_us = pi.last_try_mono_us;
        s_cf_until_ms = mono_ms() + cfg::kTgLinkTestMs;
        ping_request_now();
    }
}

static void start_dtek_test(const Incoming &in, const SchedInfo &si)
{
    if (!si.group[0]) {
        note(in, "Спочатку виберіть чергу");
        return;
    }
    note(in, "Перевіряю зв'язок…");
    if (!s_dtek_until_ms) {
        s_dtek_until_ms = mono_ms() + cfg::kTgLinkTestMs;
        schedule_request_check();
    }
}

static void poll_link_tests()
{
    if (s_cf_until_ms) {
        PingInfo pi;
        ping_get_info(&pi);
        const bool done = pi.last_try_mono_us != s_cf_seen_us;
        if (done || mono_ms() > s_cf_until_ms) {
            s_cf_until_ms = 0;
            if (done && pi.last_ok) {
                copy_str(s_msg, sizeof(s_msg), "🛡 <b>Cloudflare тест</b>\n✅ Зв'язок є");
            } else {
                snprintf(s_msg, sizeof(s_msg), "🛡 <b>Cloudflare тест</b>\n❌ Немає зв'язку: %s",
                         done ? pi.error : "перевірка не завершилася вчасно");
            }
            send_text(s_tg.chat_id, s_msg);
        }
    }
    if (s_dtek_until_ms) {
        char text[160];
        const int st = schedule_check_result(text, sizeof(text));
        if (st >= 2 || mono_ms() > s_dtek_until_ms) {
            s_dtek_until_ms = 0;
            // Канал перечитується тим самим запитом, перед дзеркалом
            char ch_err[64];
            const bool ch_ok = schedule_channel_info(ch_err, sizeof(ch_err)) > 0 && !ch_err[0];
            if (st < 2) {
                copy_str(s_msg, sizeof(s_msg), "🗓 <b>ДТЕК тест</b>\n❌ Перевірка не завершилася вчасно");
            } else {
                snprintf(s_msg, sizeof(s_msg), "🗓 <b>ДТЕК тест</b>\n%s Дзеркало ДТЕК: %s\n%s Канал ДТЕК: %s", st == 2 ? "✅" : "❌",
                         text, ch_ok ? "✅" : "❌", ch_ok ? "прочитано" : ch_err[0] ? ch_err : "ще не прочитано");
            }
            send_text(s_tg.chat_id, s_msg);
        }
    }
}

// Для чого питаємо PIN-код: arg — дані кнопки, "" — /status
static const char *action_name(const char *arg)
{
    const char k = arg[0] == 'm' ? arg[2] : arg[0];
    switch (k) {
    case 'q': case 'r': return "Зміна черги";
    case 'g': return "Зміна регіону";
    case 'a': return "Зміна району";
    case 'p': return "Пауза";
    case 'u': return "Зняти паузу";
    case 'b': return "Перезавантаження плати";
    case 'c': return "Очищення статистики";
    case 't': return "Cloudflare тест";
    case 'd': return "ДТЕК тест";
    default: return "Стан плати";
    }
}

static void ask_pin(const Incoming &in, const char *arg)
{
    s_pend = true;
    copy_str(s_pend_arg, sizeof(s_pend_arg), arg);
    s_pend_expires_ms = mono_ms() + static_cast<int64_t>(cfg::kTgPinTtlSec) * 1000;
    snprintf(s_msg, sizeof(s_msg), "🔐 <b>%s</b>\nНадішліть PIN-код, є %u хв. Передумали — /cancel", action_name(arg),
             (unsigned)(cfg::kTgPinTtlSec / 60));
    cJSON *m = cJSON_CreateObject();
    if (m) {
        cJSON_AddTrueToObject(m, "force_reply");
        cJSON_AddStringToObject(m, "input_field_placeholder", "PIN-код");
    }
    send_text(in.chat_id, s_msg, m);
}

static void send_region_menu(const Incoming &in, const SchedInfo &si)
{
    snprintf(s_msg, sizeof(s_msg), "Зараз: <b>%s</b>\nДе ви?",
             si.region[0] ? schedule_region_name(si.region) : "графіки вимкнено");
    send_text(in.chat_id, s_msg, region_keyboard(si.region));
}

static void set_queue(const Incoming &in, const SchedInfo &si, const char *g)
{
    if (!schedule_group_valid(g)) {   // кнопка зі старого повідомлення, а регіон уже інший
        note(in, "У вашому регіоні такої черги немає. Відкрийте /status");
        return;
    }
    if (!strcmp(si.group, g)) {
        note(in, "Це вже поточна черга");
        return;
    }
    ack(in);
    if (schedule_set_group(g) != ESP_OK) {
        send_text(in.chat_id, "⚠️ Не вийшло зберегти. Спробуйте ще раз.");
        return;
    }
    snprintf(s_msg, sizeof(s_msg), "✅ Ваша черга тепер %s\nГрафік буде за кілька секунд: /powerinfo", g);
    send_text(in.chat_id, s_msg);
}

static void set_region(const Incoming &in, SchedInfo &si, const char *r)
{
    if (!schedule_region_valid(r)) {
        ack(in);
        return;
    }
    if (!strcmp(si.region, r)) {
        note(in, "Це вже поточний регіон");
        return;
    }
    ack(in);
    if (schedule_set_region(r) != ESP_OK) {
        send_text(in.chat_id, "⚠️ Не вийшло зберегти. Спробуйте ще раз.");
        return;
    }
    schedule_get_info(&si);
    if (si.group[0]) {
        snprintf(s_msg, sizeof(s_msg), "✅ %s, черга %s\nЯкщо черга інша, відкрийте /status", schedule_region_name(si.region),
                 si.group);
        send_text(in.chat_id, s_msg);
    } else {
        snprintf(s_msg, sizeof(s_msg), "✅ %s\nТепер виберіть свою чергу:", schedule_region_name(si.region));
        send_text(in.chat_id, s_msg, queue_keyboard(si.region, si.group, 0));
    }
}

static void start_pause(const Incoming &in, const char *minutes)
{
    char *end = nullptr;
    const unsigned long min = strtoul(minutes, &end, 10);
    ack(in);
    if (end == minutes || *end || min > 7 * 24 * 60) {
        return;
    }
    if (min && !time_is_synced()) {
        send_text(in.chat_id, "⚠️ Ще не знаю точного часу. Спробуйте за хвилину.");
        return;
    }
    const int64_t until = min ? static_cast<int64_t>(time(nullptr)) + static_cast<int64_t>(min) * 60 : kPauseForever;
    set_pause(until);
    char u[64] = "поки власник не зніме паузу";
    if (min) {
        pause_until_text(until, u, sizeof(u));
    }
    ESP_LOGW(TAG, "Пауза з Telegram: %s", u);
    snprintf(s_msg, sizeof(s_msg),
             "⏸ <b>Мовчу%s %s</b>\nПро світло поки не писатиму, але на запитання відповім.%s", min ? "" : ",", u,
             min ? " Зняти паузу раніше власник може в /status." : "");
    broadcast(s_msg);
}

static void set_district(const Incoming &in, const SchedInfo &si, const char *v)
{
    const int n = v[0] - '0';
    if (strcmp(si.region, "kyiv-region") || n < 0 || n > kDtekDistricts || v[1]) {
        note(in, "Райони є лише в Київській області");
        return;
    }
    if (n == schedule_district()) {
        note(in, "Уже вибрано");
        return;
    }
    ack(in);
    if (schedule_set_district(n) != ESP_OK) {
        send_text(in.chat_id, "⚠️ Не вийшло зберегти. Спробуйте ще раз.");
        return;
    }
    if (n) {
        snprintf(s_msg, sizeof(s_msg), "✅ Ваш район тепер %s", dtek_district_name(n));
        send_text(in.chat_id, s_msg);
    } else {
        send_text(in.chat_id, "✅ Район не вибрано, стежу за всією областю");
    }
}

// Виконати натиснуте; доступ уже перевірено
static void run_button(const Incoming &in)
{
    SchedInfo si;
    schedule_get_info(&si);
    const char *v = in.arg + 2;
    switch (in.arg[0]) {
    case 'q':
        set_queue(in, si, v);
        return;
    case 'g':
        set_region(in, si, v);
        return;
    case 'a':
        set_district(in, si, v);
        return;
    case 'p':
        start_pause(in, v);
        return;
    case 'r': {   // Київ: вибрано десяток черг
        ack(in);
        const int from = atoi(v);
        if (!strcmp(si.region, "kyiv") && from >= 1 && from <= 51) {
            snprintf(s_msg, sizeof(s_msg), "🗓 Київ, черги %d.1–%d.1:", from, from + 9);
            send_text(in.chat_id, s_msg, queue_keyboard(si.region, si.group, from));
        }
        return;
    }
    case 'b':
        ack(in);
        ESP_LOGW(TAG, "Перезавантаження з Telegram");
        send_text(in.chat_id, "🔄 Перезапускаюся, повернуся за хвилину");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
        return;
    case 'c':
        ack(in);
        power_monitor_request_clear();
        send_text(in.chat_id, "✅ Статистику й журнал очищено");
        return;
    default:
        break;
    }
    // Кнопки під /status: m:…
    const bool oblast = !strcmp(si.region, "kyiv-region");
    switch (*v) {
    case 'q':
        ack(in);
        if (!si.region[0]) {
            send_region_menu(in, si);   // без регіону черг не знаємо
            return;
        }
        snprintf(s_msg, sizeof(s_msg), "%s, черга зараз: <b>%s</b>\nВиберіть свою:", schedule_region_name(si.region),
                 si.group[0] ? si.group : "не вибрано");
        send_text(in.chat_id, s_msg, queue_keyboard(si.region, si.group, 0));
        return;
    case 'g':
        ack(in);
        send_region_menu(in, si);
        return;
    case 'p': {
        ack(in);
        char cur[80] = "";
        if (pause_active()) {
            char t[32] = "без строку";
            if (s_pause_until.load() != kPauseForever) {
                pause_until_text(s_pause_until.load(), t, sizeof(t));
            }
            snprintf(cur, sizeof(cur), "Я вже на паузі %s.\n", t);
        }
        snprintf(s_msg, sizeof(s_msg), "⏸ %sНа скільки замовкнути?", cur);
        send_text(in.chat_id, s_msg, pause_keyboard());
        return;
    }
    case 'u':
        if (!pause_active()) {
            note(in, "Я й так не на паузі");
            return;
        }
        ack(in);
        end_pause(true);
        return;
    case 'b':
        ack(in);
        send_text(in.chat_id, "Перезавантажити плату?", confirm_keyboard("b:y", "b:n"));
        return;
    case 'a':
        if (!oblast) {   // старе повідомлення, а регіон уже інший
            note(in, "Райони є лише в Київській області");
            return;
        }
        ack(in);
        send_text(in.chat_id, "Виберіть свій район. Стежитиму за оголошеннями ДТЕК про відключення саме в ньому:",
                  district_keyboard(schedule_district()));
        return;
    case 't':
        start_cf_test(in);
        return;
    case 'd':
        start_dtek_test(in, si);
        return;
    case 'c':
        ack(in);
        send_text(in.chat_id, "Очистити статистику й журнал? Повернути їх не вийде", confirm_keyboard("c:y", "c:n"));
        return;
    default:
        note(in, "Відкрийте /status");
    }
}

static void handle_report(const Incoming &in)
{
    if (!strcmp(in.arg, kReportMenuBtn)) {
        ack(in);
        send_text(in.chat_id, "📊 Який звіт показати?", report_menu_keyboard());
        return;
    }
    if (in.in_group) {   // натискають усі одразу — вистачить одного звіту на групу
        static int64_t s_last_ms = -static_cast<int64_t>(cfg::kTgQuestionGapMs);
        if (mono_ms() - s_last_ms < static_cast<int64_t>(cfg::kTgQuestionGapMs)) {
            answer_callback(in.cb_id, "Звіт щойно надіслано", false);
            return;
        }
        s_last_ms = mono_ms();
    }
    ack(in);
    const char k = in.arg[3] ? in.arg[4] : '\0';   // rep:d, rep:w, rep:m
    power_log_report(k == 'd' ? LogReport::Daily : k == 'w' ? LogReport::Weekly : k == 'm' ? LogReport::Monthly : LogReport::Today,
                     s_msg, sizeof(s_msg));
    send_text(in.chat_id, s_msg);
}

static void handle_button(const Incoming &in)
{
    if (!strncmp(in.arg, kReportBtn, 3)) {
        handle_report(in);
        return;
    }
    if (in.in_group) {   // кнопки вибору, що лишилися від версії 2.0.1
        answer_callback(in.cb_id, "Відкрийте /status в особистому чаті зі мною", true);
        return;
    }
    static const char *const kKnown = "mqrgapbc";
    if (!strchr(kKnown, in.arg[0]) || in.arg[1] != ':') {
        note(in, "Відкрийте /status");
        return;
    }
    if (!strcmp(in.arg + 2, "x") || !strcmp(in.arg + 2, "n")) {
        s_pend = false;
        note(in, "Скасовано");
        return;
    }
    if (auth_pin_locked(nullptr)) {
        ack(in);
        return;   // після 3 неправильних PIN-кодів керування мовчить, власника вже попередили
    }
    if (!auth_has_pin()) {
        ack(in);
        send_text(in.chat_id, kNoPin);
        return;
    }
    if (!access_ok()) {
        ack(in);
        ask_pin(in, in.arg);
        return;
    }
    run_button(in);
}

static void handle_status(const Incoming &in)
{
    if (in.in_group) {
        send_text(in.chat_id, "🔒 Стан плати показую лише власнику в особистому чаті");
        return;
    }
    if (auth_pin_locked(nullptr)) {
        return;
    }
    if (!auth_has_pin()) {
        build_status_reply();
        append(s_msg, sizeof(s_msg), "\n\n🔐 %s", kNoPin);
        send_text(in.chat_id, s_msg);
        return;
    }
    if (!access_ok()) {
        ask_pin(in, "");
        return;
    }
    build_status_reply();
    SchedInfo si;
    schedule_get_info(&si);
    send_text(in.chat_id, s_msg, status_keyboard(!strcmp(si.region, "kyiv-region")));
}

static void handle_pin(const Incoming &in)
{
    if (!s_pend) {
        if (auth_pin_valid_format(in.arg)) {   // запізнілий PIN-код у чаті не лишаємо
            delete_message(in.chat_id, in.msg_id);
            send_text(in.chat_id, "PIN-код зараз не потрібен. Відкрийте /status");
        } else {
            send_text(in.chat_id, "Не зрозумів. Що я вмію: /help");
        }
        return;
    }
    delete_message(in.chat_id, in.msg_id);
    if (mono_ms() > s_pend_expires_ms) {
        s_pend = false;
        send_text(in.chat_id, "⌛ Не дочекався PIN-коду. Спробуйте ще раз: /status");
        return;
    }
    int left = 0;
    uint32_t lock_s = 0;
    bool just_locked = false;
    const uint32_t gen = auth_pin_gen();
    const AuthResult r = auth_check_pin(in.arg, &left, &lock_s, &just_locked);
    if (r == AuthResult::Wrong) {
        snprintf(s_msg, sizeof(s_msg), "❌ PIN-код не підходить, залишилося спроб: %d. Передумали — /cancel", left);
        send_text(in.chat_id, s_msg);
        return;
    }
    s_pend = false;
    if (r == AuthResult::Locked) {
        if (just_locked) {
            char until[16] = "";
            if (time_is_synced()) {
                fmt_hhmm(static_cast<int64_t>(time(nullptr)) + lock_s, until, sizeof(until));
            }
            snprintf(s_msg, sizeof(s_msg),
                     "🔒 <b>%d неправильні PIN-коди поспіль</b>\nКерування з Telegram закрито на %u хв%s%s%s.\n"
                     "Якщо це не ви — змініть PIN-код у веб-інтерфейсі («Безпека»).",
                     cfg::kTgPinMaxFails, (unsigned)(cfg::kTgPinLockSec / 60), until[0] ? " (до " : "", until,
                     until[0] ? ")" : "");
            send_text(s_tg.chat_id, s_msg);
        }
        return;
    }
    s_access_until_us = esp_timer_get_time() + cfg::kTgAccessSec * 1000000;
    s_access_gen = gen;
    // Виконуємо те, що натиснули; саме натискання вже підтверджено
    Incoming act = in;
    act.cb_id[0] = '\0';
    copy_str(act.arg, sizeof(act.arg), s_pend_arg);
    if (act.arg[0]) {
        run_button(act);
    } else {
        handle_status(act);
    }
}

static void handle_incoming(const Incoming &in)
{
    if (in.cmd == Cmd::Button) {
        handle_button(in);
        return;
    }
    if (in.cmd == Cmd::Question && in.in_group) {
        // Коли зникає світло, питають усі одразу — вистачить однієї відповіді на групу
        static int64_t s_last_ms = -static_cast<int64_t>(cfg::kTgQuestionGapMs);
        if (mono_ms() - s_last_ms < static_cast<int64_t>(cfg::kTgQuestionGapMs)) {
            return;
        }
        s_last_ms = mono_ms();
    } else if (in.in_group && spam_blocked(in.chat_id)) {
        return;   // захист від спаму: команди з групи ігноруємо
    }
    s_msg[0] = '\0';
    switch (in.cmd) {
    case Cmd::Pin:
        handle_pin(in);
        return;
    case Cmd::Status:
        handle_status(in);
        return;
    case Cmd::Cancel:
        snprintf(s_msg, sizeof(s_msg), "%s", s_pend ? "Гаразд, скасовано" : "Скасовувати нічого");
        s_pend = false;
        break;
    case Cmd::Question:
        build_question_reply();
        break;
    case Cmd::Help:
        snprintf(s_msg, sizeof(s_msg),
                 "👋 Вітаю%s%s! Я пишу, коли вимикають і вмикають світло.\n\n"
                 "Спитайте «Світло?» — скажу, чи є воно зараз.\n\n"
                 "/powerinfo — світло, графік та звіт\n"
                 "/info — що я вмію\n\n"
                 "Лише для власника, в особистому чаті:\n"
                 "/status — стан плати, черга, регіон, пауза",
                 in.name[0] ? ", " : "", in.name);
        break;
    case Cmd::Info:
        snprintf(s_msg, sizeof(s_msg),
                 "⚡ <b>HomeLightBot</b> %s\n\n"
                 "Плата вдома стежить за розеткою й пише, коли світло вимкнули і коли дали, та скільки його не було. "
                 "Працює від акумулятора.\n\n"
                 "Ще я:\n"
                 "• попереджаю за 30 хв до вимкнення за графіком\n"
                 "• о 08:00 надсилаю графік на день і пишу, якщо його змінили\n"
                 "• повідомляю про аварійні та екстрені відключення\n"
                 "• рахую, скільки світла було за день, тиждень і місяць\n\n"
                 "Команди: /help",
                 cfg::kFwVersion);
        break;
    case Cmd::PowerInfo:
        build_powerinfo_reply();
        send_text(in.chat_id, s_msg, report_keyboard());
        return;
    case Cmd::Unknown:
        snprintf(s_msg, sizeof(s_msg), "Не зрозумів. Що я вмію: /help");
        break;
    case Cmd::Button:
    case Cmd::None:
        return;
    }
    send_text(in.chat_id, s_msg);
}

static void skip_old_updates()
{
    if (!s_bot_name[0] && http_call("getMe", nullptr) == 200) {
        json_str_field("username", s_bot_name, sizeof(s_bot_name));
    }
    int status = http_call("getUpdates?offset=-1&limit=1&timeout=0", nullptr);
    if (status != 200) {
        ESP_LOGW(TAG, "getUpdates (пропуск старих) -> HTTP %d", status);
        if (status == 401 || status == 404) {
            ESP_LOGE(TAG, "Невірний токен бота — перевірте налаштування у веб-інтерфейсі");
        }
        return;
    }
    s_last_update_id = 0;
    s_last_update_id = max_update_id_by_scan();
    s_offset_synced = true;
    ESP_LOGI(TAG, "Старі повідомлення пропущено (останній update_id %" PRId64 ")", s_last_update_id);
}

static void poll_commands()
{
    static int s_limit = cfg::kTgUpdatesLimit;
    char q[160];
    snprintf(q, sizeof(q),
             "getUpdates?offset=%" PRId64 "&timeout=0&limit=%d&allowed_updates=%%5B%%22message%%22%%2C%%22callback_query%%22%%5D",
             s_last_update_id + 1, s_limit);
    int status = http_call(q, nullptr);
    if (status != 200) {
        if (status > 0) {
            ESP_LOGW(TAG, "getUpdates -> HTTP %d", status);
        }
        return;
    }
    if (s_rx_trunc && s_limit > 1) {
        s_limit = 1;   // не вмістилося: перечитаємо по одному, щоб через чуже довге повідомлення не губити команди
        return;
    }
    s_limit = cfg::kTgUpdatesLimit;
    static Incoming in[cfg::kTgUpdatesLimit];   // не на стеку: лише задача telegram
    int n = parse_updates(in, cfg::kTgUpdatesLimit);
    for (int i = 0; i < n; i++) {
        handle_incoming(in[i]);
    }
}

static void do_test()
{
    snprintf(s_msg, sizeof(s_msg), "✅ Перевірка: Telegram працює.");
    bool ok = send_text(s_tg.chat_id, s_msg) == 200;
    if (s_tg.group_id[0]) {
        ok = (send_text(s_tg.group_id, s_msg) == 200) && ok;
    }
    s_test_result = static_cast<int>(ok ? TgTestResult::Ok : TgTestResult::Fail);
    ESP_LOGI(TAG, "Тестове повідомлення: %s", ok ? "надіслано" : "помилка");
}

// ---------------------------------------------------------------------------
// Перевірка зв'язку без повідомлень: getMe + getChat
// ---------------------------------------------------------------------------
static std::atomic<bool> s_check_req{false};
static std::atomic<int> s_check_state{static_cast<int>(TgTestResult::None)};
static char s_check_text[320];   // пише лише задача telegram, до зміни s_check_state

static void check_done(bool ok, const char *text)
{
    snprintf(s_check_text, sizeof(s_check_text), "%s", text);
    s_check_state = static_cast<int>(ok ? TgTestResult::Ok : TgTestResult::Fail);
    if (ok) {
        ESP_LOGI(TAG, "Перевірка зв'язку: %s", text);
    } else {
        ESP_LOGW(TAG, "Перевірка зв'язку: %s", text);
    }
}

// Значення рядкового поля "key":"..." з s_rx (без розбору escape-послідовностей)
static void json_str_field(const char *key, char *out, size_t size)
{
    out[0] = '\0';
    char pat[24];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(s_rx, pat);
    if (!p) {
        return;
    }
    p += strlen(pat);
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < size) {
        out[n++] = *p++;
    }
    out[n] = '\0';
}

// "ok" або пояснення, чому бот не бачить чат
static void check_chat(const char *chat_id, bool group, char *out, size_t size)
{
    char q[48];
    snprintf(q, sizeof(q), "getChat?chat_id=%s", chat_id);
    int st = http_call(q, nullptr);
    if (st == 200) {
        snprintf(out, size, "ok");
    } else if (st < 0) {
        snprintf(out, size, "немає з'єднання");
    } else if (group) {
        snprintf(out, size, "бота немає в групі або неправильний Group ID (HTTP %d)", st);
    } else {
        snprintf(out, size, "не натиснуто Start у боті або неправильний Chat ID (HTTP %d)", st);
    }
}

static void do_check()
{
    int st = http_call("getMe", nullptr);
    if (st < 0) {
        check_done(false, "немає з'єднання з api.telegram.org");
        return;
    }
    if (st == 401 || st == 404) {
        check_done(false, "неправильний токен бота (HTTP 401)");
        return;
    }
    if (st != 200) {
        char t[64];
        snprintf(t, sizeof(t), "Telegram відповів HTTP %d", st);
        check_done(false, t);
        return;
    }
    char bot[40];
    json_str_field("username", bot, sizeof(bot));
    char owner[128];
    char group[128] = "";
    check_chat(s_tg.chat_id, false, owner, sizeof(owner));
    if (s_tg.group_id[0]) {
        check_chat(s_tg.group_id, true, group, sizeof(group));
    }
    bool ok = !strcmp(owner, "ok") && (!group[0] || !strcmp(group, "ok"));
    char t[sizeof(s_check_text)];
    snprintf(t, sizeof(t), "бот @%s; власник: %s%s%s", bot[0] ? bot : "?", owner, group[0] ? "; група: " : "",
             group[0] ? group : "");
    check_done(ok, t);
}

void telegram_request_check()
{
    s_check_state = static_cast<int>(TgTestResult::Pending);
    s_check_req = true;
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

TgTestResult telegram_check_result(char *text, size_t size)
{
    TgTestResult r = static_cast<TgTestResult>(s_check_state.load());
    snprintf(text, size, "%s", (r == TgTestResult::Ok || r == TgTestResult::Fail) ? s_check_text : "");
    return r;
}

// ---------------------------------------------------------------------------
// Задача
// ---------------------------------------------------------------------------
static void telegram_task(void *)
{
    int64_t next_send_ms = 0;
    int64_t next_poll_ms = 0;
    int64_t ip_since_ms = -1;
    bool idle_logged = false;
    bool busy = false;

    for (;;) {
        ulTaskNotifyTake(pdTRUE, busy ? 0 : pdMS_TO_TICKS(1000));
        busy = false;

        if (s_settings_changed.exchange(false)) {
            state_get_telegram(&s_tg);
            s_offset_synced = false;
            access_drop();
            s_cf_until_ms = s_dtek_until_ms = 0;   // власник міг змінитися
            s_bot_name[0] = '\0';   // токен міг змінитися — username перечитаємо
            idle_logged = false;
            xSemaphoreTake(g_tls_mutex, portMAX_DELAY);
            close_client();
            xSemaphoreGive(g_tls_mutex);
        }
        if (s_tg.token[0] == '\0' || s_tg.chat_id[0] == '\0') {
            if (!idle_logged) {
                ESP_LOGW(TAG, "Токен або chat ID не задано — Telegram простоює. Налаштуйте у веб-інтерфейсі");
                idle_logged = true;
            }
            if (s_test_req.exchange(false)) {
                s_test_result = static_cast<int>(TgTestResult::Fail);
            }
            if (s_check_req.exchange(false)) {
                check_done(false, "токен або Chat ID не задано");
            }
            continue;
        }

        int64_t now = mono_ms();
        if (!g_have_ip) {
            s_no_ip_us = esp_timer_get_time();
            ip_since_ms = -1;
            if (s_check_req.exchange(false)) {
                check_done(false, "немає підключення до Wi-Fi");
            }
            continue;
        }
        if (ip_since_ms < 0) {
            ip_since_ms = now;
            next_send_ms = 0;
        }
        // Чекаємо на NTP; якщо мовчить — беремо час із заголовка Date відповіді Telegram. Самому TLS час не
        // потрібен: строк дії сертифікатів у ядрі Arduino не перевіряється (MBEDTLS_HAVE_TIME_DATE вимкнено)
        if (!time_is_synced()) {
            if (now - ip_since_ms < static_cast<int64_t>(cfg::kTgWaitSntpMs)) {
                continue;
            }
            if (now >= next_poll_ms) {
                http_call("getMe", nullptr);
                next_poll_ms = mono_ms() + cfg::kTgRetryMs;
            }
            if (!time_is_synced()) {
                if (s_check_req.exchange(false)) {
                    check_done(false, "немає з'єднання з api.telegram.org");
                }
                continue;
            }
            next_poll_ms = 0;
        }

        // Пауза: зняти на вимогу (Serial Monitor) або коли минув час
        if (s_resume_req.exchange(false) && s_pause_until.load() != 0) {
            end_pause(true);
        }
        {
            int64_t pu = s_pause_until.load();
            if (pu != 0 && pu != kPauseForever && static_cast<int64_t>(time(nullptr)) >= pu) {
                end_pause(false);
            }
        }

        report_missed_power();

        // 1) Сповіщення про світло — найвищий пріоритет
        if (!s_has_cur && xQueueReceive(s_queue, &s_cur, 0) == pdTRUE) {
            s_has_cur = true;
        }
        if (s_has_cur && now >= next_send_ms && !off_outdated(s_cur)) {
            if (send_event(s_cur)) {
                s_has_cur = false;
                busy = true;   // одразу беремо наступну подію з черги
                continue;
            }
            next_send_ms = mono_ms() + cfg::kTgRetryMs;
            ESP_LOGW(TAG, "Надсилання не вдалося, повтор через %u с", (unsigned)(cfg::kTgRetryMs / 1000));
        }

        // 2) Тестове повідомлення з веб-інтерфейсу
        if (s_test_req.exchange(false)) {
            do_test();
        }
        if (s_check_req.exchange(false)) {
            do_check();
        }

        poll_link_tests();

        // 3) Команди бота
        if (now >= next_poll_ms) {
            if (!s_offset_synced) {
                skip_old_updates();
            } else {
                poll_commands();
            }
            next_poll_ms = mono_ms() + (low_heap() ? cfg::kTgPollLowHeapMs : cfg::kTgPollMs);
        }
    }
}

void telegram_init()
{
    s_queue = xQueueCreate(cfg::kTgQueueLen, sizeof(TgEvent));
    configASSERT(s_queue);
    int64_t pu = 0;
    storage_load_pause(&pu);
    s_pause_until = pu;
    int64_t by_ota = 0;
    storage_get_i64("ota_pause", &by_ota);
    s_pause_ota = by_ota != 0;
    if (pu) {
        ESP_LOGW(TAG, "Бот на паузі (до %s)", pu == kPauseForever ? "зняття власником" : "заданого часу");
    }
}

int64_t telegram_pause_until() { return s_pause_until.load(); }

bool telegram_paused() { return pause_active(); }

bool telegram_stats_frozen() { return pause_active() && !s_pause_ota; }

bool telegram_pause_for_update(int64_t until)
{
    if (pause_active()) {
        return false;
    }
    set_pause(until);
    s_pause_ota = true;
    ESP_LOGW(TAG, "Пауза на час оновлення прошивки");
    return true;
}

bool telegram_idle() { return s_queue && uxQueueMessagesWaiting(s_queue) == 0 && !s_has_cur; }

void telegram_request_resume()
{
    s_resume_req = true;
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

void telegram_start()
{
    xTaskCreate(telegram_task, "telegram", cfg::kTgTaskStack, nullptr, cfg::kTgTaskPrio, &s_task);
}

bool telegram_post(const TgEvent &ev)
{
    if (ev.type == TgEventType::PowerOn && ev.mono_us > s_last_on_mono) {
        s_last_on_mono = ev.mono_us;
    }
    if (xQueueSend(s_queue, &ev, 0) != pdTRUE) {
        // Черга повна: відкидаємо найстарішу подію, щоб зберегти найсвіжіші
        TgEvent dropped;
        xQueueReceive(s_queue, &dropped, 0);
        ESP_LOGW(TAG, "Черга повна — найстарішу подію (%d) відкинуто", static_cast<int>(dropped.type));
        if (xQueueSend(s_queue, &ev, 0) != pdTRUE) {
            return false;
        }
    }
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
    return true;
}

void telegram_request_test()
{
    s_test_result = static_cast<int>(TgTestResult::Pending);
    s_test_req = true;
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

TgTestResult telegram_test_result()
{
    return static_cast<TgTestResult>(s_test_result.load());
}

void telegram_notify_settings_changed()
{
    s_settings_changed = true;
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}
