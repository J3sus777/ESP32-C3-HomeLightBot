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
static void pause_until_text(int64_t u, char *buf, size_t size);
static void set_pause(int64_t until);

static TgEvent s_cur;
static bool s_has_cur = false;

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
        bool reused = s_client != nullptr;
        if (!ensure_client()) {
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

        xSemaphoreTake(g_tls_mutex, portMAX_DELAY);   // графік може саме завантажуватися
        esp_err_t err = esp_http_client_perform(s_client);
        xSemaphoreGive(g_tls_mutex);
        if (err == ESP_OK) {
            status = esp_http_client_get_status_code(s_client);
            if (low_heap()) {
                // Мало пам'яті — не тримаємо TLS-з'єднання між запитами
                esp_http_client_close(s_client);
            }
            break;
        }
        ESP_LOGW(TAG, "Запит не вдався: %s", esp_err_to_name(err));
        close_client();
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

// Назва надзвичайних відключень, що зараз діють (за банером ДТЕК); "" — немає
static const char *emerg_name(uint8_t f)
{
    if ((f & kSchedEmergAvar) && (f & kSchedEmergExtra)) return "аварійні та екстрені";
    if (f & kSchedEmergAvar) return "аварійні";
    if (f & kSchedEmergExtra) return "екстрені";
    return "";
}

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

// "сьогодні" / "завтра" / "ДД.ММ.РРРР" для моменту ts
static void day_word(int64_t ts, char *buf, size_t size)
{
    time_t now = time(nullptr);
    time_t t = static_cast<time_t>(ts);
    struct tm a;
    struct tm b;
    localtime_r(&now, &a);
    localtime_r(&t, &b);
    a.tm_hour = b.tm_hour = 12;
    a.tm_min = b.tm_min = a.tm_sec = b.tm_sec = 0;
    a.tm_isdst = b.tm_isdst = -1;
    long days = lround(difftime(mktime(&b), mktime(&a)) / 86400.0);
    if (days == 0) {
        snprintf(buf, size, "сьогодні");
    } else if (days == 1) {
        snprintf(buf, size, "завтра");
    } else {
        snprintf(buf, size, "%02u.%02u.%04u", static_cast<unsigned>(b.tm_mday % 100),
                 static_cast<unsigned>((b.tm_mon + 1) % 100), static_cast<unsigned>((b.tm_year + 1900) % 10000));
    }
}

// "13:01" — сьогодні; "23:40 учора"; "13:01 27.12"; "" — час невідомий
static void clock_text(int64_t ts, char *buf, size_t size)
{
    buf[0] = '\0';
    if (ts <= 0) {
        return;
    }
    fmt_hhmm(ts, buf, size);
    const time_t t = static_cast<time_t>(ts);
    const time_t now = time(nullptr);
    struct tm a;
    struct tm b;
    localtime_r(&t, &a);
    localtime_r(&now, &b);
    a.tm_hour = b.tm_hour = 12;
    a.tm_min = b.tm_min = a.tm_sec = b.tm_sec = 0;
    a.tm_isdst = b.tm_isdst = -1;
    const long days = lround(difftime(mktime(&b), mktime(&a)) / 86400.0);
    const size_t n = strlen(buf);
    if (days == 1) {
        snprintf(buf + n, size - n, " учора");
    } else if (days > 1) {
        snprintf(buf + n, size - n, " %02u.%02u", static_cast<unsigned>(a.tm_mday % 100),
                 static_cast<unsigned>((a.tm_mon + 1) % 100));
    }
}

// Кінець доби у графіку — "24:00", а не "00:00"
static void sched_hhmm(int64_t ts, char *buf, size_t size)
{
    fmt_hhmm(ts, buf, size);
    if (!strcmp(buf, "00:00")) {
        snprintf(buf, size, "24:00");
    }
}

// «🔴 13:01 — світло вимкнули»; часу не знаємо — «🔴 Світло вимкнули»
static void append_title(int64_t ts, const char *mark, const char *timed, const char *untimed)
{
    char at[32];
    clock_text(ts, at, sizeof(at));
    if (at[0]) {
        append(s_msg, sizeof(s_msg), "%s <b>%s — %s</b>", mark, at, timed);
    } else {
        append(s_msg, sizeof(s_msg), "%s <b>%s</b>", mark, untimed);
    }
}

// «Світло було 5 год 20 хв (з 07:41).» / «Не було 9 год 24 хв (з 13:01).»; невідомо — рядка немає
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
    if (sec < 60 && !strcmp(what, "Не було")) {
        append(s_msg, sizeof(s_msg), "\nЗникало менш ніж на хвилину.");
        return;
    }
    char d[48];
    char at[32];
    fmt_duration(sec, d, sizeof(d));
    clock_text(from, at, sizeof(at));
    append(s_msg, sizeof(s_msg), "\n%s %s", what, d);
    if (at[0]) {
        append(s_msg, sizeof(s_msg), " (з %s)", at);
    }
    append(s_msg, sizeof(s_msg), ".");
}

