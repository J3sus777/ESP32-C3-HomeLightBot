#include "time_sync.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/time.h>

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
        cfg::kNtpServerCount, ESP_SNTP_SERVER_LIST(cfg::kNtpServers[0], cfg::kNtpServers[1]));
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
    case 1:  return "так";
    case 0:  return "ні, зимовий";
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
    if (seconds < 60) {
        snprintf(buf, size, "менше хвилини");
        return;
    }
    const unsigned total = static_cast<unsigned>((seconds + 30) / 60);   // хвилини
    const unsigned d = total / 1440;
    const unsigned h = total % 1440 / 60;
    const unsigned m = total % 60;
    if (d > 0) {   // хвилини на добу вже не важливі
        const char *w = d % 10 == 1 && d % 100 != 11                                   ? "день"
                        : d % 10 >= 2 && d % 10 <= 4 && (d % 100 < 12 || d % 100 > 14) ? "дні"
                                                                                       : "днів";
        if (h > 0) {
            snprintf(buf, size, "%u %s %u год", d, w, h);
        } else {
            snprintf(buf, size, "%u %s", d, w);
        }
    } else if (h > 0 && m > 0) {
        snprintf(buf, size, "%u год %u хв", h, m);
    } else if (h > 0) {
        snprintf(buf, size, "%u год", h);
    } else {
        snprintf(buf, size, "%u хв", m);
    }
}

int64_t clock_span_s(int64_t from_ts, int64_t to_ts)
{
    if (to_ts <= from_ts) {   // годинник могли підвести назад
        return 0;
    }
    return to_ts - from_ts < 60 ? to_ts - from_ts : (to_ts / 60 - from_ts / 60) * 60;
}

void time_set_from_http_date(const char *date)
{
    static const char kMon[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = "";
    int d, y, h, mi, s;
    if (time_is_synced() || sscanf(date, "%*3s, %d %3s %d %d:%d:%d", &d, mon, &y, &h, &mi, &s) != 6) {
        return;
    }
    const char *p = strstr(kMon, mon);
    if (!p || y < cfg::kMinValidYear) {
        return;
    }
    // Дні від 01.01.1970 (UTC), без timegm — у newlib його немає
    int m = static_cast<int>(p - kMon) / 3 + 1;
    y -= m <= 2;
    int yoe = y % 400;
    int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t days = static_cast<int64_t>(y / 400) * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
    struct timeval tv = {};
    tv.tv_sec = static_cast<time_t>(days * 86400 + h * 3600 + mi * 60 + s);
    settimeofday(&tv, nullptr);
    ESP_LOGW(TAG, "NTP мовчить — час узято з відповіді сервера: %s", date);
}
