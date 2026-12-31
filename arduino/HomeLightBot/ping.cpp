#include "ping.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "app_state.h"
#include "schedule.h"
#include "storage.h"
#include "telegram.h"
#include "time_sync.h"
#include "hlb_log.h"

static const char *TAG = "ping";

namespace {

SemaphoreHandle_t s_mtx;
char s_url[cfg::kPingUrlMaxLen + 1];   // під s_mtx
char s_key[cfg::kPingKeyMaxLen + 1];   // під s_mtx
PingInfo s_info;                       // під s_mtx (крім url/key_hint — заповнюються в ping_get_info)
std::atomic<bool> s_now{false};
int64_t s_next_mono_us = 0;            // лише задача sched
std::atomic<uint32_t> s_interval_ms{cfg::kPingIntervalDefaultMs};
int64_t s_fail_since_us = -1;          // під s_mtx: початок поточної серії невдач (-1 — пінг проходить)
int64_t s_alert_us = -1;               // під s_mtx: коли надіслали CfLost (-1 — не надсилали)

void post_cf_event(TgEventType type, int64_t elapsed_s, int64_t last_ok_ts)
{
    TgEvent ev = {};
    ev.type = type;
    ev.lost_boot_mono_us = -1;
    ev.ts = time(nullptr);
    ev.mono_us = esp_timer_get_time();
    ev.off_mono_us = -1;
    ev.ntp_elapsed_s = elapsed_s;
    ev.ntp_last_ts = last_ok_ts;
    telegram_post(ev);
}

struct Lock {
    Lock() { xSemaphoreTake(s_mtx, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(s_mtx); }
};

void copy_str(char *dst, size_t size, const char *src)
{
    snprintf(dst, size, "%s", src ? src : "");
}

// https://host[/шлях] -> https://host/ping?key=KEY (якщо шлях уже /ping — не дублюємо)
void build_url(const char *base, const char *key, char *out, size_t size)
{
    char b[cfg::kPingUrlMaxLen + 1];
    copy_str(b, sizeof(b), base);
    size_t n = strlen(b);
    while (n > 0 && b[n - 1] == '/') {
        b[--n] = '\0';
    }
    bool has_ping = n >= 5 && !strcmp(b + n - 5, "/ping");
    snprintf(out, size, "%s%s?key=%s", b, has_ping ? "" : "/ping", key);
}

// Діагностика: куди плата намагалася під'єднатися (IPv4 з DNS)
void log_dns(const char *url)
{
    char host[64];
    const char *h = strstr(url, "://");
    h = h ? h + 3 : url;
    size_t n = strcspn(h, "/:?");
    if (n >= sizeof(host)) {
        n = sizeof(host) - 1;
    }
    memcpy(host, h, n);
    host[n] = '\0';
    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    struct addrinfo *res = nullptr;
    int e = getaddrinfo(host, nullptr, &hints, &res);
    if (e != 0 || !res) {
        ESP_LOGW(TAG, "DNS: %s не знайдено (помилка %d)", host, e);
        return;
    }
    char ip[16];
    inet_ntop(AF_INET, &reinterpret_cast<struct sockaddr_in *>(res->ai_addr)->sin_addr, ip, sizeof(ip));
    ESP_LOGW(TAG, "DNS: %s -> %s", host, ip);
    freeaddrinfo(res);
}

// true — Worker відповів "ok"
bool do_ping(const char *url, char *err, size_t err_size)
{
    esp_http_client_config_t c = {};
    c.url = url;
    c.timeout_ms = cfg::kPingHttpTimeoutMs;
    c.crt_bundle_attach = esp_crt_bundle_attach;
    c.buffer_size = 1024;
    c.buffer_size_tx = 512;
    c.disable_auto_redirect = true;
    c.addr_type = HTTP_ADDR_TYPE_INET;   // лише IPv4: маршруту IPv6 часто немає
    esp_http_client_handle_t cl = esp_http_client_init(&c);
    if (!cl) {
        snprintf(err, err_size, "мало пам'яті");
        return false;
    }
    bool ok = false;
    esp_err_t e = esp_http_client_open(cl, 0);
    if (e != ESP_OK) {
        snprintf(err, err_size, "немає з'єднання з Worker'ом (%s)", esp_err_to_name(e));
        log_dns(url);
    } else {
        esp_http_client_fetch_headers(cl);
        int status = esp_http_client_get_status_code(cl);
        char body[48] = "";
        int r = esp_http_client_read(cl, body, sizeof(body) - 1);
        body[r > 0 ? r : 0] = '\0';
        if (status == 200 && !strncmp(body, "ok", 2)) {
            ok = true;
        } else if (status == 403) {
            snprintf(err, err_size, "HTTP 403 — неправильний ключ (перевірте ключ у Worker'і і на платі)");
        } else if (status == 404) {
            snprintf(err, err_size, "HTTP 404 — неправильна адреса Worker'а");
        } else if (status == 200) {
            snprintf(err, err_size, "неочікувана відповідь (це точно Worker бота Cloudflare?)");
        } else {
            snprintf(err, err_size, "Worker відповів HTTP %d", status);
        }
    }
    esp_http_client_close(cl);
    esp_http_client_cleanup(cl);
    return ok;
}

} // namespace

void ping_init()
{
    s_mtx = xSemaphoreCreateMutex();
    configASSERT(s_mtx);
    storage_load_ping(s_url, sizeof(s_url), s_key, sizeof(s_key));
    s_info.last_ok_mono_us = -1;
    s_info.last_try_mono_us = -1;
    uint32_t ms = 0;
    storage_load_ping_interval(&ms);
    if (ping_interval_valid(ms)) {
        s_interval_ms = ms;
    }
    if (s_url[0]) {
        ESP_LOGI(TAG, "Бот Cloudflare: %s, пінг кожні %u сек.", s_url, (unsigned)(s_interval_ms.load() / 1000));
    }
}

bool ping_url_valid(const char *url)
{
    size_t n = strlen(url);
    if (n < 12 || n > cfg::kPingUrlMaxLen || strncmp(url, "https://", 8) != 0) {
        return false;
    }
    for (const char *p = url; *p; p++) {
        unsigned char ch = static_cast<unsigned char>(*p);
        if (ch <= ' ' || ch >= 0x7f || ch == '?' || ch == '#' || ch == '&' || ch == '"' || ch == '\\') {
            return false;
        }
    }
    return true;
}

bool ping_key_valid(const char *key)
{
    size_t n = strlen(key);
    if (n < cfg::kPingKeyMinLen || n > cfg::kPingKeyMaxLen) {
        return false;
    }
    for (const char *p = key; *p; p++) {
        char ch = *p;
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))) {
            return false;
        }
    }
    return true;
}