// Після вимкнення: чи за графіком і коли чекати на світло
static void append_off_forecast(int64_t off_ts)
{
    if (schedule_emergency()) {
        append(s_msg, sizeof(s_msg), "\nЗараз %s відключення, графік не діє.", emerg_name(schedule_emergency()));
        return;
    }
    const SchedVerdict v = schedule_classify(off_ts);
    char b[16];
    switch (v.kind) {
    case SchedKind::Planned:
    case SchedKind::Possible: {
        const char *how = v.kind == SchedKind::Planned ? "За графіком" : "За графіком у цей час могли вимкнути";
        if (v.until_ts > 0) {
            sched_hhmm(v.until_ts, b, sizeof(b));
            const bool past = v.until_ts <= static_cast<int64_t>(time(nullptr));   // пишемо із запізненням
            append(s_msg, sizeof(s_msg), "\n%s, %s увімкнути о %s.", how, past ? "мали" : "мають", b);
        } else if (v.known_ts > 0) {
            sched_hhmm(v.known_ts, b, sizeof(b));
            append(s_msg, sizeof(s_msg), "\n%s, щонайменше до %s.", how, b);
        } else {
            append(s_msg, sizeof(s_msg), "\n%s.", how);
        }
        break;
    }
    case SchedKind::Unplanned: {
        int64_t start = 0;
        int64_t end = 0;
        if (schedule_next_off(off_ts, &start, &end)) {
            char dw[24];
            day_word(start, dw, sizeof(dw));
            fmt_hhmm(start, b, sizeof(b));
            append(s_msg, sizeof(s_msg), "\nНе за графіком: мало бути до %s%s%s.", b, strcmp(dw, "сьогодні") ? " " : "",
                   strcmp(dw, "сьогодні") ? dw : "");
        } else {
            append(s_msg, sizeof(s_msg), "\nНе за графіком.");
        }
        break;
    }
    case SchedKind::NoGroup:
    case SchedKind::Unknown:
        break;   // нема чого сказати — мовчимо
    }
}

// Коли чекати на наступне вимкнення: «Наступне вимкнення — завтра о 07:00 (до 11:00).»
static void append_next_off(int64_t from_ts)
{
    if (schedule_emergency()) {
        append(s_msg, sizeof(s_msg), "\nЩе діють %s відключення — можуть знову вимкнути.", emerg_name(schedule_emergency()));
        return;
    }
    int64_t until = 0;
    char a[16];
    char b[16];
    if (schedule_in_off_block(from_ts, &until) && until - from_ts > cfg::kSchedToleranceSec) {
        sched_hhmm(until, a, sizeof(a));
        append(s_msg, sizeof(s_msg), "\nЗа графіком мали дати о %s, тож можуть знову вимкнути.", a);
        return;
    }
    int64_t start = 0;
    int64_t end = 0;
    if (!schedule_next_off(from_ts, &start, &end)) {
        return;
    }
    char dw[24];
    day_word(start, dw, sizeof(dw));
    fmt_hhmm(start, a, sizeof(a));
    const bool today = !strcmp(dw, "сьогодні");
    append(s_msg, sizeof(s_msg), "\nНаступне вимкнення — %s%sо %s", today ? "" : dw, today ? "" : " ", a);
    if (end > 0) {
        sched_hhmm(end, b, sizeof(b));
        append(s_msg, sizeof(s_msg), " (до %s)", b);
    }
    append(s_msg, sizeof(s_msg), ".");
}

// «Дали на 25 хв пізніше, ніж за графіком.» — лише якщо різниця помітна
static void append_restore_verdict(int64_t off_ts, int64_t on_ts)
{
    if (schedule_emergency()) {
        return;
    }
    const RestoreVerdict v = schedule_classify_restore(off_ts, on_ts);
    char d[48];
    fmt_duration(v.diff_s / 60 * 60, d, sizeof(d));   // 22:25:40 за годинником — це 25 хв, а не 26
    if (v.kind == RestoreKind::OnTime) {
        append(s_msg, sizeof(s_msg), "\nУвімкнули за графіком.");
    } else if (v.kind == RestoreKind::Late) {
        append(s_msg, sizeof(s_msg), "\nДали на %s пізніше, ніж за графіком.", d);
    }   // раніше графіка — скаже append_next_off(): «мали дати о 22:00, тож можуть знову вимкнути»
}

static bool older_than(int64_t ts, int64_t sec)
{
    return ts > 0 && time_is_synced() && static_cast<int64_t>(time(nullptr)) - ts > sec;
}

// Чому сповіщення про світло не пішло протягом хвилини (cfg::kTgLateSec)
enum class Why : uint8_t { None, Wifi, Inet, Unknown };
static int64_t s_no_ip_us = -1;         // коли востаннє не було Wi-Fi (esp_timer)
static Why s_skipped_why = Why::None;   // чому не пішло «світло вимкнули», замість якого пишемо «світло є»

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

static void append_state(const PowerState &st, bool two_lines);

