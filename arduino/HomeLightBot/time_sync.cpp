#include "time_sync.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "hlb_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "lwip/ip_addr.h"
#include "esp_timer.h"

#include "config.h"

static const char *TAG = "time";

static std::atomic<int64_t> s_last_sync_mono{-1};   // esp_timer останньої синхронізації (-1 — не було)
static std::atomic<int64_t> s_last_sync_ts{0};      // Unix-час останньої синхронізації

static void on_time_sync(struct timeval *tv)
{
    s_last_sync_mono = esp_timer_get_time();
    s_last_sync_ts = tv->tv_sec;
    char buf[24];
    fmt_datetime(tv->tv_sec, buf, sizeof(buf));
    ESP_LOGI(TAG, "Час синхронізовано: %s", buf);
}

void time_sync_init_tz()
{
    // Автоматичний перехід на літній/зимовий час за київським часом
    setenv("TZ", cfg::kTimezone, 1);
    tzset();
}

void time_sync_start()
{
    // 0 — NTP-сервер від DHCP, далі — сервери з config.h
    esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
        cfg::kNtpServerCount, ESP_SNTP_SERVER_LIST(cfg::kNtpServers[0], cfg::kNtpServers[1], cfg::kNtpServers[2]));
    sntp_cfg.server_from_dhcp = true;
    sntp_cfg.renew_servers_after_new_IP = true;
    sntp_cfg.index_of_first_server = 1;
    sntp_cfg.ip_event_to_renew = IP_EVENT_STA_GOT_IP;
    sntp_cfg.wait_for_sync = false;
    sntp_cfg.start = true;
    sntp_cfg.sync_cb = on_time_sync;
    esp_err_t err = esp_netif_sntp_init(&sntp_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Не вдалося запустити SNTP: %s", esp_err_to_name(err));
    }
}

namespace {
struct NtpQuery {
    char *buf;
    size_t size;
};

// Описує сервер idx у buf; false — слот порожній (наприклад, DHCP не видав NTP)
bool describe_server(uint8_t idx, char *buf, size_t size)
{
    const char *name = esp_sntp_getservername(idx);
    const ip_addr_t *ip = esp_sntp_getserver(idx);
    char ip_s[IPADDR_STRLEN_MAX] = "";
    if (ip && !ip_addr_isany(ip)) {
        ipaddr_ntoa_r(ip, ip_s, sizeof(ip_s));
    }
    const char *src = idx == 0 ? " (DHCP)" : "";
    if (name && name[0]) {
        if (ip_s[0]) {
            snprintf(buf, size, "%s · %s%s", name, ip_s, src);
        } else {
            snprintf(buf, size, "%s%s", name, src);
        }
        return true;
    }
    if (ip_s[0]) {
        snprintf(buf, size, "%s%s", ip_s, src);
        return true;
    }
    return false;
}

// Виконується в потоці TCP/IP: стан SNTP lwIP не потокобезпечний
esp_err_t ntp_query(void *ctx)
{
    auto *q = static_cast<NtpQuery *>(ctx);
    if (!esp_sntp_enabled()) {
        snprintf(q->buf, q->size, "SNTP не запущено");
        return ESP_OK;
    }
    // Перший за пріоритетом сервер, що відповів на останній запит; далі — що відповідав хоч раз
    static constexpr uint8_t kMasks[] = {0x01, 0xFF};
    for (uint8_t mask : kMasks) {
        for (uint8_t i = 0; i < SNTP_MAX_SERVERS; ++i) {
            if ((esp_sntp_getreachability(i) & mask) && describe_server(i, q->buf, q->size)) {
                return ESP_OK;
            }
        }
    }
    for (uint8_t i = 0; i < SNTP_MAX_SERVERS; ++i) {
        if (describe_server(i, q->buf, q->size)) {
            size_t len = strlen(q->buf);
            snprintf(q->buf + len, q->size - len, " — очікування");
            return ESP_OK;
        }
    }
    snprintf(q->buf, q->size, "—");
    return ESP_OK;
}
}  // namespace