esp_err_t ping_set(const char *url, const char *key)
{
    char new_url[cfg::kPingUrlMaxLen + 1];
    char new_key[cfg::kPingKeyMaxLen + 1];
    {
        Lock l;
        copy_str(new_url, sizeof(new_url), url);
        copy_str(new_key, sizeof(new_key), key && key[0] ? key : s_key);
    }
    if (!new_url[0]) {
        new_key[0] = '\0';   // вимкнення — ключ теж видаляємо
    }
    esp_err_t err = storage_save_ping(new_url, new_key);
    {
        Lock l;
        copy_str(s_url, sizeof(s_url), new_url);
        copy_str(s_key, sizeof(s_key), new_key);
        s_info.last_ok = false;
        s_info.error[0] = '\0';
        s_info.last_ok_ts = 0;
        s_info.last_ok_mono_us = -1;
        s_info.last_try_mono_us = -1;
        s_info.ok_count = s_info.fail_count = 0;
        s_fail_since_us = -1;
        s_alert_us = -1;
    }
    memset(new_key, 0, sizeof(new_key));
    ESP_LOGI(TAG, "Бот Cloudflare %s", new_url[0] ? "налаштовано" : "вимкнено");
    if (new_url[0]) {
        ping_request_now();
    }
    return err;
}

void ping_get_info(PingInfo *out)
{
    Lock l;
    *out = s_info;
    out->enabled = s_url[0] != '\0';
    out->interval_ms = s_interval_ms.load();
    copy_str(out->url, sizeof(out->url), s_url);
    size_t kl = strlen(s_key);
    copy_str(out->key_hint, sizeof(out->key_hint), kl >= 4 ? s_key + kl - 4 : "");
}

bool ping_interval_valid(uint32_t ms)
{
    return ms >= cfg::kPingIntervalMinMs && ms <= cfg::kPingIntervalMaxMs;
}

