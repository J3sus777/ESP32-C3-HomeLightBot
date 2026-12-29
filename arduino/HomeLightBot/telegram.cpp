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

// Повертає HTTP-статус sendMessage (200 — успіх) або -1 при мережевій помилці.
// markup — кнопки (звільняється тут); reply_to — id повідомлення для відповіді
static int send_text(const char *chat_id, const char *text, cJSON *markup = nullptr, int64_t reply_to = 0)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        cJSON_Delete(markup);
        return -1;
    }
    cJSON_AddStringToObject(root, "chat_id", chat_id);
    cJSON_AddStringToObject(root, "text", text);
    cJSON_AddStringToObject(root, "parse_mode", "HTML");
    cJSON_AddTrueToObject(root, "disable_web_page_preview");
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

static void duration_text(int64_t on_ts, int64_t on_mono, int64_t off_ts, int64_t off_mono, char *buf, size_t size)
{
    int64_t on = time_resolve(on_ts, on_mono);
    int64_t off = time_resolve(off_ts, off_mono);
    if (on > 0 && off > 0) {
        fmt_duration(on - off, buf, size);
    } else if (on_mono >= 0 && off_mono >= 0) {
        fmt_duration((on_mono - off_mono) / 1000000, buf, size);
    } else {
        snprintf(buf, size, "час уточнюється");
    }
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

static void append_line_break()
{
    size_t n = strlen(s_msg);
    if (n > 0 && s_msg[n - 1] != '\n') {
        append(s_msg, sizeof(s_msg), "\n");
    }
}

// "1 год 25 хв" / "40 хв"
static void fmt_hm(int64_t sec, char *buf, size_t size)
{
    int64_t m = (sec + 30) / 60;
    if (m >= 60) {
        if (m % 60) {
            snprintf(buf, size, "%d год %d хв", static_cast<int>(m / 60), static_cast<int>(m % 60));
        } else {
            snprintf(buf, size, "%d год", static_cast<int>(m / 60));
        }
    } else {
        snprintf(buf, size, "%d хв", static_cast<int>(m));
    }
}

// Рядок «світло з'явилося за графіком / із запізненням / раніше»
static void append_restore_verdict(int64_t off_ts, int64_t on_ts)
{
    RestoreVerdict v = schedule_classify_restore(off_ts, on_ts);
    char at[16] = "";
    char hm[32] = "";
    if (v.sched_end > 0) {
        fmt_hhmm(v.sched_end, at, sizeof(at));
    }
    fmt_hm(v.diff_s, hm, sizeof(hm));
    switch (v.kind) {
    case RestoreKind::None:
        return;
    case RestoreKind::OnTime:
        append_line_break();
        append(s_msg, sizeof(s_msg), "🗓 Світло з'явилося <b>ЗА ГРАФІКОМ</b> (черга %s)", v.group);
        break;
    case RestoreKind::Late:
        append_line_break();
        append(s_msg, sizeof(s_msg),
               "⚠️ Світло з'явилося <b>НЕ ЗА ГРАФІКОМ</b> — із запізненням %s (за графіком о %s, черга %s)", hm,
               at, v.group);
        break;
    case RestoreKind::Early:
        append_line_break();
        append(s_msg, sizeof(s_msg), "🗓 Світло з'явилося <b>раніше графіка</b> на %s (за графіком о %s, черга %s)",
               hm, at, v.group);
        break;
    case RestoreKind::Unknown:
        append_line_break();
        append(s_msg, sizeof(s_msg), "❔ Графік черги %s на цей час невідомий", v.group);
        break;
    }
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

// "12.12.2026" для сьогодні + day_offset
static void date_ddmm(int day_offset, char *buf, size_t size)
{
    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    tm.tm_mday += day_offset;
    tm.tm_hour = 12;
    tm.tm_isdst = -1;
    mktime(&tm);
    snprintf(buf, size, "%02u.%02u.%04u", static_cast<unsigned>(tm.tm_mday % 100),
             static_cast<unsigned>((tm.tm_mon + 1) % 100), static_cast<unsigned>((tm.tm_year + 1900) % 10000));
}

// "Сьогодні, 12.12: 🔴 04:00–08:30" / "✅ відключень немає" / "❔ ще не опубліковано"
static void append_day_schedule(const char *label, int day_offset, const char *mark)
{
    char date[16];
    char day[128];
    date_ddmm(day_offset, date, sizeof(date));
    if (!schedule_day_text(day_offset, day, sizeof(day))) {
        append(s_msg, sizeof(s_msg), "\n%s, %s: ❔ ще не опубліковано", label, date);
    } else if (!strcmp(day, "відключень немає")) {
        append(s_msg, sizeof(s_msg), "\n%s, %s: ✅ відключень немає%s", label, date, mark);
    } else {
        append(s_msg, sizeof(s_msg), "\n%s, %s: 🔴 %s%s", label, date, day, mark);
    }
}

// Рядок «за графіком / не за графіком» для сповіщення про відключення
static void append_sched_verdict(int64_t off_ts)
{
    SchedVerdict v = schedule_classify(off_ts);
    // Проміжок за графіком: "з 19:00 до 23:00"; кінець невідомий — до межі відомого графіка
    char until[128] = "";
    char a[16];
    char b[16];
    if (v.from_ts > 0) {
        fmt_hhmm(v.from_ts, a, sizeof(a));
    }
    if (v.until_ts > 0) {
        fmt_hhmm(v.until_ts, b, sizeof(b));
        if (!strcmp(b, "00:00")) {
            strcpy(b, "24:00");   // як у графіку ДТЕК
        }
        if (v.from_ts > 0) {
            snprintf(until, sizeof(until), ", з %s до %s", a, b);
        } else {
            snprintf(until, sizeof(until), ", до %s", b);
        }
    } else if (v.from_ts > 0 && v.known_ts > 0) {
        fmt_hhmm(v.known_ts, b, sizeof(b));
        if (!strcmp(b, "00:00")) {
            strcpy(b, "24:00");
        }
        snprintf(until, sizeof(until), ", з %s до %s, далі графік ще не опубліковано", a, b);
    } else if (v.from_ts > 0) {
        snprintf(until, sizeof(until), ", з %s", a);
    }
    switch (v.kind) {
    case SchedKind::NoGroup:
        break;
    case SchedKind::Planned:
        append(s_msg, sizeof(s_msg), "\n🗓 Відключення <b>ЗА ГРАФІКОМ</b> (черга %s%s)", v.group, until);
        break;
    case SchedKind::Possible:
        append(s_msg, sizeof(s_msg), "\n🗓 <b>Можливе відключення</b> за графіком (черга %s%s)", v.group, until);
        break;
    case SchedKind::Unplanned:
        if (schedule_emergency()) {
            append(s_msg, sizeof(s_msg), "\n🚨 Відключення <b>НЕ ЗА ГРАФІКОМ</b> — ДТЕК оголосив %s відключення",
                   emerg_name(schedule_emergency()));
        } else {
            append(s_msg, sizeof(s_msg), "\n⚠️ Відключення <b>НЕ ЗА ГРАФІКОМ</b> (черга %s)", v.group);
        }
        break;
    case SchedKind::Unknown:
        append(s_msg, sizeof(s_msg), "\n❔ Графік черги %s на цей час невідомий", v.group);
        break;
    }
}

// Рядок про наступне відключення за графіком (після появи світла)
static void append_sched_next(int64_t from_ts)
{
    int64_t start = 0;
    int64_t end = 0;
    if (!schedule_next_off(from_ts, &start, &end)) {
        return;
    }
    char dw[24];   // "сьогодні" — 16 байт UTF-8
    char a[16];
    char b[16];
    day_word(start, dw, sizeof(dw));
    fmt_hhmm(start, a, sizeof(a));
    if (end > 0) {
        fmt_hhmm(end, b, sizeof(b));
        append_line_break();
        append(s_msg, sizeof(s_msg), "🗓 Наступне відключення за графіком: %s %s–%s", dw, a, b);
    } else {
        append_line_break();
        append(s_msg, sizeof(s_msg), "🗓 Наступне відключення за графіком: %s з %s", dw, a);
    }
}

static void build_event_text(const TgEvent &ev)
{
    char t1[24];
    char t2[96];
    s_msg[0] = '\0';
    int64_t ts = time_resolve(ev.ts, ev.mono_us);

    switch (ev.type) {
    case TgEventType::PowerOff:
        fmt_hhmm(ts, t1, sizeof(t1));
        append(s_msg, sizeof(s_msg), "🔴 %s <b>СВІТЛО ВИМКНУЛИ</b>", t1);
        if (ev.deferred) {
            fmt_datetime(ts, t1, sizeof(t1));
            append(s_msg, sizeof(s_msg), "\n\nСвітло вимкнули: %s\n📵 Мережа WiFi була відсутня", t1);
        }
        append_sched_verdict(ts);
        break;

    case TgEventType::PowerOn:
        fmt_hhmm(ts, t1, sizeof(t1));
        if (ev.lost_boot_mono_us >= 0) {
            char d[48];
            fmt_duration((ev.mono_us - ev.lost_boot_mono_us) / 1000000, d, sizeof(d));
            snprintf(t2, sizeof(t2), "невідомо (понад %s)", d);
        } else {
            duration_text(ev.ts, ev.mono_us, ev.off_ts, ev.off_mono_us, t2, sizeof(t2));
        }
        append(s_msg, sizeof(s_msg), "🟢 %s <b>СВІТЛО З'ЯВИЛОСЯ</b>\n\n⏱ Тривалість відключення: %s\n", t1, t2);
        if (ev.lost_boot_mono_us >= 0) {
            char b[24];
            fmt_datetime(ev.lost_boot_ts, b, sizeof(b));
            append(s_msg, sizeof(s_msg), "🕐 Початок відключення невідомий: плата запустилася вже без світла%s%s\n",
                   ev.lost_boot_ts > 0 ? " " : "", ev.lost_boot_ts > 0 ? b : "");
        } else if (ev.deferred) {
            fmt_datetime(time_resolve(ev.off_ts, ev.off_mono_us), t1, sizeof(t1));
            append(s_msg, sizeof(s_msg), "Світло вимкнули: %s\n📵 Мережа WiFi була відсутня", t1);
        }
        append_restore_verdict(time_resolve(ev.off_ts, ev.off_mono_us), ts);
        append_sched_next(ts);
        break;

    case TgEventType::BatteryDead:
        fmt_datetime(ts, t1, sizeof(t1));
        duration_text(ev.ts, ev.mono_us, ev.off_ts, -1, t2, sizeof(t2));
        if (ev.off_ts <= 0) {
            snprintf(t2, sizeof(t2), "невідомо");
        }
        append(s_msg, sizeof(s_msg),
               "🟢 <b>СВІТЛО З'ЯВИЛОСЯ</b>\n\n"
               "🕐 Час відновлення: %s\n"
               "⏱ Тривалість відключення: %s\n"
               "⚠️ Заряд акумулятора був критичний та пристрій вимкнувся\n"
               "🔌 Живлення від мережі відновлено",
               t1, t2);
        append_restore_verdict(ev.off_ts, ts);
        append_sched_next(ts);
        break;

    case TgEventType::Reminder: {
        // Хвилини рахуємо в момент надсилання — повідомлення могло трохи почекати в черзі
        int64_t left = ev.sched_start - static_cast<int64_t>(time(nullptr));
        fmt_hm(left > 60 ? left : 60, t2, sizeof(t2));
        fmt_hhmm(ev.sched_start, t1, sizeof(t1));
        if (ev.sched_possible) {
            append(s_msg, sizeof(s_msg), "⏰ Згідно графіку <b>можливе відключення</b> світла через %s", t2);
        } else {
            append(s_msg, sizeof(s_msg), "⏰ Згідно графіку світло повинно відключитись через <b>%s</b>", t2);
        }
        if (ev.sched_end > 0) {
            char t3[16];
            fmt_hhmm(ev.sched_end, t3, sizeof(t3));
            append(s_msg, sizeof(s_msg), "\n\n🗓 Відключення за графіком: %s–%s (черга %s)", t1, t3, ev.sched_group);
        } else {
            append(s_msg, sizeof(s_msg), "\n\n🗓 Відключення за графіком: з %s (черга %s)", t1, ev.sched_group);
        }
        break;
    }

    case TgEventType::SchedDaily: {
        append(s_msg, sizeof(s_msg), "📅 <b>Графік відключень на сьогодні</b> (черга %s)\n", ev.sched_group);
        append_day_schedule("Сьогодні", 0, "");
        char tmp[128];
        if (schedule_day_text(1, tmp, sizeof(tmp))) {   // графік на завтра — лише якщо вже опубліковано
            append_day_schedule("Завтра", 1, "");
        }
        break;
    }

    case TgEventType::SchedUpdate: {
        bool only_new = ev.sched_flags == kSchedNewTomorrow;
        if (only_new) {
            append(s_msg, sizeof(s_msg), "🆕 <b>Опубліковано графік на завтра</b> (черга %s)\n", ev.sched_group);
        } else {
            append(s_msg, sizeof(s_msg), "🔄 <b>Графік відключень оновлено</b> (черга %s)\n", ev.sched_group);
        }
        append_day_schedule("Сьогодні", 0, (ev.sched_flags & kSchedChangeToday) ? " (змінено)" : "");
        if (ev.sched_flags & (kSchedChangeTomorrow | kSchedNewTomorrow)) {
            append_day_schedule("Завтра", 1, (ev.sched_flags & kSchedChangeTomorrow) ? " (змінено)" : "");
        }
        break;
    }

    case TgEventType::DstChange: {
        append(s_msg, sizeof(s_msg),
               ev.dst_summer ? "☀️ <b>Перехід на літній час</b>\n\n"
                               "✅ Автоматичний перехід виконано: годинник переведено на 1 годину вперед\n"
                             : "❄️ <b>Перехід на зимовий час</b>\n\n"
                               "✅ Автоматичний перехід виконано: годинник переведено на 1 годину назад\n");
        int64_t now = static_cast<int64_t>(time(nullptr));
        fmt_datetime(now, t1, sizeof(t1));
        append(s_msg, sizeof(s_msg), "🕐 Поточний час: %s", t1);
        bool to_summer = false;
        if (time_next_dst_date(t1, sizeof(t1), &to_summer)) {
            append(s_msg, sizeof(s_msg), "\n🔄 Наступний перехід на %s час: %s", to_summer ? "літній" : "зимовий", t1);
        }
        break;
    }

    case TgEventType::NtpLost: {
        char d[48];
        fmt_duration(ev.ntp_elapsed_s, d, sizeof(d));
        append(s_msg, sizeof(s_msg),
               "⚠️ <b>Немає синхронізації часу</b>\n\n"
               "🕐 Плата не може отримати час з NTP-серверів уже %s\n", d);
        if (ev.ntp_last_ts > 0) {
            fmt_datetime(ev.ntp_last_ts, t1, sizeof(t1));
            append(s_msg, sizeof(s_msg), "📅 Остання синхронізація: %s\n", t1);
        } else {
            append(s_msg, sizeof(s_msg), "📅 Остання синхронізація: невідомо\n");
        }
        char ntp[96];
        time_ntp_server(ntp, sizeof(ntp));
        append(s_msg, sizeof(s_msg),
               "🌐 NTP-сервер: %s\n\n"
               "Годинник плати може відставати або поспішати, тож час у сповіщеннях і графіку може зсуватися. "
               "Перевірте, чи роутер не блокує NTP (UDP-порт 123).",
               ntp);
        break;
    }

    case TgEventType::EmergOn:
    case TgEventType::EmergOff: {
        bool avar = (ev.sched_flags & kSchedEmergAvar) != 0;
        if (ev.type == TgEventType::EmergOff && (ev.sched_flags & kSchedEmergExpired)) {
            append(s_msg, sizeof(s_msg),
                   "ℹ️ <b>ДТЕК понад %d год не підтверджує %s відключення</b>\n\n"
                   "Повідомлення про скасування не було, але нових оголошень теж немає — бот знову орієнтується на графік.",
                   static_cast<int>(cfg::kDtekTtlSec / 3600), avar ? "аварійні" : "екстрені");
            break;
        }
        if (ev.type == TgEventType::EmergOff) {
            append(s_msg, sizeof(s_msg),
                   "✅ <b>ДТЕК: %s відключення скасовано</b>\n\n"
                   "Оголошення ДТЕК більше немає — знову діють графіки стабілізаційних відключень.",
                   avar ? "аварійні" : "екстрені");
            break;
        }
        static char att[kDtekPostLen];   // не на стеку: лише задача telegram
        static char att_html[kDtekPostLen + 64];
        uint32_t post = 0;
        if (ev.sched_possible) {
            snprintf(att, sizeof(att), "У Києві та області запроваджено %s відключення (тестове повідомлення)",
                     avar ? "аварійні" : "екстрені");
        } else {
            post = schedule_emerg_text(avar ? kSchedEmergAvar : kSchedEmergExtra, att, sizeof(att));
        }
        html_escape(att, att_html, sizeof(att_html));
        append(s_msg, sizeof(s_msg),
               "%s <b>ДТЕК: %s відключення%s</b>\n\n📢 %s\n\n"
               "Під час %s відключень графіки не діють: оцінки «за графіком» неточні, попередження за графіком "
               "тимчасово не надсилаються.",
               avar ? "🚨" : "⚡", avar ? "АВАРІЙНІ" : "ЕКСТРЕНІ",
               (ev.sched_flags & kSchedEmergOngoing) ? " тривають" : "", att_html, avar ? "аварійних" : "екстрених");
        if (post) {
            append(s_msg, sizeof(s_msg), "\n\n🔗 %s%lu", cfg::kDtekPostUrl, (unsigned long)post);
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
        if (ev.type == TgEventType::OtaScheduled) {
            char when[24];
            fmt_datetime(ev.sched_start, when, sizeof(when));
            append(s_msg, sizeof(s_msg),
                   "🗓 <b>Заплановано оновлення прошивки</b>\n\n🕐 Коли: %s\n📦 %s → %s\n\n"
                   "На час оновлення (1–2 хв) бот стане на паузу.",
                   when, from, to);
        } else if (ev.type == TgEventType::OtaCancel) {
            append(s_msg, sizeof(s_msg), "❎ <b>Заплановане оновлення прошивки скасовано</b>");
        } else if (ev.type == TgEventType::OtaStart) {
            append(s_msg, sizeof(s_msg),
                   "🔄 <b>Оновлення прошивки</b>\n\n📦 %s → %s\n\n"
                   "Бот на паузі, плата перезапускається — це займе 1–2 хв.",
                   from, to);
        } else if (ev.sched_flags) {
            append(s_msg, sizeof(s_msg),
                   "✅ <b>Оновлення пройшло успішно</b>\n\n📦 %s → %s%s",
                   from, to, ev.sched_possible ? "\n\nПаузу знято — сповіщення знову надсилаються." : "");
        } else {
            append(s_msg, sizeof(s_msg),
                   "⚠️ <b>Оновлення не вдалося</b>\n\nПлата працює на попередній прошивці: %s%s",
                   to, ev.sched_possible ? "\n\nПаузу знято — сповіщення знову надсилаються." : "");
        }
        break;
    }

    case TgEventType::LoginFail: {
        char when[24];
        fmt_datetime(ts, when, sizeof(when));
        append(s_msg, sizeof(s_msg),
               "🚨 <b>Невдалі спроби входу у веб-інтерфейс</b>\n\n"
               "🔑 %d невірні спроби входу поспіль. Вхід заблоковано на %u хв.\n"
               "🌐 IP: %s\n🕐 Час: %s\n\n"
               "Якщо це були не ви — змініть пароль Wi-Fi роутера і пароль веб-інтерфейсу.",
               cfg::kMaxLoginFails, (unsigned)(cfg::kLoginLockSec / 60), ev.ip[0] ? ev.ip : "невідомо", when);
        break;
    }

    case TgEventType::CfLost: {
        char d[48];
        fmt_duration(ev.ntp_elapsed_s, d, sizeof(d));
        append(s_msg, sizeof(s_msg),
               "⚠️ <b>Немає зв'язку з Cloudflare</b>\n\n"
               "☁️ Уже %s плата не може передати пінг боту Cloudflare, хоча Telegram працює\n", d);
        if (ev.ntp_last_ts > 0) {
            fmt_datetime(ev.ntp_last_ts, t1, sizeof(t1));
            append(s_msg, sizeof(s_msg), "📅 Останній успішний пінг: %s\n", t1);
        } else {
            append(s_msg, sizeof(s_msg), "📅 Останній успішний пінг: у цьому запуску не було\n");
        }
        PingInfo pi;
        ping_get_info(&pi);
        if (pi.error[0]) {
            append(s_msg, sizeof(s_msg), "❗ Причина: %s\n", pi.error);
        }
        append(s_msg, sizeof(s_msg),
               "\nПлата на зв'язку, але бот Cloudflare цього не бачить: без пінгу бот Cloudflare надішле "
               "сповіщення «Зв'язок з HomeLightBot втрачено» — воно буде хибним. Перевірте адресу і ключ "
               "(вкладка «Налаштування синхронізації» → «Налаштування Cloudflare») і доступ мережі плати до Cloudflare.");
        break;
    }

    case TgEventType::CfRestored: {
        char d[48];
        fmt_duration(ev.ntp_elapsed_s, d, sizeof(d));
        append(s_msg, sizeof(s_msg),
               "✅ <b>Зв'язок з Cloudflare відновлено</b>\n\n"
               "☁️ Пінг боту Cloudflare знову проходить\n⏱ Не було зв'язку: %s", d);
        break;
    }

    case TgEventType::SchedLost: {
        char d[48];
        fmt_duration(ev.ntp_elapsed_s, d, sizeof(d));
        append(s_msg, sizeof(s_msg),
               "⚠️ <b>Графік ДТЕК не оновлюється</b>\n\n"
               "🗓 Уже %s не вдається завантажити графік відключень для черги %s\n", d, ev.sched_group);
        if (ev.ntp_last_ts > 0) {
            fmt_datetime(ev.ntp_last_ts, t1, sizeof(t1));
            append(s_msg, sizeof(s_msg), "📅 Останнє успішне оновлення: %s\n", t1);
        } else {
            append(s_msg, sizeof(s_msg), "📅 Останнє успішне оновлення: невідомо\n");
        }
        SchedInfo si;
        schedule_get_info(&si);
        if (si.error[0]) {
            append(s_msg, sizeof(s_msg), "❗ Причина: %s\n", si.error);
        }
        append(s_msg, sizeof(s_msg),
               "\nОцінки «за графіком / не за графіком» і попередження про відключення можуть бути неточними "
               "або не надходити. Перевірте чергу у веб-інтерфейсі (вкладка «Налаштування синхронізації») і доступ плати до інтернету.");
        break;
    }

    case TgEventType::LowMemory: {
        unsigned pct = ev.mem_total ? (unsigned)((uint64_t)ev.mem_used * 100 / ev.mem_total) : 0;
        append(s_msg, sizeof(s_msg),
               "⚠️ <b>Проблеми з пам'яттю</b>\n\n"
               "🧠 Зайнято %u КБ з %u КБ доступної пам'яті (%u%%)\n"
               "📦 Найбільший суцільний вільний блок пам'яті: %u КБ\n"
               "📉 Вільна пам'ять при макс. навантаженні: %u КБ\n\n"
               "Якщо повідомлення повторюється — перезавантажте плату у веб-інтерфейсі.",
               (unsigned)(ev.mem_used / 1024), (unsigned)(ev.mem_total / 1024), pct, (unsigned)(ev.mem_block / 1024),
               (unsigned)(ev.mem_min / 1024));
        break;
    }

    case TgEventType::Startup:
        fmt_datetime(ts, t1, sizeof(t1));
        append(s_msg, sizeof(s_msg), "⚡ <b>HomeLightBot активовано</b>\n\n🕐 Час запуску: %s\n💡 Електромережа: ", t1);
        if (ev.startup_power_on) {
            append(s_msg, sizeof(s_msg), "<b>ПРИСУТНЯ</b> ✅");
        } else {
            append(s_msg, sizeof(s_msg), "<b>ВІДСУТНЯ</b> ⚠️\n⚠️ Пристрій запущено на резервному живленні");
        }
        break;
    }
}

static bool event_needs_time(const TgEvent &ev)
{
    return ev.ts <= 0 || ((ev.type == TgEventType::PowerOn) && ev.off_ts <= 0 && ev.off_mono_us < 0 &&
                          ev.lost_boot_mono_us < 0);
}

// Надсилає подію в чат і групу; true — коли всі адресати отримали
static bool pause_active()
{
    int64_t u = s_pause_until.load();
    return u != 0 && (u == kPauseForever || static_cast<int64_t>(time(nullptr)) < u);
}

static bool send_event(TgEvent &ev)
{
    bool ota_ev = ev.type == TgEventType::OtaScheduled || ev.type == TgEventType::OtaCancel ||
                  ev.type == TgEventType::OtaStart || ev.type == TgEventType::OtaDone;
    if (pause_active() && !ota_ev) {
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
    build_event_text(ev);
    // Стартове — лише власнику, решта — і в групу
    bool to_group = s_tg.group_id[0] != '\0' && ev.type != TgEventType::Startup && !ev.owner_only;

    if (!(ev.sent_mask & 1)) {
        int st = send_text(s_tg.chat_id, s_msg);
        if (st == 200 || permanent_failure(st)) {
            ev.sent_mask |= 1;
            if (st != 200) {
                ESP_LOGE(TAG, "Чат %s відхилив повідомлення (HTTP %d) — перевірте chat ID і напишіть боту /start",
                         s_tg.chat_id, st);
            }
        }
    }
    if (to_group && !(ev.sent_mask & 2)) {
        int st = send_text(s_tg.group_id, s_msg);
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
        ESP_LOGI(TAG, "Подію %d надіслано%s", static_cast<int>(ev.type), ev.deferred ? " (відкладено)" : "");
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
    char name[40];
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

// in_group — повідомлення з групи; sender_owner — його надіслав власник
static Cmd parse_cmd(const char *text, bool in_group, bool sender_owner)
{
    if (strcmp(text, "Світло?") == 0 || strcmp(text, "світло?") == 0) {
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
        ESP_LOGI(TAG, "Команда %d з чату %s", static_cast<int>(cmd), in.chat_id);
    }
    cJSON_Delete(root);
    return count;
}

static void build_question_reply()
{
    PowerState st;
    state_get_power(&st);
    char t1[24];
    s_msg[0] = '\0';
    if (st.power_on) {
        fmt_datetime(time_resolve(st.since_ts, st.since_mono_us), t1, sizeof(t1));
        append(s_msg, sizeof(s_msg), "🟢 <b>СВІТЛО Є!</b>\n\n🕐 Час відновлення: %s\n", t1);
    } else {
        char since[128];
        char dur[96];
        power_fmt_outage_duration(st, dur, sizeof(dur));
        power_fmt_since(st, since, sizeof(since));
        append(s_msg, sizeof(s_msg), "🔴 <b>СВІТЛА НЕМАЄ :(</b>\n\n⏱ Тривалість відключення: %s\n🕐 Час відключення: %s",
               dur, since);
    }
}

// /status — стан системи
static void build_status_reply()
{
    char t1[24];
    char t2[48];
    s_msg[0] = '\0';
    append(s_msg, sizeof(s_msg), "📟 <b>Стан системи</b>\n");
    if (pause_active()) {
        char u[48];
        pause_until_text(s_pause_until.load(), u, sizeof(u));
        append(s_msg, sizeof(s_msg), "⏸ <b>Бот на паузі</b> %s — сповіщення не надсилаються\n", u);
    }
    {
        size_t total = heap_caps_get_total_size(MALLOC_CAP_8BIT);
        size_t used = total - heap_caps_get_free_size(MALLOC_CAP_8BIT);
        append(s_msg, sizeof(s_msg),
               "🧠 Пам'ять: зайнято %u КБ з %u КБ (%u%%), найбільший суцільний вільний блок пам'яті %u КБ, вільна пам'ять при макс. навантаженні %u КБ\n",
               (unsigned)(used / 1024), (unsigned)(total / 1024), (unsigned)(total ? used * 100 / total : 0),
               (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024),
               (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT) / 1024));
    }
    fmt_datetime(time_is_synced() ? static_cast<int64_t>(time(nullptr)) : 0, t1, sizeof(t1));
    append(s_msg, sizeof(s_msg), "🕐 Поточний час: %s\n", t1);
    append(s_msg, sizeof(s_msg), "%s Літній час: %s\n", time_dst_active() == 1 ? "☀️" : "❄️", time_dst_text());
    {
        bool to_summer = false;
        char d[16];
        if (time_next_dst_date(d, sizeof(d), &to_summer)) {
            append(s_msg, sizeof(s_msg), "🔄 Наступний перехід на %s час: %s\n", to_summer ? "літній" : "зимовий", d);
        }
    }
    append(s_msg, sizeof(s_msg), "📶 Wi-Fi: RSSI %d dBm\n", net_get_rssi());
    {
        PingInfo pi;
        ping_get_info(&pi);
        // "налаштовано, остання відповідь о 00:46 (1 хв. 48 сек. тому)" / "не налаштовано"
        append(s_msg, sizeof(s_msg), "🛡 Синхронізація з Cloudflare: %s", pi.enabled ? "налаштовано" : "не налаштовано");
        if (pi.enabled) {
            if (pi.last_ok_mono_us >= 0) {
                char d[32];
                fmt_duration((esp_timer_get_time() - pi.last_ok_mono_us) / 1000000, d, sizeof(d));
                int64_t ts = time_resolve(pi.last_ok_ts, pi.last_ok_mono_us);
                if (ts > 0) {
                    fmt_hhmm(ts, t1, sizeof(t1));
                    append(s_msg, sizeof(s_msg), ", остання відповідь о %s (%s тому)", t1, d);
                } else {
                    append(s_msg, sizeof(s_msg), ", остання відповідь %s тому", d);
                }
            } else {
                append(s_msg, sizeof(s_msg), ", відповіді ще не було");
            }
            if (pi.last_try_mono_us >= 0 && !pi.last_ok && pi.error[0]) {
                append(s_msg, sizeof(s_msg), "; помилка: %s", pi.error);
            }
        }
        append(s_msg, sizeof(s_msg), "\n");
    }
    fmt_duration(esp_timer_get_time() / 1000000, t2, sizeof(t2));
    append(s_msg, sizeof(s_msg), "⏱ Пристрій працює: %s", t2);
}

// /powerinfo — електромережа, статистика, графік
static void build_powerinfo_reply()
{
    PowerState st;
    state_get_power(&st);
    char t2[48];
    s_msg[0] = '\0';
    append(s_msg, sizeof(s_msg), st.power_on ? "💡 Електромережа: <b>ПРИСУТНЯ</b> ✅\n"
                                             : "💡 Електромережа: <b>ВІДСУТНЯ</b> ⚠️\n");
    char since[128];
    power_fmt_since(st, since, sizeof(since));
    append(s_msg, sizeof(s_msg), "🕐 Стан електромережі незмінний з: %s\n", since);
    append(s_msg, sizeof(s_msg), "📊 К-сть вимкнень електроенергії: %u%s\n", (unsigned)st.stats.outage_cnt,
           pause_active() ? " (⏸ пауза — лічильник заморожено)" : "");
    fmt_duration(st.stats.last_out_s, t2, sizeof(t2));
    append(s_msg, sizeof(s_msg), "⏱ Останнє відключення: %s", st.stats.last_out_s ? t2 : "—");
    SchedInfo si;
    schedule_get_info(&si);
    if (schedule_emergency()) {
        append(s_msg, sizeof(s_msg), "\n🚨 ДТЕК оголосив <b>%s відключення</b> — графік зараз може не діяти",
               emerg_name(schedule_emergency()));
    }
    if (!si.region[0]) {
        append(s_msg, sizeof(s_msg), "\n🗓 Синхронізацію з графіками ДТЕК вимкнено");
    }
    if (si.group[0]) {
        char day[96];
        append(s_msg, sizeof(s_msg), "\n🗓 Графік (%s), черга %s:\n", schedule_region_name(si.region), si.group);
        append(s_msg, sizeof(s_msg), "   сьогодні: %s\n", schedule_day_text(0, day, sizeof(day)) ? day : "немає даних");
        append(s_msg, sizeof(s_msg), "   завтра: %s", schedule_day_text(1, day, sizeof(day)) ? day : "немає даних");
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
static void broadcast(const char *text)
{
    send_text(s_tg.chat_id, text);
    if (s_tg.group_id[0]) {
        send_text(s_tg.group_id, text);
    }
}

static void pause_until_text(int64_t u, char *buf, size_t size)
{
    if (u == kPauseForever) {
        snprintf(buf, size, "до /resume");
        return;
    }
    char t[24];
    fmt_datetime(u, t, sizeof(t));
    snprintf(buf, size, "до %s", t);
}

static void set_pause(int64_t until)
{
    s_pause_until = until;
    storage_save_pause(until);
}

// Зняти паузу: by_owner — командою, інакше — минув час
static void end_pause(bool by_owner)
{
    set_pause(0);
    ESP_LOGW(TAG, "Паузу знято (%s)", by_owner ? "власник" : "минув час");
    broadcast(by_owner ? "▶️ <b>Паузу знято</b> — сповіщення знову надсилаються."
                       : "▶️ <b>Пауза закінчилась</b> — сповіщення знову надсилаються.");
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
static bool pin_ready(PendKind kind)
{
    uint32_t left = 0;
    if (!auth_has_pin()) {
        snprintf(s_msg, sizeof(s_msg),
                 "❌ %s, причина: PIN-код не задано.\n\nЗадайте його у веб-інтерфейсі: "
                 "вкладка «Безпека» → «PIN-код для Telegram».",
                 pend_fail_text(kind));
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
static bool spam_blocked()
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
    snprintf(s_msg, sizeof(s_msg),
             "🚫 <b>Захист від спаму</b>\n\n"
             "За хвилину надійшло більше %d запитів. Бот не відповідатиме на команди %u хв%s%s%s.\n"
             "Сповіщення про світло надходять як і раніше, адмін-команди власника працюють.",
             cfg::kTgSpamLimit, (unsigned)(cfg::kTgSpamBlockSec / 60), until[0] ? " (до " : "", until[0] ? until : "",
             until[0] ? ")" : "");
    broadcast(s_msg);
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
             "🔐 %s\n\nВведіть PIN-код у відповідь на це повідомлення (протягом %u хв). Скасувати — /cancel",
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
        snprintf(s_msg, sizeof(s_msg), "⌛ %s, причина: час на введення PIN-коду вийшов. Повторіть команду.",
                 pend_fail_text(p.kind));
        send_text(in.chat_id, s_msg);
        return;
    }
    int left = 0;
    uint32_t lock_s = 0;
    bool just_locked = false;
    AuthResult r = auth_check_pin(in.arg, &left, &lock_s, &just_locked);
    if (r == AuthResult::Wrong) {
        snprintf(s_msg, sizeof(s_msg), "❌ Невірний PIN-код. Залишилось спроб: %d. Скасувати — /cancel", left);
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
                     "🔒 <b>Захист адмін-команд</b>\n\n"
                     "%d невірні PIN-коди поспіль (%s). Адмін-команди (/queue, /region, /reboot, /pause, /resume) "
                     "заблоковано на %u хв%s%s%s — бот на них не відповідатиме.\n\n"
                     "Якщо це були не ви — змініть PIN-код у веб-інтерфейсі (вкладка «Безпека»).",
                     cfg::kTgPinMaxFails, pend_fail_text(p.kind), (unsigned)(cfg::kTgPinLockSec / 60),
                     until[0] ? " (до " : "", until, until[0] ? ")" : "");
            broadcast(s_msg);
        }
        return;
    }
    if (p.kind == PendKind::Region) {
        SchedInfo before;
        schedule_get_info(&before);
        if (schedule_set_region(p.region) != ESP_OK) {
            send_text(in.chat_id, "⚠️ Розташування не змінене, причина: не вдалося зберегти в пам'ять плати.");
            return;
        }
        SchedInfo si;
        schedule_get_info(&si);
        snprintf(s_msg, sizeof(s_msg),
                 "✅ Розташування змінено: %s → <b>%s</b>\n\n"
                 "Черга: <b>%s</b> — перевірте, чи це ваша черга для нового розташування (%s), інакше змініть її: /queue\n"
                 "Графік завантажиться за кілька секунд — /powerinfo",
                 before.region[0] ? schedule_region_name(before.region) : "синхронізацію вимкнено",
                 schedule_region_name(si.region), si.group, !strcmp(si.region, "kyiv") ? "1.1…60.1" : "1.1…6.2");
        send_text(in.chat_id, s_msg);
        return;
    }
    if (p.kind == PendKind::Pause) {
        if (p.minutes && !time_is_synced()) {
            send_text(in.chat_id, "⚠️ Пауза не ввімкнена, причина: час ще не синхронізовано.");
            return;
        }
        int64_t until = p.minutes ? static_cast<int64_t>(time(nullptr)) + static_cast<int64_t>(p.minutes) * 60
                                  : kPauseForever;
        set_pause(until);
        char u[48];
        pause_until_text(until, u, sizeof(u));
        ESP_LOGW(TAG, "Пауза з Telegram: %s", u);
        snprintf(s_msg, sizeof(s_msg),
                 "⏸ <b>Бот на паузі</b> %s (планові роботи)\n\n"
                 "Сповіщення про світло, графік і службові не надсилаються, команди працюють. "
                 "Зняти паузу — /resume (власник).",
                 u);
        broadcast(s_msg);
        return;
    }
    if (p.kind == PendKind::Reboot) {
        ESP_LOGW(TAG, "Перезавантаження з Telegram");
        send_text(in.chat_id, "🔄 Перезавантажую плату… Після запуску власник отримає повідомлення «HomeLightBot активовано».");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    SchedInfo si;
    schedule_get_info(&si);
    char old[8];
    copy_str(old, sizeof(old), si.group);
    if (schedule_set_group(p.group) != ESP_OK) {
        send_text(in.chat_id, "⚠️ Черга не змінена, причина: не вдалося зберегти в пам'ять плати.");
        return;
    }
    snprintf(s_msg, sizeof(s_msg),
             "✅ Чергу змінено: %s → <b>%s</b>\n\nГрафік нової черги завантажиться за кілька секунд — /powerinfo",
             old[0] ? old : "—", p.group);
    send_text(in.chat_id, s_msg);
}

static void handle_incoming(const Incoming &in)
{
    s_msg[0] = '\0';
    bool admin = is_admin(in);
    if (!admin && spam_blocked()) {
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
                     "❌ Паузу не знято, причина: PIN-код не задано.\n\nЗадайте його у веб-інтерфейсі (вкладка "
                     "«Безпека») або зніміть паузу командою resume у Serial Monitor.");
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
                     "🗓 Синхронізацію з графіками ДТЕК вимкнено. Увімкніть її командою /region (виберіть розташування) "
                     "або у веб-інтерфейсі: «Налаштування синхронізації» → «Графік відключень ДТЕК».");
            break;
        }
        snprintf(s_msg, sizeof(s_msg), "🗓 %s, поточна черга: <b>%s</b>\n\nОберіть нову чергу:",
                 schedule_region_name(si.region), si.group[0] ? si.group : "не задана");
        send_text(in.chat_id, s_msg, queue_keyboard(si.region, si.group, 0));
        return;
    }
    case Cmd::Region: {
        SchedInfo si;
        schedule_get_info(&si);
        snprintf(s_msg, sizeof(s_msg), "📍 Поточне розташування: <b>%s</b>\n\nОберіть розташування для графіка відключень:",
                 si.region[0] ? schedule_region_name(si.region) : "синхронізацію з графіками вимкнено");
        send_text(in.chat_id, s_msg, region_keyboard(si.region));
        return;
    }
    case Cmd::Pause: {
        int64_t u = s_pause_until.load();
        char cur[64] = "";
        if (pause_active()) {
            char t[48];
            pause_until_text(u, t, sizeof(t));
            snprintf(cur, sizeof(cur), "Зараз бот уже на паузі %s.\n\n", t);
        }
        snprintf(s_msg, sizeof(s_msg),
                 "⏸ %sНа скільки поставити бота на паузу? Сповіщення не надсилатимуться, команди працюватимуть.",
                 cur);
        send_text(in.chat_id, s_msg, pause_keyboard());
        return;
    }
    case Cmd::Resume:
        if (!pause_active()) {
            snprintf(s_msg, sizeof(s_msg), "Бот не на паузі");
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
            snprintf(s_msg, sizeof(s_msg), "%s, причина: скасовано власником.", pend_fail_text(s_pend.kind));
        } else {
            snprintf(s_msg, sizeof(s_msg), "Немає команди, що чекає PIN-код");
        }
        s_pend.kind = PendKind::None;
        break;
    case Cmd::OwnerOnly:
        snprintf(s_msg, sizeof(s_msg), "🔒 Ця команда лише для власника");
        break;
    case Cmd::Question:
        build_question_reply();
        break;
    case Cmd::Help:
        snprintf(s_msg, sizeof(s_msg),
                 "👋 Привіт, %s!\n\n"
                 "Доступні команди:\n"
                 "/info - Про бота\n"
                 "/status - Стан системи\n"
                 "/powerinfo - Електромережа, статистика і графік відключень\n"
                 "/clear_data - Очистити статистику%s\n"
                 "/queue - Змінити чергу відключень (власник, PIN-код)\n"
                 "/region - Змінити розташування: Київ / Київська область (власник, PIN-код)\n"
                 "/reboot - Перезавантажити плату (власник, PIN-код)\n"
                 "/pause - Пауза сповіщень на час робіт (власник, PIN-код)\n"
                 "/resume - Зняти паузу (власник)\n\n"
                 "💡 Напишіть «Світло?» — бот відповість, чи є світло зараз",
                 in.name, in.in_group ? " (лише власник)" : "");
        break;
    case Cmd::Info:
        snprintf(s_msg, sizeof(s_msg),
                 "⚡ <b>HomeLightBot</b> v%s (Arduino)\n\n"
                 "<b>Автоматичний моніторинг електромережі</b>\n\n"
                 "🤖 Що робить бот:\n"
                 " • Повідомляє про зникнення та появу світла\n"
                 " • Рахує час без електрики і зберігає статистику\n"
                 " • Працює від акумулятора\n"
                 " • Веб-інтерфейс з налаштуваннями і перевіркою зв'язку\n"
                 " • Відповідає на «Світло?» і команди — в особистому чаті та в групі\n"
                 " • Зміна розташування, черги, перезавантаження і пауза з Telegram — з PIN-кодом\n\n"
                 "🗓 Графік відключень ДТЕК:\n"
                 " • Відключення <b>за графіком</b> чи <b>не за графіком</b>\n"
                 " • Світло з'явилося за графіком, раніше чи із запізненням\n"
                 " • Попередження за 30 хв до відключення\n"
                 " • Щодня о 08:00 — графік на сьогодні\n"
                 " • Сповіщення, коли графік оновився\n"
                 " • Сповіщення про аварійні та екстрені відключення (за оголошенням ДТЕК)\n\n"
                 "☁️ Бот Cloudflare:\n"
                 " • Сповіщення, якщо плата годину не на зв'язку (немає світла, інтернету або плата зависла)\n\n"
                 "🛠 Службові сповіщення:\n"
                 " • Перехід на літній / зимовий час\n"
                 " • Тиждень без синхронізації часу\n"
                 " • Тиждень без оновлення графіка ДТЕК\n"
                 " • Немає зв'язку з Cloudflare\n"
                 " • Невдалі спроби входу у веб-інтерфейс\n"
                 " • Проблеми з пам'яттю\n\n"
                 "ℹ️ /help — список команд",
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
        snprintf(s_msg, sizeof(s_msg), "🧹 Статистику очищено");
        break;
    case Cmd::Denied:
        snprintf(s_msg, sizeof(s_msg), "🔒 Очистити статистику може лише власник");
        break;
    case Cmd::Unknown:
        snprintf(s_msg, sizeof(s_msg), "❓ Невідома команда. Список команд: /help");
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
    char q[160];
    snprintf(q, sizeof(q),
             "getUpdates?offset=%" PRId64 "&timeout=0&limit=%d&allowed_updates=%%5B%%22message%%22%%2C%%22callback_query%%22%%5D",
             s_last_update_id + 1, cfg::kTgUpdatesLimit);
    int status = http_call(q, nullptr);
    if (status != 200) {
        if (status > 0) {
            ESP_LOGW(TAG, "getUpdates -> HTTP %d", status);
        }
        return;
    }
    static Incoming in[cfg::kTgUpdatesLimit];   // не на стеку: лише задача telegram
    int n = parse_updates(in, cfg::kTgUpdatesLimit);
    for (int i = 0; i < n; i++) {
        handle_incoming(in[i]);
    }
}

static void do_test()
{
    snprintf(s_msg, sizeof(s_msg), "✅ <b>Тестове повідомлення HomeLightBot</b>\n\nНалаштування Telegram працюють.");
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
static char s_check_text[200];   // пише лише задача telegram, до зміни s_check_state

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
    char owner[80];
    char group[80] = "";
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
            ip_since_ms = -1;
            if (s_has_cur) {
                s_cur.deferred = true;
            }
            if (s_check_req.exchange(false)) {
                check_done(false, "немає підключення до Wi-Fi");
            }
            continue;
        }
        if (ip_since_ms < 0) {
            ip_since_ms = now;
            next_send_ms = 0;
        }
        // Без точного часу перевірка сертифіката api.telegram.org однаково не пройде
        if (!time_is_synced()) {
            if (s_check_req.exchange(false)) {
                check_done(false, "час ще не синхронізовано (NTP) — без нього сертифікат Telegram не перевірити");
            }
            continue;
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

        // 1) Сповіщення про світло — найвищий пріоритет
        if (!s_has_cur && xQueueReceive(s_queue, &s_cur, 0) == pdTRUE) {
            s_has_cur = true;
        }
        if (s_has_cur && now >= next_send_ms) {
            // Даємо SNTP трохи часу після підключення, щоб не писати «час уточнюється»
            bool wait_time = event_needs_time(s_cur) && !time_is_synced() &&
                             (now - ip_since_ms) < static_cast<int64_t>(cfg::kTgWaitSntpMs);
            if (!wait_time) {
                if (send_event(s_cur)) {
                    s_has_cur = false;
                    busy = true;   // одразу беремо наступну подію з черги
                    continue;
                }
                s_cur.deferred = true;
                next_send_ms = now + cfg::kTgRetryMs;
                ESP_LOGW(TAG, "Надсилання не вдалося, повтор через %u с", (unsigned)(cfg::kTgRetryMs / 1000));
            }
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
    if (pu) {
        ESP_LOGW(TAG, "Бот на паузі (до %s)", pu == kPauseForever ? "/resume" : "заданого часу");
    }
}

int64_t telegram_pause_until() { return s_pause_until.load(); }

bool telegram_paused() { return pause_active(); }

bool telegram_pause_for_update(int64_t until)
{
    if (pause_active()) {
        return false;
    }
    set_pause(until);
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