void time_ntp_server(char *buf, size_t size)
{
    NtpQuery q{buf, size};
    buf[0] = '\0';
    if (esp_netif_tcpip_exec(ntp_query, &q) != ESP_OK || !buf[0]) {
        snprintf(buf, size, "—");
    }
}

bool time_is_synced()
{
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    return (t.tm_year + 1900) >= cfg::kMinValidYear;
}

int64_t time_last_sync_mono() { return s_last_sync_mono; }
int64_t time_last_sync_ts() { return s_last_sync_ts; }

int time_dst_active()
{
    if (!time_is_synced()) {
        return -1;
    }
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    return t.tm_isdst > 0 ? 1 : 0;
}

const char *time_dst_text()
{
    switch (time_dst_active()) {
    case 1:  return "Автоматичний перехід виконано";
    case 0:  return "Автоматичний перехід не виконано";
    default: return "невідомо (час ще не синхронізовано)";
    }
}

int64_t time_next_dst_change(int64_t from)
{
    // Переходи відбуваються на початку години UTC — перебираємо години до ~400 днів уперед
    time_t t = static_cast<time_t>(from - from % 3600 + 3600);
    struct tm tm;
    localtime_r(&t, &tm);
    int cur = tm.tm_isdst > 0;
    for (int i = 0; i < 400 * 24; i++, t += 3600) {
        localtime_r(&t, &tm);
        if ((tm.tm_isdst > 0) != cur) {
            return static_cast<int64_t>(t);
        }
    }
    return 0;   // у цьому часовому поясі переходів немає
}

bool time_next_dst_date(char *buf, size_t size, bool *to_summer)
{
    buf[0] = '\0';
    int cur = time_dst_active();
    if (cur < 0) {
        return false;
    }
    int64_t next = time_next_dst_change(static_cast<int64_t>(time(nullptr)));
    if (next <= 0) {
        return false;
    }
    time_t nt = static_cast<time_t>(next);
    struct tm tmv;
    localtime_r(&nt, &tmv);
    strftime(buf, size, "%d.%m.%Y", &tmv);
    *to_summer = cur == 0;
    return true;
}

int64_t time_resolve(int64_t ts, int64_t mono_us)
{
    if (ts > 0) {
        return ts;
    }
    if (mono_us < 0 || !time_is_synced()) {
        return 0;
    }
    int64_t ago_s = (esp_timer_get_time() - mono_us) / 1000000;
    return static_cast<int64_t>(time(nullptr)) - ago_s;
}

void fmt_datetime(int64_t ts, char *buf, size_t size)
{
    if (ts <= 0) {
        snprintf(buf, size, "час уточнюється");
        return;
    }
    time_t t = static_cast<time_t>(ts);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(buf, size, "%d.%m.%Y %H:%M", &tmv);
}

void fmt_hhmm(int64_t ts, char *buf, size_t size)
{
    if (ts <= 0) {
        snprintf(buf, size, "час уточнюється");
        return;
    }
    time_t t = static_cast<time_t>(ts);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(buf, size, "%H:%M", &tmv);
}

void fmt_duration(int64_t seconds, char *buf, size_t size)
{
    if (seconds < 0) {
        seconds = 0;
    }
    unsigned days = static_cast<unsigned>(seconds / 86400);
    unsigned hours = static_cast<unsigned>((seconds % 86400) / 3600);
    unsigned minutes = static_cast<unsigned>((seconds % 3600) / 60);
    unsigned secs = static_cast<unsigned>(seconds % 60);

    size_t n = 0;
    buf[0] = '\0';
    auto add = [&](const char *fmt, unsigned v) {
        if (n < size) {
            int w = snprintf(buf + n, size - n, fmt, v);
            if (w > 0) {
                n += static_cast<size_t>(w);
            }
        }
    };
    if (days > 0) {
        add("%u д. ", days);
    }
    if (hours > 0 || days > 0) {
        add("%u год. ", hours);
    }
    if (minutes > 0 || hours > 0 || days > 0) {
        add("%u хв. ", minutes);
    }
    if (minutes < 10 && hours == 0 && days == 0) {
        add("%u сек.", secs);
    }
    // прибираємо кінцевий пробіл
    if (n > 0 && n < size && buf[n - 1] == ' ') {
        buf[n - 1] = '\0';
    }
}