esp_err_t ping_set_interval(uint32_t ms)
{
    if (!ping_interval_valid(ms)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (ms == s_interval_ms.load()) {
        return ESP_OK;
    }
    s_interval_ms = ms;
    ESP_LOGI(TAG, "Періодичність пінгу: %u сек.", (unsigned)(ms / 1000));
    ping_request_now();   // новий відлік — від найближчого пінгу
    return storage_save_ping_interval(ms);
}

void ping_request_now()
{
    s_now = true;
    schedule_wake();
}

void ping_poll()
{
    int64_t now = esp_timer_get_time();
    bool forced = s_now.exchange(false);
    if (!forced && now < s_next_mono_us) {
        return;
    }
    char url[cfg::kPingUrlMaxLen + cfg::kPingKeyMaxLen + 16];
    {
        Lock l;
        if (!s_url[0] || !s_key[0]) {
            return;
        }
        build_url(s_url, s_key, url, sizeof(url));
    }
    if (!g_have_ip) {
        return;   // спробуємо, щойно з'явиться мережа (через 10 с)
    }
    char err[160] = "";
    bool ok = false;
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < cfg::kSchedMinFreeBlock) {
        snprintf(err, sizeof(err), "мало пам'яті для TLS");
    } else {
        xSemaphoreTake(g_tls_mutex, portMAX_DELAY);   // не тримаємо два TLS-з'єднання одночасно
        telegram_close_idle();
        ok = do_ping(url, err, sizeof(err));
        xSemaphoreGive(g_tls_mutex);
    }
    memset(url, 0, sizeof(url));
    now = esp_timer_get_time();
    bool was_ok;
    int alert = 0;   // 1 — надіслати CfLost, 2 — CfRestored
    int64_t fail_s = 0;
    int64_t last_ok_ts = 0;
    {
        Lock l;
        was_ok = s_info.last_ok || s_info.last_try_mono_us < 0;
        if (ok) {
            if (s_alert_us >= 0) {
                alert = 2;
                fail_s = (now - s_fail_since_us) / 1000000;
            }
            s_fail_since_us = -1;
            s_alert_us = -1;
        } else {
            if (s_fail_since_us < 0) {
                s_fail_since_us = now;
            }
            fail_s = (now - s_fail_since_us) / 1000000;
            // Лише якщо Telegram налаштовано: сповіщення піде саме через нього
            if (state_telegram_configured() && fail_s >= cfg::kPingAlertSec &&
                (s_alert_us < 0 || now - s_alert_us >= cfg::kPingAlertRepeatSec * 1000000)) {
                alert = 1;
                s_alert_us = now;
                last_ok_ts = time_resolve(s_info.last_ok_ts, s_info.last_ok_mono_us);
            }
        }
        s_info.last_try_mono_us = now;
        s_info.last_ok = ok;
        if (ok) {
            s_info.last_ok_mono_us = now;
            s_info.last_ok_ts = time_is_synced() ? static_cast<int64_t>(time(nullptr)) : 0;
            s_info.error[0] = '\0';
            s_info.ok_count++;
        } else {
            copy_str(s_info.error, sizeof(s_info.error), err);
            s_info.fail_count++;
        }
    }
    if (ok) {
        if (!was_ok || forced) {
            ESP_LOGI(TAG, "Пінг Cloudflare успішний");
        }
    } else {
        ESP_LOGW(TAG, "Пінг Cloudflare не вдався: %s", err);
    }
    if (alert == 1) {
        ESP_LOGW(TAG, "Пінг Cloudflare не проходить уже %lld с — сповіщення в Telegram", (long long)fail_s);
        post_cf_event(TgEventType::CfLost, fail_s, last_ok_ts);
    } else if (alert == 2) {
        ESP_LOGI(TAG, "Зв'язок з Cloudflare відновлено — сповіщення в Telegram");
        post_cf_event(TgEventType::CfRestored, fail_s, 0);
    }
    s_next_mono_us = now + (ok ? static_cast<int64_t>(s_interval_ms.load()) * 1000
                               : static_cast<int64_t>(cfg::kPingRetrySec) * 1000000);
}

void ping_post_test_event()
{
    PingInfo pi;
    ping_get_info(&pi);
    int64_t ago = pi.last_ok_mono_us >= 0 ? (esp_timer_get_time() - pi.last_ok_mono_us) / 1000000 : 0;
    post_cf_event(TgEventType::CfLost, ago, time_resolve(pi.last_ok_ts, pi.last_ok_mono_us));
}

void ping_status_text(char *buf, size_t size)
{
    PingInfo pi;
    ping_get_info(&pi);
    if (!pi.enabled) {
        copy_str(buf, size, "вимкнено");
        return;
    }
    char last[128] = "";
    if (pi.last_ok_mono_us >= 0) {
        int64_t ago = (esp_timer_get_time() - pi.last_ok_mono_us) / 1000000;
        char d[32];
        fmt_duration(ago, d, sizeof(d));
        int64_t ts = time_resolve(pi.last_ok_ts, pi.last_ok_mono_us);
        if (ts > 0) {
            char t[24];
            fmt_hhmm(ts, t, sizeof(t));
            snprintf(last, sizeof(last), "останній успішний о %s (%s тому)", t, d);
        } else {
            snprintf(last, sizeof(last), "останній успішний %s тому", d);
        }
    }
    if (pi.last_try_mono_us < 0) {
        copy_str(buf, size, "очікує першого пінгу");
    } else if (pi.last_ok) {
        copy_str(buf, size, last);
    } else if (last[0]) {
        snprintf(buf, size, "помилка: %s; %s", pi.error, last);
    } else {
        snprintf(buf, size, "помилка: %s", pi.error);
    }
}