static void build_event_text(const TgEvent &ev)
{
    char t1[32];
    char t2[96];
    s_msg[0] = '\0';
    int64_t ts = time_resolve(ev.ts, ev.mono_us);

    switch (ev.type) {
    case TgEventType::PowerOff:
        append_title(ts, "🔴", "світло вимкнули", "Світло вимкнули");
        append_was("Світло було", ev.off_ts, ev.off_mono_us, ev.ts, ev.mono_us);
        append_why(late_why(ev));
        if (still_so(ev)) {
            append_off_forecast(ts);
        }
        break;

    case TgEventType::PowerOn:
        append_title(ts, "🟢", "світло є!", "Світло є!");
        if (ev.lost_boot_mono_us >= 0) {
            fmt_duration((ev.mono_us - ev.lost_boot_mono_us) / 1000000, t2, sizeof(t2));
            append(s_msg, sizeof(s_msg), "\nНе було щонайменше %s, коли вимкнули — невідомо.", t2);
        } else {
            append_was("Не було", ev.off_ts, ev.off_mono_us, ev.ts, ev.mono_us);
        }
        append_why(late_why(ev) != Why::None ? late_why(ev) : s_skipped_why);
        if (still_so(ev)) {
            append_restore_verdict(time_resolve(ev.off_ts, ev.off_mono_us), ts);
            append_next_off(static_cast<int64_t>(time(nullptr)));
        }
        break;

    case TgEventType::BatteryDead:
        append_title(ts, "🟢", "світло є!", "Світло є!");
        append_was("Не було", ev.off_ts, -1, ev.ts, ev.mono_us);
        if (ev.off_ts <= 0) {
            append(s_msg, sizeof(s_msg), "\nСкільки не було — невідомо.");
        }
        if (ev.was_unpowered) {
            append(s_msg, sizeof(s_msg), "\n🔋 Акумулятор розрядився");
        } else {
            append_why(late_why(ev));
        }
        if (still_so(ev)) {
            append_restore_verdict(ev.off_ts, ts);
            append_next_off(static_cast<int64_t>(time(nullptr)));
        }
        break;

    case TgEventType::Reminder: {
        // Хвилини рахуємо в момент надсилання — повідомлення могло трохи почекати в черзі
        int64_t left = ev.sched_start - static_cast<int64_t>(time(nullptr));
        fmt_duration(left > 60 ? left : 60, t2, sizeof(t2));
        fmt_hhmm(ev.sched_start, t1, sizeof(t1));
        append(s_msg, sizeof(s_msg), "⏰ <b>За %s %s світло</b>\nЗа графіком — з %s", t2,
               ev.sched_possible ? "можуть вимкнути" : "вимкнуть", t1);
        if (ev.sched_end > 0) {
            sched_hhmm(ev.sched_end, t1, sizeof(t1));
            append(s_msg, sizeof(s_msg), " до %s", t1);
        }
        append(s_msg, sizeof(s_msg), ".");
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
        char old[256];
        if (ev.sched_flags & kSchedChangeToday) {
            append(s_msg, sizeof(s_msg), "🔄 <b>Графік на сьогодні змінили</b>, черга %s", ev.sched_group);
            append_day("Тепер без світла", "Тепер відключень немає.", 0);
            if (schedule_old_day_text(0, old, sizeof(old))) {
                append(s_msg, sizeof(s_msg), "\nБуло: %s.", old);
            }
        }
        if (ev.sched_flags & (kSchedChangeTomorrow | kSchedNewTomorrow)) {
            append(s_msg, sizeof(s_msg), "%s📅 <b>%s</b>, черга %s", s_msg[0] ? "\n\n" : "",
                   (ev.sched_flags & kSchedNewTomorrow) ? "Графік на завтра" : "Графік на завтра змінили", ev.sched_group);
            append_day("Без світла", "Відключень немає.", 1);
            if ((ev.sched_flags & kSchedChangeTomorrow) && schedule_old_day_text(1, old, sizeof(old))) {
                append(s_msg, sizeof(s_msg), "\nБуло: %s.", old);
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
               "⚠️ <b>Платі бракує пам'яті</b>\nВільно %u з %u КБ. Якщо повториться — перезавантажте: /reboot",
               (unsigned)((ev.mem_total - ev.mem_used) / 1024), (unsigned)(ev.mem_total / 1024));
        break;

    case TgEventType::Startup: {
        const esp_reset_reason_t why = esp_reset_reason();
        const bool crash = why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT || why == ESP_RST_WDT;
        append(s_msg, sizeof(s_msg), "%s\n", crash ? "⚠️ Плата зависла й перезапустилася" : "👋 Я на зв'язку");
        PowerState st;
        state_get_power(&st);
        if (power_state_age_s(st) < 60) {   // щойно ввімкнули плату — відколи є світло, ми не бачили
            append(s_msg, sizeof(s_msg), st.power_on ? "🟢 Світло є." : "🔴 Світла немає, працюю від акумулятора.");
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
    if (ev.type != TgEventType::PowerOff || ev.sent_mask || uxQueueMessagesWaiting(s_queue) > 0) {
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
    if (ev.type == TgEventType::Reminder && static_cast<int64_t>(time(nullptr)) >= ev.sched_start) {
        ESP_LOGW(TAG, "Попередження про відключення застаріло (не встигли надіслати) — пропущено");
        return true;
    }
    if ((ev.type == TgEventType::SchedDaily || ev.type == TgEventType::SchedUpdate) &&
        ev.sched_start != today_midnight()) {
        ESP_LOGW(TAG, "Повідомлення про графік за минулу добу — пропущено");
        return true;
    }
    // Інтернету не було, а світло вже дали: вистачить одного повідомлення «світло є, не було …»
    TgEvent next;
    if (ev.type == TgEventType::PowerOff && !ev.sent_mask && xQueuePeek(s_queue, &next, 0) == pdTRUE &&
        next.type == TgEventType::PowerOn) {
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
// Адмін-команди (/queue, /region, /reboot, /pause) — лише власник і з PIN-кодом
enum class Cmd : uint8_t {
    None, Question, Help, Info, Status, PowerInfo, Clear, Denied, Unknown,
    Queue, Reboot, Cancel, OwnerOnly, Pin, QueuePick, Pause, Resume, Region,
};

static char s_bot_name[40];   // username бота (getMe) — щоб у групі не відповідати на /cmd@ІншийБот

struct Incoming {
    Cmd cmd;
    bool from_owner;
    bool in_group;
    bool sender_owner;
    char chat_id[cfg::kChatIdMaxLen + 1];
    char name[80];
    int64_t msg_id;
    char arg[16];      // PIN або вибрана черга
    char cb_id[48];    // id callback_query (натискання кнопки)
};

// Команда, що чекає на PIN-код
enum class PendKind : uint8_t { None, Queue, Reboot, Pause, Region };
struct Pending {
    PendKind kind;
    char chat_id[cfg::kChatIdMaxLen + 1];
    char group[8];
    uint32_t minutes;   // Pause: тривалість, 0 — до /resume
    char region[kSchedRegionLen];   // Region: нове розташування
    int64_t expires_ms;
};
static Pending s_pend;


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

// in_group — повідомлення з групи; sender_owner — його надіслав власник
static Cmd parse_cmd(const char *text, bool in_group, bool sender_owner)
{
    if (is_light_question(text, in_group)) {
        return Cmd::Question;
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
    if (!strcmp(cmd, "/clear_data")) return in_group && !sender_owner ? Cmd::Denied : Cmd::Clear;
    if (!strcmp(cmd, "/queue")) return sender_owner ? Cmd::Queue : Cmd::OwnerOnly;
    if (!strcmp(cmd, "/reboot")) return sender_owner ? Cmd::Reboot : Cmd::OwnerOnly;
    if (!strcmp(cmd, "/cancel")) return sender_owner ? Cmd::Cancel : Cmd::None;
    if (!strcmp(cmd, "/pause")) return sender_owner ? Cmd::Pause : Cmd::OwnerOnly;
    if (!strcmp(cmd, "/region")) return sender_owner ? Cmd::Region : Cmd::OwnerOnly;
    if (!strcmp(cmd, "/resume")) return sender_owner ? Cmd::Resume : Cmd::OwnerOnly;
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
        const cJSON *fid = cJSON_GetObjectItemCaseSensitive(from, "id");
        bool sender_owner = cJSON_IsNumber(fid) && static_cast<long long>(fid->valuedouble) == owner;
        char chat_str[cfg::kChatIdMaxLen + 1];
        snprintf(chat_str, sizeof(chat_str), "%lld", chat_id);
        const char *t = text->valuestring;
        // Команда чекала, поки не було інтернету, — відповідь уже нікому не потрібна
        const cJSON *date = cJSON_GetObjectItemCaseSensitive(msg, "date");
        if (!cb && cJSON_IsNumber(date) &&
            static_cast<int64_t>(time(nullptr)) - static_cast<int64_t>(date->valuedouble) > cfg::kTgCmdMaxAgeSec) {
            continue;
        }
        Cmd cmd;
        if (cb) {
            cmd = Cmd::QueuePick;   // дані кнопки: "q:6.2" або "q:x" (скасувати)
        } else if (s_pend.kind != PendKind::None && sender_owner && all_digits(t) &&
                   !strcmp(s_pend.chat_id, chat_str)) {
            cmd = Cmd::Pin;         // відповідь на запит PIN-коду
        } else {
            cmd = parse_cmd(t, from_group, sender_owner);
        }
        if (cmd == Cmd::None) {
            continue;
        }
        Incoming &in = out[count++];
        memset(&in, 0, sizeof(in));
        in.cmd = cmd;
        in.from_owner = from_owner;
        in.in_group = from_group;
        in.sender_owner = sender_owner;
        copy_str(in.chat_id, sizeof(in.chat_id), chat_str);
        const cJSON *mid = cJSON_GetObjectItemCaseSensitive(msg, "message_id");
        in.msg_id = cJSON_IsNumber(mid) ? static_cast<int64_t>(mid->valuedouble) : 0;
        if (cmd == Cmd::Pin || cmd == Cmd::QueuePick) {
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

// «Світло є, вже 3 год 15 хв (з 12:05)» / «Світла немає, вже 2 год (з 13:01)»
static void append_state(const PowerState &st, bool two_lines)
{
    char d[64];
    char at[32];
    const bool known = power_fmt_state_duration(st, d, sizeof(d));
    clock_text(st.power_on ? time_resolve(st.since_ts, st.since_mono_us) : time_resolve(st.stats.off_ts, st.off_mono_us),
               at, sizeof(at));
    append(s_msg, sizeof(s_msg), "%s <b>%s</b>", st.power_on ? "🟢" : "🔴", st.power_on ? "Світло є" : "Світла немає");
    if (known && at[0] && power_state_age_s(st) < 60) {
        append(s_msg, sizeof(s_msg), "%s%s о %s.", two_lines ? "\nЩойно " : ", щойно ", st.power_on ? "дали," : "вимкнули,", at);
        return;
    }
    append(s_msg, sizeof(s_msg), "%s%s", two_lines ? "\nВже " : ", вже ", d);
    if (known && at[0]) {
        append(s_msg, sizeof(s_msg), " (з %s)", at);
    }
    append(s_msg, sizeof(s_msg), ".");
}

static void build_question_reply()
{
    PowerState st;
    state_get_power(&st);
    s_msg[0] = '\0';
    append_state(st, true);
    const int64_t now = time_is_synced() ? static_cast<int64_t>(time(nullptr)) : 0;
    if (st.power_on) {
        append_next_off(now);
    } else {
        append_off_forecast(time_resolve(st.stats.off_ts, st.off_mono_us));
    }
}

// /status — чи все гаразд із платою
static void build_status_reply()
{
    char t[48];
    s_msg[0] = '\0';
    fmt_duration(esp_timer_get_time() / 1000000, t, sizeof(t));
    append(s_msg, sizeof(s_msg), "📟 <b>Плата працює %s</b>\n", t);
    if (pause_active()) {
        char u[48];
        pause_until_text(s_pause_until.load(), u, sizeof(u));
        append(s_msg, sizeof(s_msg), "Сповіщення на паузі %s\n", u);
    }
    const int rssi = net_get_rssi();
    append(s_msg, sizeof(s_msg), "Wi-Fi: %s сигнал (%d dBm)\n",
           rssi >= -60 ? "сильний" : rssi >= -72 ? "нормальний" : "слабкий", rssi);
    PingInfo pi;
    ping_get_info(&pi);
    if (!pi.enabled) {
        append(s_msg, sizeof(s_msg), "Cloudflare: не налаштовано\n");
    } else if (pi.last_try_mono_us >= 0 && !pi.last_ok) {
        append(s_msg, sizeof(s_msg), "Cloudflare: помилка — %s\n", pi.error);
    } else if (pi.last_ok_mono_us >= 0) {
        fmt_duration((esp_timer_get_time() - pi.last_ok_mono_us) / 1000000, t, sizeof(t));
        append(s_msg, sizeof(s_msg), "Cloudflare: на зв'язку, %s тому\n", t);
    } else {
        append(s_msg, sizeof(s_msg), "Cloudflare: ще не відповідав\n");
    }
    const size_t total = heap_caps_get_total_size(MALLOC_CAP_8BIT);
    const size_t free_b = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    append(s_msg, sizeof(s_msg), "Пам'ять: вільно %u з %u КБ (блок %u, мінімум %u)\n", (unsigned)(free_b / 1024),
           (unsigned)(total / 1024), (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024),
           (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT) / 1024));
    fmt_hhmm(time_is_synced() ? static_cast<int64_t>(time(nullptr)) : 0, t, sizeof(t));
    append(s_msg, sizeof(s_msg), "Годинник: %s, час %s", t, time_dst_active() == 1 ? "літній" : "зимовий");
}

// /powerinfo — світло, статистика, графік
static void build_powerinfo_reply()
{
    PowerState st;
    state_get_power(&st);
    char d[48];
    s_msg[0] = '\0';
    append_state(st, false);
    if (st.stats.outage_cnt == 0) {
        append(s_msg, sizeof(s_msg), "\n\nВідключень ще не було");
    } else {
        append(s_msg, sizeof(s_msg), "\n\nВідключень усього: %u", (unsigned)st.stats.outage_cnt);
    }
    if (st.stats.last_out_s) {
        fmt_duration(st.stats.last_out_s, d, sizeof(d));
        append(s_msg, sizeof(s_msg), "\nОстаннє тривало %s", d);
    }
    if (pause_active()) {
        append(s_msg, sizeof(s_msg), "\nНа паузі відключення не рахую");
    }
    SchedInfo si;
    schedule_get_info(&si);
    if (schedule_emergency()) {
        append(s_msg, sizeof(s_msg), "\n\n⚡ Діють %s відключення, графік може не збігатися", emerg_name(schedule_emergency()));
    }
    if (si.group[0]) {
        append(s_msg, sizeof(s_msg), "\n\n<b>Графік</b>, черга %s", si.group);
        append_day("Сьогодні без світла", "Сьогодні відключень немає.", 0);
        append_day("Завтра без світла", "Завтра відключень немає.", 1);
    } else {
        append(s_msg, sizeof(s_msg), "\n\nЧергу не вибрано, тож графіка не знаю: /queue");
    }
}

// ---------------------------------------------------------------------------
// /queue і /reboot з PIN-кодом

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

// Прибрати повідомлення з PIN-кодом із чату (у групі — якщо бот адмін)
static void delete_message(const char *chat_id, int64_t msg_id)
{
    cJSON *r = cJSON_CreateObject();
    if (r) {
        cJSON_AddStringToObject(r, "chat_id", chat_id);
        cJSON_AddNumberToObject(r, "message_id", static_cast<double>(msg_id));
    }
    post_json("deleteMessage", r);
}

// Кнопки черг 1.1 … 6.2 (поточна позначена ✅) і «Скасувати»
static void add_btn(cJSON *row, const char *text, const char *data)
{
    cJSON *btn = cJSON_CreateObject();
    cJSON_AddStringToObject(btn, "text", text);
    cJSON_AddStringToObject(btn, "callback_data", data);
    cJSON_AddItemToArray(row, btn);
}

// Кнопки черг. Київ (60 черг) — у два кроки: десяток, потім черга (економія буфера)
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

// Що не виконано — для повідомлень «…, причина: …»
static const char *pend_fail_text(PendKind k)
{
    return k == PendKind::Reboot   ? "Плата не перезавантажена"
           : k == PendKind::Pause  ? "Пауза не ввімкнена"
           : k == PendKind::Region ? "Розташування не змінене"
                                   : "Черга не змінена";
}

// Власнику і в групу (повідомлення про паузу)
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

static void pause_until_text(int64_t u, char *buf, size_t size)
{
    if (u == kPauseForever) {
        snprintf(buf, size, "до /resume");
        return;
    }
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

// Зняти паузу: by_owner — командою, інакше — минув час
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
        {"12 год", "p:720"}, {"24 год", "p:1440"}, {"До /resume", "p:0"}, {"Скасувати", "p:x"},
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

// Чи можна зараз просити PIN; якщо ні — текст відповіді вже в s_msg
static bool pin_ready(PendKind)
{
    uint32_t left = 0;
    if (!auth_has_pin()) {
        snprintf(s_msg, sizeof(s_msg),
                 "Спершу задайте PIN-код: веб-інтерфейс → «Безпека» → «PIN-код для Telegram».");
        return false;
    }
    if (auth_pin_locked(&left)) {
        s_msg[0] = '\0';   // після 3 невірних PIN-кодів адмін-команди мовчки ігноруються
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Захист від спаму звичайними командами (адмін-команди власника не рахуються і працюють)
static int64_t s_spam_ts[cfg::kTgSpamLimit + 1];   // моменти останніх команд, мс
static int s_spam_n = 0;
static int64_t s_spam_until_ms = 0;

static bool is_admin(const Incoming &in)
{
    if (!in.sender_owner) {
        return false;
    }
    switch (in.cmd) {
    case Cmd::Queue: case Cmd::Reboot: case Cmd::Pause: case Cmd::Resume: case Cmd::Region:
    case Cmd::Cancel: case Cmd::Pin: case Cmd::QueuePick:
        return true;
    default:
        return false;
    }
}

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

// Запит PIN-коду (force_reply — щоб бот бачив відповідь і в групі)
static void ask_pin(const Incoming &in, PendKind kind, const char *group, const char *what)
{
    s_pend.kind = kind;
    copy_str(s_pend.chat_id, sizeof(s_pend.chat_id), in.chat_id);
    copy_str(s_pend.group, sizeof(s_pend.group), group);
    s_pend.expires_ms = mono_ms() + static_cast<int64_t>(cfg::kTgPinTtlSec) * 1000;
    snprintf(s_msg, sizeof(s_msg),
             "🔐 %s\nНадішліть PIN-код у відповідь на це повідомлення, є %u хв. Передумали — /cancel",
             what, (unsigned)(cfg::kTgPinTtlSec / 60));
    cJSON *m = cJSON_CreateObject();
    if (m) {
        cJSON_AddTrueToObject(m, "force_reply");
        cJSON_AddStringToObject(m, "input_field_placeholder", "PIN-код");
        cJSON_AddBoolToObject(m, "selective", in.cb_id[0] == '\0');   // у групі — лише автору команди
    }
    send_text(in.chat_id, s_msg, m, in.cb_id[0] ? 0 : in.msg_id);
}

static void handle_pause_pick(const Incoming &in)
{
    if (!in.sender_owner) {
        answer_callback(in.cb_id, "🔒 Поставити бота на паузу може лише власник", true);
        return;
    }
    const char *v = in.arg + 2;   // після "p:"
    if (!strcmp(v, "x")) {
        s_pend.kind = PendKind::None;
        answer_callback(in.cb_id, "Скасовано", false);
        return;
    }
    char *end = nullptr;
    unsigned long min = strtoul(v, &end, 10);
    if (*end || min > 7 * 24 * 60) {
        answer_callback(in.cb_id, nullptr, false);
        return;
    }
    answer_callback(in.cb_id, nullptr, false);
    if (!pin_ready(PendKind::Pause)) {
        if (s_msg[0]) {
            send_text(in.chat_id, s_msg);
        }
        return;
    }
    char what[96];
    if (min) {
        snprintf(what, sizeof(what), "Пауза бота на <b>%lu год</b>", min / 60);
    } else {
        snprintf(what, sizeof(what), "Пауза бота <b>до /resume</b>");
    }
    ask_pin(in, PendKind::Pause, "", what);
    s_pend.minutes = static_cast<uint32_t>(min);
}

// /region: кнопки «Київ» / «Київська область» (поточне — з ✅)
static cJSON *region_keyboard(const char *cur)
{
    cJSON *m = cJSON_CreateObject();
    cJSON *rows = cJSON_AddArrayToObject(m, "inline_keyboard");
    cJSON *row = cJSON_CreateArray();
    cJSON_AddItemToArray(rows, row);
    add_btn(row, strcmp(cur, "kyiv") ? "Київ" : "✅ Київ", "g:kyiv");
    add_btn(row, strcmp(cur, "kyiv-region") ? "Київська область" : "✅ Київська область", "g:kyiv-region");
    row = cJSON_CreateArray();
    cJSON_AddItemToArray(rows, row);
    add_btn(row, "Скасувати", "g:x");
    return m;
}

static void handle_region_pick(const Incoming &in)
{
    if (!in.sender_owner) {
        answer_callback(in.cb_id, "🔒 Змінити розташування може лише власник", true);
        return;
    }
    const char *r = in.arg + 2;   // після "g:"
    if (!strcmp(r, "x")) {
        s_pend.kind = PendKind::None;
        answer_callback(in.cb_id, "Скасовано", false);
        return;
    }
    if (!schedule_region_valid(r)) {
        answer_callback(in.cb_id, nullptr, false);
        return;
    }
    SchedInfo si;
    schedule_get_info(&si);
    if (!strcmp(si.region, r)) {
        answer_callback(in.cb_id, "Це вже поточне розташування", false);
        return;
    }
    answer_callback(in.cb_id, nullptr, false);
    if (!pin_ready(PendKind::Region)) {
        if (s_msg[0]) {
            send_text(in.chat_id, s_msg);
        }
        return;
    }
    char what[128];
    snprintf(what, sizeof(what), "Зміна розташування: %s → <b>%s</b>",
             si.region[0] ? schedule_region_name(si.region) : "синхронізацію вимкнено", schedule_region_name(r));
    ask_pin(in, PendKind::Region, "", what);
    copy_str(s_pend.region, sizeof(s_pend.region), r);
}

static void handle_queue_pick(const Incoming &in)
{
    if (!strncmp(in.arg, "g:", 2)) {
        handle_region_pick(in);
        return;
    }
    if (!strncmp(in.arg, "p:", 2)) {
        handle_pause_pick(in);
        return;
    }
    if (!strncmp(in.arg, "r:", 2)) {   // Київ: вибрано десяток черг
        if (!in.sender_owner) {
            answer_callback(in.cb_id, "🔒 Змінити чергу може лише власник", true);
            return;
        }
        answer_callback(in.cb_id, nullptr, false);
        SchedInfo si;
        schedule_get_info(&si);
        int from = atoi(in.arg + 2);
        if (strcmp(si.region, "kyiv") != 0 || from < 1 || from > 51) {
            return;
        }
        snprintf(s_msg, sizeof(s_msg), "🗓 Київ, черги %d.1–%d.1:", from, from + 9);
        send_text(in.chat_id, s_msg, queue_keyboard(si.region, si.group, from));
        return;
    }
    if (!in.sender_owner) {
        answer_callback(in.cb_id, "🔒 Змінити чергу може лише власник", true);
        return;
    }
    const char *g = in.arg + 2;   // після "q:"
    if (strncmp(in.arg, "q:", 2) != 0 || !strcmp(g, "x")) {
        s_pend.kind = PendKind::None;
        answer_callback(in.cb_id, "Скасовано", false);
        return;
    }
    if (!schedule_group_valid(g)) {
        answer_callback(in.cb_id, nullptr, false);
        return;
    }
    SchedInfo si;
    schedule_get_info(&si);
    if (!strcmp(si.group, g)) {
        answer_callback(in.cb_id, "Це вже поточна черга", false);
        return;
    }
    answer_callback(in.cb_id, nullptr, false);
    if (!pin_ready(PendKind::Queue)) {
        if (s_msg[0]) {
            send_text(in.chat_id, s_msg);
        }
        return;
    }
    char what[96];
    snprintf(what, sizeof(what), "Зміна черги: %s → <b>%s</b>", si.group[0] ? si.group : "—", g);
    ask_pin(in, PendKind::Queue, g, what);
}

static void handle_pin(const Incoming &in)
{
    delete_message(in.chat_id, in.msg_id);
    Pending p = s_pend;
    if (mono_ms() > p.expires_ms) {
        s_pend.kind = PendKind::None;
        snprintf(s_msg, sizeof(s_msg), "⌛ %s: не дочекався PIN-коду. Спробуйте ще раз.",
                 pend_fail_text(p.kind));
        send_text(in.chat_id, s_msg);
        return;
    }
    int left = 0;
    uint32_t lock_s = 0;
    bool just_locked = false;
    AuthResult r = auth_check_pin(in.arg, &left, &lock_s, &just_locked);
    if (r == AuthResult::Wrong) {
        snprintf(s_msg, sizeof(s_msg), "❌ PIN-код не підходить, залишилося спроб: %d. Передумали — /cancel", left);
        send_text(in.chat_id, s_msg);
        return;
    }
    s_pend.kind = PendKind::None;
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
    if (p.kind == PendKind::Region) {
        if (schedule_set_region(p.region) != ESP_OK) {
            send_text(in.chat_id, "⚠️ Не вийшло зберегти. Спробуйте ще раз.");
            return;
        }
        SchedInfo si;
        schedule_get_info(&si);
        if (si.group[0]) {
            snprintf(s_msg, sizeof(s_msg), "✅ %s, черга %s\nЯкщо черга інша — /queue", schedule_region_name(si.region), si.group);
        } else {
            snprintf(s_msg, sizeof(s_msg), "✅ %s\nТепер виберіть свою чергу: /queue", schedule_region_name(si.region));
        }
        send_text(in.chat_id, s_msg);
        return;
    }
    if (p.kind == PendKind::Pause) {
        if (p.minutes && !time_is_synced()) {
            send_text(in.chat_id, "⚠️ Ще не знаю точного часу. Спробуйте за хвилину.");
            return;
        }
        int64_t until = p.minutes ? static_cast<int64_t>(time(nullptr)) + static_cast<int64_t>(p.minutes) * 60
                                  : kPauseForever;
        set_pause(until);
        char u[48];
        pause_until_text(until, u, sizeof(u));
        ESP_LOGW(TAG, "Пауза з Telegram: %s", u);
        snprintf(s_msg, sizeof(s_msg),
                 "⏸ <b>Мовчу %s</b>\nПро світло поки не писатиму, але на запитання відповім. "
                 "Зняти паузу — /resume.",
                 u);
        broadcast(s_msg);
        return;
    }
    if (p.kind == PendKind::Reboot) {
        ESP_LOGW(TAG, "Перезавантаження з Telegram");
        send_text(in.chat_id, "🔄 Перезапускаюся, повернуся за хвилину.");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    if (schedule_set_group(p.group) != ESP_OK) {
        send_text(in.chat_id, "⚠️ Не вийшло зберегти. Спробуйте ще раз.");
        return;
    }
    snprintf(s_msg, sizeof(s_msg), "✅ Ваша черга тепер %s\nГрафік буде за кілька секунд: /powerinfo", p.group);
    send_text(in.chat_id, s_msg);
}

static void handle_incoming(const Incoming &in)
{
    s_msg[0] = '\0';
    bool admin = is_admin(in);
    if (in.cmd == Cmd::Question && in.in_group) {
        // Коли зникає світло, питають усі одразу — вистачить однієї відповіді на групу
        static int64_t s_last_ms = -static_cast<int64_t>(cfg::kTgQuestionGapMs);
        if (mono_ms() - s_last_ms < static_cast<int64_t>(cfg::kTgQuestionGapMs)) {
            return;
        }
        s_last_ms = mono_ms();
    } else if (!admin && !in.from_owner && spam_blocked(in.chat_id)) {
        return;   // захист від спаму: звичайні команди ігноруємо
    }
    s_msg[0] = '\0';
    if (admin && in.cmd != Cmd::Cancel && auth_pin_locked(nullptr)) {
        if (in.cb_id[0]) {
            answer_callback(in.cb_id, nullptr, false);
        }
        return;   // після 3 невірних PIN-кодів адмін-команди мовчки ігноруються
    }
    // Без заданого PIN-коду адмін-команди не працюють
    if (admin && !auth_has_pin() &&
        (in.cmd == Cmd::Queue || in.cmd == Cmd::Region || in.cmd == Cmd::Pause || in.cmd == Cmd::Reboot ||
         in.cmd == Cmd::Resume)) {
        PendKind k = in.cmd == Cmd::Queue ? PendKind::Queue : in.cmd == Cmd::Region ? PendKind::Region
                   : in.cmd == Cmd::Pause ? PendKind::Pause : PendKind::Reboot;
        if (in.cmd == Cmd::Resume) {
            snprintf(s_msg, sizeof(s_msg),
                     "Спершу задайте PIN-код: веб-інтерфейс → «Безпека». Або команда resume у Serial Monitor.");
        } else {
            pin_ready(k);
        }
        send_text(in.chat_id, s_msg);
        return;
    }
    switch (in.cmd) {
    case Cmd::QueuePick:
        handle_queue_pick(in);
        return;
    case Cmd::Pin:
        handle_pin(in);
        return;
    case Cmd::Queue: {
        SchedInfo si;
        schedule_get_info(&si);
        if (!si.region[0]) {
            snprintf(s_msg, sizeof(s_msg),
                     "Графіки вимкнено. Щоб увімкнути, виберіть, де ви: /region");
            break;
        }
        snprintf(s_msg, sizeof(s_msg), "%s, черга зараз: <b>%s</b>\nВиберіть свою:",
                 schedule_region_name(si.region), si.group[0] ? si.group : "не задана");
        send_text(in.chat_id, s_msg, queue_keyboard(si.region, si.group, 0));
        return;
    }
    case Cmd::Region: {
        SchedInfo si;
        schedule_get_info(&si);
        snprintf(s_msg, sizeof(s_msg), "Зараз: <b>%s</b>\nДе ви?",
                 si.region[0] ? schedule_region_name(si.region) : "графіки вимкнено");
        send_text(in.chat_id, s_msg, region_keyboard(si.region));
        return;
    }
    case Cmd::Pause: {
        int64_t u = s_pause_until.load();
        char cur[96] = "";
        if (pause_active()) {
            char t[48];
            pause_until_text(u, t, sizeof(t));
            snprintf(cur, sizeof(cur), "Я вже на паузі %s.\n", t);
        }
        snprintf(s_msg, sizeof(s_msg),
                 "⏸ %sНа скільки замовкнути?",
                 cur);
        send_text(in.chat_id, s_msg, pause_keyboard());
        return;
    }
    case Cmd::Resume:
        if (!pause_active()) {
            snprintf(s_msg, sizeof(s_msg), "Я й так не на паузі");
            break;
        }
        end_pause(true);
        return;
    case Cmd::Reboot:
        if (pin_ready(PendKind::Reboot)) {
            ask_pin(in, PendKind::Reboot, "", "Перезавантаження плати");
            return;
        }
        break;
    case Cmd::Cancel:
        if (s_pend.kind != PendKind::None) {
            snprintf(s_msg, sizeof(s_msg), "Гаразд. %s.", pend_fail_text(s_pend.kind));
        } else {
            snprintf(s_msg, sizeof(s_msg), "Скасовувати нічого");
        }
        s_pend.kind = PendKind::None;
        break;
    case Cmd::OwnerOnly:
        snprintf(s_msg, sizeof(s_msg), "🔒 Це може лише власник");
        break;
    case Cmd::Question:
        build_question_reply();
        break;
    case Cmd::Help:
        snprintf(s_msg, sizeof(s_msg),
                 "👋 Вітаю%s%s! Я пишу, коли вимикають і вмикають світло.\n\n"
                 "Спитайте «Світло?» — скажу, чи є воно зараз.\n\n"
                 "/powerinfo — світло, статистика і графік\n"
                 "/status — чи все гаразд із платою\n"
                 "/info — що я вмію\n\n"
                 "Лише власник, з PIN-кодом:\n"
                 "/queue — змінити чергу\n"
                 "/region — Київ чи область\n"
                 "/pause — помовчати, /resume — знову писати\n"
                 "/reboot — перезапустити плату\n"
                 "/clear_data — очистити статистику (без PIN-коду)",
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
                 "• повідомляю про аварійні та екстрені відключення\n\n"
                 "Команди: /help",
                 cfg::kFwVersion);
        break;
    case Cmd::Status:
        build_status_reply();
        break;
    case Cmd::PowerInfo:
        build_powerinfo_reply();
        break;
    case Cmd::Clear:
        power_monitor_request_clear();
        snprintf(s_msg, sizeof(s_msg), "Статистику очищено");
        break;
    case Cmd::Denied:
        snprintf(s_msg, sizeof(s_msg), "🔒 Це може лише власник");
        break;
    case Cmd::Unknown:
        snprintf(s_msg, sizeof(s_msg), "Не зрозумів. Що я вмію: /help");
        break;
    case Cmd::None:
        return;
    }
    if (s_msg[0]) {
        send_text(in.chat_id, s_msg);
    }
}

static void json_str_field(const char *key, char *out, size_t size);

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
            s_bot_name[0] = '\0';   // токен міг змінитися — username перечитаємо
            idle_logged = false;
            close_client();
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
        ESP_LOGW(TAG, "Бот на паузі (до %s)", pu == kPauseForever ? "/resume" : "заданого часу");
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
