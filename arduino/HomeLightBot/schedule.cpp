#include "schedule.h"

#include <atomic>
#include <initializer_list>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "hlb_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "app_state.h"
#include "config.h"
#include "dtek_channel.h"
#include "ota.h"
#include "ping.h"
#include "power_monitor.h"
#include "storage.h"
#include "telegram.h"
#include "time_sync.h"

static const char *TAG = "sched";

namespace {

// Стан півгодини
enum : uint8_t { kOn = 0, kOff = 1, kMaybe = 2, kNone = 0xFF };
constexpr int kHalves = 48;
constexpr int kDays = 3;
constexpr int64_t kHalfSec = 1800;

struct Day {
    int64_t midnight;          // Unix-час початку доби (ключ дня в дзеркалі)
    uint8_t half[kHalves];
};

// Зберігається в NVS як blob; при зміні структури — збільшити версію
struct Cache {
    uint32_t version;
    char region[kSchedRegionLen];
    char group[kSchedGroupLen];
    int64_t fetched_ts;
    char src_update[20];
    Day days[kDays];
};
constexpr uint32_t kCacheVersion = 2;

SemaphoreHandle_t s_mtx;
TaskHandle_t s_task;
Cache s_cache;                    // під s_mtx
Cache s_old;                      // під s_mtx: графік до останньої зміни (для «Було: …»)
char s_group[kSchedGroupLen];     // під s_mtx; "" — синхронізацію вимкнено
char s_region[kSchedRegionLen];   // під s_mtx; "" — синхронізацію вимкнено
uint32_t s_gen;                   // під s_mtx; змінюється з кожною зміною черги
char s_error[64];                 // під s_mtx
bool s_loading;                   // під s_mtx
std::atomic<bool> s_force{true};
std::atomic<uint8_t> s_emerg{0};             // біти kSchedEmerg*: банер або канал ДТЕК
uint8_t s_district;                          // під s_mtx: район області 1…7, 0 — не вибрано
std::atomic<uint32_t> s_place_gen{0};        // змінюється під s_mtx з розташуванням чи районом
// Джерела; пише лише задача sched
uint8_t s_banner;
bool s_banner_known;
bool s_ch_known;
int64_t s_ch_next_ms;
DtekState s_ch;
uint32_t s_ch_hit;                           // останній пост про відключення у місці користувача
uint32_t s_ch_named;                         // … де район названо прямо
uint8_t s_ch_flags;                          // під s_mtx
char s_ch_text[kDtekPostLen];                // під s_mtx
char s_ch_error[64];                         // під s_mtx
int64_t s_ch_ts;                             // під s_mtx
char s_attention[kSchedAttentionLen];        // під s_mtx: текст банера
// Перевірка зв'язку з дзеркалом: 0 — немає, 1 — триває, 2 — успіх, 3 — помилка
std::atomic<int> s_check_state{0};
char s_check_text[160];   // пише лише задача sched, до зміни s_check_state

void check_done(bool ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void check_done(bool ok, const char *fmt, ...)
{
    if (s_check_state.load() != 1) {
        return;   // перевірку не просили — звичайне фонове оновлення
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_check_text, sizeof(s_check_text), fmt, ap);
    va_end(ap);
    s_check_state = ok ? 2 : 3;
}

class Lock {
public:
    Lock() { xSemaphoreTake(s_mtx, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(s_mtx); }
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
};

void copy_str(char *dst, size_t size, const char *src)
{
    size_t n = strnlen(src, size - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void clear_cache(Cache *c)
{
    memset(c, 0, sizeof(*c));
    for (Day &d : c->days) {
        memset(d.half, kNone, sizeof(d.half));
    }
}

// ---------------------------------------------------------------------------
// Потоковий розбір JSON (файл ~70 КБ): лише fact.data.<день>.GPV<черга>
// ---------------------------------------------------------------------------
class Sax {
public:
    void reset(const char *gpv)
    {
        copy_str(gpv_, sizeof(gpv_), gpv);
        depth_ = 0;
        in_str_ = esc_ = in_prim_ = false;
        len_ = 0;
        err_ = false;
        ndays = 0;
        update[0] = '\0';
        attention[0] = '\0';
        att_len_ = 0;
        cap_ = false;
        uni_ = 0;
        for (Day &d : days) {
            d.midnight = 0;
            memset(d.half, kNone, sizeof(d.half));
        }
    }

    void feed(const char *p, size_t n)
    {
        for (size_t i = 0; i < n && !err_; i++) {
            char c = p[i];
            if (in_str_) {
                if (uni_ > 0) {   // \uXXXX
                    uni_val_ = uni_val_ * 16 + static_cast<uint32_t>(hexval(c));
                    if (--uni_ == 0 && cap_) {
                        att_utf8(uni_val_);
                    }
                } else if (esc_) {
                    add(c);
                    esc_ = false;
                    if (c == 'u') {
                        uni_ = 4;
                        uni_val_ = 0;
                    } else if (cap_) {
                        att_add(c == 'n' || c == 'r' || c == 't' ? ' ' : c);
                    }
                } else if (c == '\\') {
                    esc_ = true;
                } else if (c == '"') {
                    in_str_ = false;
                    cap_ = false;
                    end_string();
                } else {
                    add(c);
                    if (cap_) {
                        att_add(c);
                    }
                }
                continue;
            }
            if (in_prim_) {
                if (c != ',' && c != '}' && c != ']' && c != ' ' && c != '\n' && c != '\r' && c != '\t') {
                    add(c);
                    continue;
                }
                in_prim_ = false;
                buf_[len_] = '\0';
                on_value(buf_);
            }
            switch (c) {
            case '"':
                in_str_ = true;
                len_ = 0;
                cap_ = is_attention_text();
                if (cap_) {
                    att_len_ = 0;
                    attention[0] = '\0';
                }
                break;
            case '{': push(true); break;
            case '[': push(false); break;
            case '}':
            case ']': pop(); break;
            case ':': if (top()) top()->want_key = false; break;
            case ',': if (top() && top()->obj) top()->want_key = true; break;
            case ' ': case '\n': case '\r': case '\t': break;
            default: in_prim_ = true; len_ = 0; add(c); break;
            }
        }
    }

    bool ok() const { return !err_ && depth_ == 0 && !in_str_; }

    Day days[kDays];
    int ndays = 0;
    char update[20];
    char attention[kSchedAttentionLen];   // банер ДТЕК (attention.text)

private:
    // Значення attention.text: рядок у об'єкті "attention" під ключем "text"
    bool is_attention_text()
    {
        Frame *f = top();
        return depth_ == 2 && f && f->obj && !f->want_key && !strcmp(f->name, "attention") && !strcmp(f->key, "text");
    }

    static int hexval(char c)
    {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return 0;
    }

    void att_add(char c)
    {
        if (att_len_ + 1 < sizeof(attention)) {
            attention[att_len_++] = c;
            attention[att_len_] = '\0';
        }
    }

    void att_utf8(uint32_t u)
    {
        if (u < 0x80) {
            att_add(static_cast<char>(u));
        } else if (u < 0x800) {
            if (att_len_ + 3 < sizeof(attention)) {
                att_add(static_cast<char>(0xC0 | (u >> 6)));
                att_add(static_cast<char>(0x80 | (u & 0x3F)));
            }
        } else if (att_len_ + 4 < sizeof(attention)) {
            att_add(static_cast<char>(0xE0 | (u >> 12)));
            att_add(static_cast<char>(0x80 | ((u >> 6) & 0x3F)));
            att_add(static_cast<char>(0x80 | (u & 0x3F)));
        }
    }

    size_t att_len_ = 0;
    bool cap_ = false;
    int uni_ = 0;
    uint32_t uni_val_ = 0;

    static constexpr int kMaxDepth = 8;
    struct Frame {
        bool obj;
        bool want_key;
        char name[16];   // ключ, під яким цей об'єкт лежить у батьківському
        char key[16];    // поточний ключ усередині об'єкта
    };

    Frame *top() { return (depth_ > 0 && depth_ <= kMaxDepth) ? &st_[depth_ - 1] : nullptr; }

    void add(char c)
    {
        if (len_ + 1 < sizeof(buf_)) {
            buf_[len_++] = c;
        }
    }

    void push(bool obj)
    {
        if (depth_ < kMaxDepth) {
            Frame &f = st_[depth_];
            f.obj = obj;
            f.want_key = obj;
            f.key[0] = '\0';
            Frame *parent = top();
            copy_str(f.name, sizeof(f.name), (parent && parent->obj) ? parent->key : "");
        }
        depth_++;
    }

    void pop()
    {
        if (--depth_ < 0) {
            err_ = true;
        }
    }

    void end_string()
    {
        buf_[len_] = '\0';
        Frame *f = top();
        if (f && f->obj && f->want_key) {
            copy_str(f->key, sizeof(f->key), buf_);
        } else {
            on_value(buf_);
        }
    }

    void on_value(const char *v)
    {
        if (depth_ == 2 && !strcmp(st_[1].name, "fact") && !strcmp(st_[1].key, "update")) {
            // Лише цифри, крапки, двокрапки й пробіли — рядок іде в JSON веб-інтерфейсу
            size_t n = 0;
            for (; *v && n + 1 < sizeof(update); v++) {
                if ((*v >= '0' && *v <= '9') || *v == '.' || *v == ':' || *v == ' ') {
                    update[n++] = *v;
                }
            }
            update[n] = '\0';
            return;
        }
        if (depth_ != 5 || strcmp(st_[1].name, "fact") || strcmp(st_[2].name, "data") ||
            strcmp(st_[4].name, gpv_)) {
            return;
        }
        int hour = atoi(st_[4].key);   // "1" … "24": 1 — 00:00–01:00
        int64_t midnight = strtoll(st_[3].name, nullptr, 10);
        if (hour < 1 || hour > 24 || midnight <= 0) {
            return;
        }
        Day *d = day_for(midnight);
        if (!d) {
            return;
        }
        uint8_t a = kNone;
        uint8_t b = kNone;
        if (!strcmp(v, "yes")) { a = kOn; b = kOn; }
        else if (!strcmp(v, "no")) { a = kOff; b = kOff; }
        else if (!strcmp(v, "first")) { a = kOff; b = kOn; }
        else if (!strcmp(v, "second")) { a = kOn; b = kOff; }
        else if (!strcmp(v, "maybe")) { a = kMaybe; b = kMaybe; }
        else if (!strcmp(v, "mfirst")) { a = kMaybe; b = kOn; }
        else if (!strcmp(v, "msecond")) { a = kOn; b = kMaybe; }
        d->half[(hour - 1) * 2] = a;
        d->half[(hour - 1) * 2 + 1] = b;
    }

    Day *day_for(int64_t midnight)
    {
        for (int i = 0; i < ndays; i++) {
            if (days[i].midnight == midnight) {
                return &days[i];
            }
        }
        if (ndays >= kDays) {
            return nullptr;
        }
        days[ndays].midnight = midnight;
        return &days[ndays++];
    }

    char gpv_[12];
    Frame st_[kMaxDepth];
    int depth_ = 0;
    bool in_str_ = false;
    bool esc_ = false;
    bool in_prim_ = false;
    char buf_[32];
    size_t len_ = 0;
    bool err_ = false;
};

// Діагностика збою з'єднання: яку адресу дав DNS (мережа може блокувати хост)
void log_dns(const char *host)
{
    struct addrinfo hints = {};
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = nullptr;
    int rc = getaddrinfo(host, "443", &hints, &res);
    if (rc != 0 || !res) {
        ESP_LOGW(TAG, "DNS: %s не знайдено (код %d)", host, rc);
        return;
    }
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        char ip[48] = "";
        if (a->ai_family == AF_INET) {
            inet_ntop(AF_INET, &reinterpret_cast<struct sockaddr_in *>(a->ai_addr)->sin_addr, ip, sizeof(ip));
        } else if (a->ai_family == AF_INET6) {
            inet_ntop(AF_INET6, &reinterpret_cast<struct sockaddr_in6 *>(a->ai_addr)->sin6_addr, ip, sizeof(ip));
        }
        ESP_LOGW(TAG, "DNS: %s -> %s", host, ip);
    }
    freeaddrinfo(res);
}

Sax s_sax;            // лише задача sched
char s_chunk[1024];   // лише задача sched

// parsed — файл прочитано повністю (банер дійсний, навіть якщо графіка в ньому немає)
bool fetch(const char *region, const char *group, Cache *out, char *err, size_t err_size, bool *parsed)
{
    *parsed = false;
    char gpv[12];
    snprintf(gpv, sizeof(gpv), "GPV%s", group);
    s_sax.reset(gpv);
    char url[128];
    snprintf(url, sizeof(url), "%s%s.json", cfg::kSchedUrlBase, region);

    esp_http_client_config_t c = {};
    c.url = url;
    c.timeout_ms = cfg::kSchedHttpTimeoutMs;
    c.crt_bundle_attach = esp_crt_bundle_attach;
    c.buffer_size = 1024;
    c.buffer_size_tx = 512;
    esp_http_client_handle_t cl = esp_http_client_init(&c);
    if (!cl) {
        snprintf(err, err_size, "мало пам'яті");
        return false;
    }
    bool ok = false;
    esp_err_t e = esp_http_client_open(cl, 0);
    if (e != ESP_OK) {
        snprintf(err, err_size, "немає з'єднання (%s)", esp_err_to_name(e));
        log_dns(cfg::kSchedHost);
    } else {
        esp_http_client_fetch_headers(cl);
        int status = esp_http_client_get_status_code(cl);
        if (status != 200) {
            snprintf(err, err_size, "дзеркало відповіло HTTP %d", status);
        } else {
            size_t total = 0;
            int r;
            while ((r = esp_http_client_read(cl, s_chunk, sizeof(s_chunk))) > 0) {
                s_sax.feed(s_chunk, static_cast<size_t>(r));
                total += static_cast<size_t>(r);
                if (total > cfg::kSchedMaxBytes) {
                    break;
                }
            }
            if (r < 0 || total > cfg::kSchedMaxBytes || !esp_http_client_is_complete_data_received(cl)) {
                snprintf(err, err_size, "завантаження обірвалося (%u Б)", (unsigned)total);
            } else if (!s_sax.ok()) {
                snprintf(err, err_size, "не вдалося розібрати графік");
            } else {
                *parsed = true;
                ok = s_sax.ndays > 0;
                if (!ok) {
                    snprintf(err, err_size, "графік черги %s ще не опублікували", group);
                }
            }
        }
    }
    esp_http_client_close(cl);
    esp_http_client_cleanup(cl);
    if (!ok) {
        return false;
    }

    clear_cache(out);
    out->version = kCacheVersion;
    copy_str(out->region, sizeof(out->region), region);
    copy_str(out->group, sizeof(out->group), group);
    out->fetched_ts = time(nullptr);
    copy_str(out->src_update, sizeof(out->src_update), s_sax.update);
    // Дні — за зростанням
    for (int i = 0; i < s_sax.ndays; i++) {
        out->days[i] = s_sax.days[i];
    }
    for (int i = 1; i < s_sax.ndays; i++) {
        for (int j = i; j > 0 && out->days[j - 1].midnight > out->days[j].midnight; j--) {
            Day t = out->days[j];
            out->days[j] = out->days[j - 1];
            out->days[j - 1] = t;
        }
    }
    return true;
}

bool same_content(const Cache &a, const Cache &b)
{
    return !strcmp(a.region, b.region) && !strcmp(a.group, b.group) && !strcmp(a.src_update, b.src_update) &&
           !memcmp(a.days, b.days, sizeof(a.days));
}

// ---------------------------------------------------------------------------
// Пошук у графіку (під s_mtx)
// ---------------------------------------------------------------------------
int64_t local_midnight(int64_t ts, int day_offset)
{
    time_t t = static_cast<time_t>(ts);
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_mday += day_offset;
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return static_cast<int64_t>(mktime(&tm));
}

uint8_t slot_at(int64_t ts)
{
    time_t t = static_cast<time_t>(ts);
    struct tm tm;
    localtime_r(&t, &tm);
    int idx = tm.tm_hour * 2 + (tm.tm_min >= 30 ? 1 : 0);
    int64_t mid = local_midnight(ts, 0);
    for (const Day &d : s_cache.days) {
        if (d.midnight != 0 && d.midnight == mid) {
            return d.half[idx];
        }
    }
    return kNone;
}

int64_t slot_start(int64_t ts)
{
    time_t t = static_cast<time_t>(ts);
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_min = tm.tm_min >= 30 ? 30 : 0;
    tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return static_cast<int64_t>(mktime(&tm));
}

bool is_off(uint8_t s) { return s == kOff || s == kMaybe; }

// Кінець блоку відключення, що містить ts: початок першої півгодини зі світлом; 0 — невідомо.
// known — до якого часу графік відомий, якщо кінець невідомий.
int64_t block_end(int64_t ts, int64_t *known = nullptr)
{
    int64_t t = slot_start(ts);
    const uint8_t kind = slot_at(t);   // «вимкнуть» і «можливо вимкнуть» — різні проміжки
    for (int i = 0; i < kHalves * kDays; i++, t += kHalfSec) {
        uint8_t s = slot_at(t);
        if (s != kind && s != kNone) {
            return t;
        }
        if (s == kNone) {
            if (known) {
                *known = i > 0 ? t : 0;
            }
            return 0;
        }
    }
    return 0;
}

// Початок блоку відключення, що містить ts: перша півгодина без світла поспіль; 0 — невідомо
int64_t block_start(int64_t ts)
{
    int64_t t = slot_start(ts);
    for (int i = 0; i < kHalves * kDays; i++) {
        if (slot_at(t - kHalfSec) != slot_at(t)) {
            return t;   // до відомого графіка — рахуємо від його початку
        }
        t -= kHalfSec;
    }
    return 0;
}

esp_err_t notify_task()
{
    s_force = true;
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
    return ESP_OK;
}

// Попередження за kSchedRemindSec до відключення (коли світло є); кожен блок — один раз.
void check_reminder()
{
    static int64_t s_reminded_start = -1;   // -1 — ще не прочитано з NVS
    if (s_reminded_start < 0) {
        storage_get_i64("sched_remind", &s_reminded_start);
    }
    if (!time_is_synced() || s_emerg.load() != 0) {
        return;   // під час аварійних / екстрених відключень графік не діє
    }
    PowerState st;
    state_get_power(&st);
    if (!st.power_on || power_state_age_s(st) < static_cast<int64_t>(cfg::kConfirmMs / 1000) + 10) {
        return;   // світла немає або щойно дали — спершу сповіщення про це
    }
    int64_t now = time(nullptr);
    int64_t start = 0;
    int64_t end = 0;
    bool possible = false;
    if (!schedule_next_off(now, &start, &end, &possible)) {
        return;
    }
    int64_t left = start - now;
    if (left <= 0 || left > cfg::kSchedRemindSec || start == s_reminded_start) {
        return;
    }
    s_reminded_start = start;
    storage_set_i64("sched_remind", start);
    TgEvent ev = {};
    ev.type = TgEventType::Reminder;
    ev.lost_boot_mono_us = -1;
    ev.ts = now;
    ev.mono_us = esp_timer_get_time();
    ev.off_mono_us = -1;
    ev.sched_start = start;
    ev.sched_end = end;
    ev.sched_possible = possible;
    {
        Lock l;
        copy_str(ev.sched_group, sizeof(ev.sched_group), s_group);
    }
    telegram_post(ev);
    ESP_LOGI(TAG, "Попередження: відключення за графіком через %d хв", static_cast<int>((left + 59) / 60));
}

const Day *find_day(const Cache &c, int64_t midnight)
{
    for (const Day &d : c.days) {
        if (d.midnight != 0 && d.midnight == midnight) {
            return &d;
        }
    }
    return nullptr;
}

// Що змінилося в графіку черги між старим і новим (лише сьогодні й завтра)
uint8_t detect_changes(const Cache &old, const Cache &fresh)
{
    if (old.fetched_ts == 0 || strcmp(old.group, fresh.group) != 0) {
        return 0;   // перше завантаження або нова черга — це не «оновлення»
    }
    int64_t now = time(nullptr);
    uint8_t flags = 0;
    for (int off = 0; off < 2; off++) {
        int64_t mid = local_midnight(now, off);
        const Day *a = find_day(old, mid);
        const Day *b = find_day(fresh, mid);
        if (!b) {
            continue;
        }
        int from = 0;   // сьогодні — лише від поточної півгодини: минулі години вже не цікаві
        if (off == 0) {
            time_t t = static_cast<time_t>(now);
            struct tm tm;
            localtime_r(&t, &tm);
            from = tm.tm_hour * 2 + (tm.tm_min >= 30 ? 1 : 0);
        }
        if (a && memcmp(a->half + from, b->half + from, sizeof(a->half) - from) != 0) {
            flags |= off == 0 ? kSchedChangeToday : kSchedChangeTomorrow;
        } else if (!a && off == 1) {
            flags |= kSchedNewTomorrow;
        }
    }
    return flags;
}

// Обрізати незавершений UTF-8 символ у кінці (банер міг не влізти в буфер)
void utf8_trim(char *s)
{
    size_t n = strlen(s);
    size_t i = n;
    while (i > 0 && (static_cast<uint8_t>(s[i - 1]) & 0xC0) == 0x80) {
        i--;
    }
    if (i > 0) {
        uint8_t lead = static_cast<uint8_t>(s[i - 1]);
        size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
        if (n - (i - 1) < need) {
            s[i - 1] = '\0';
        }
    }
}

// «…запроваджені аварійні / екстрені відключення» -> біти; «скасовано» — нічого не діє
uint8_t classify_banner(const char *s)
{
    return (dtek_text_signal(s, "аварійн") > 0 ? kSchedEmergAvar : 0) |
           (dtek_text_signal(s, "екстрен") > 0 ? kSchedEmergExtra : 0);
}

// Банер ДТЕК з дзеркала; сповіщення надсилає update_emerg()
void process_banner(const char *text)
{
    {
        Lock l;
        if (strcmp(s_attention, text) != 0) {
            ESP_LOGI(TAG, "Банер ДТЕК: %s", text[0] ? text : "(немає)");
        }
        copy_str(s_attention, sizeof(s_attention), text);
    }
    s_banner = classify_banner(text);
    s_banner_known = true;
}

// Місця користувача в каналі ДТЕК; під s_mtx
uint8_t place_mask()
{
    if (!s_region[0]) {
        return 0;
    }
    if (!strcmp(s_region, "kyiv")) {
        return kDtekKyiv;
    }
    return s_district ? static_cast<uint8_t>(1u << (s_district - 1)) : kDtekOblast;
}

// Завантажити й розібрати канал ДТЕК; у разі помилки попередній стан лишається
bool fetch_channel(uint32_t gen, char *err, size_t err_size)
{
    static DtekParser s_parser;   // ~7 КБ — не на стеку
    uint8_t target;
    {
        Lock l;
        target = place_mask();
    }
    DtekState st = s_ch;
    s_parser.begin(&st, target);

    esp_http_client_config_t c = {};
    c.url = cfg::kDtekUrl;
    c.timeout_ms = cfg::kSchedHttpTimeoutMs;
    c.crt_bundle_attach = esp_crt_bundle_attach;
    c.buffer_size = 1024;
    c.buffer_size_tx = 512;
    esp_http_client_handle_t cl = esp_http_client_init(&c);
    if (!cl) {
        snprintf(err, err_size, "мало пам'яті");
        return false;
    }
    bool ok = false;
    esp_err_t e = esp_http_client_open(cl, 0);
    if (e != ESP_OK) {
        snprintf(err, err_size, "немає з'єднання (%s)", esp_err_to_name(e));
    } else {
        esp_http_client_fetch_headers(cl);
        int status = esp_http_client_get_status_code(cl);
        size_t total = 0;
        int r = 0;
        while (status == 200 && total <= cfg::kSchedMaxBytes &&
               (r = esp_http_client_read(cl, s_chunk, sizeof(s_chunk))) > 0) {
            s_parser.feed(s_chunk, static_cast<size_t>(r));
            total += static_cast<size_t>(r);
        }
        if (status != 200) {
            snprintf(err, err_size, "HTTP %d", status);
        } else if (r < 0 || total > cfg::kSchedMaxBytes || !esp_http_client_is_complete_data_received(cl)) {
            snprintf(err, err_size, "завантаження обірвалося (%u Б)", (unsigned)total);
        } else if (s_parser.posts == 0) {
            snprintf(err, err_size, "на сторінці немає постів");
        } else {
            ok = true;
        }
    }
    esp_http_client_close(cl);
    esp_http_client_cleanup(cl);
    if (!ok) {
        return false;
    }
    Lock l;
    if (gen == s_place_gen) {   // інакше розташування змінили — перечитаємо
        s_ch = st;
        s_ch_hit = s_parser.hit_id;
        s_ch_named = s_parser.named_id;
        copy_str(s_ch_text, sizeof(s_ch_text), s_parser.hit_text);
    }
    return true;
}

// Раз на kDtekRefreshMs (або примусово разом із графіком)
void channel_poll(uint32_t gen)
{
    static int s_fails = 0;
    int64_t now_ms = esp_timer_get_time() / 1000;
    if (!s_force.load() && now_ms < s_ch_next_ms) {
        return;
    }
    char err[64] = "";
    bool ok = false;
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < cfg::kSchedMinFreeBlock) {
        snprintf(err, sizeof(err), "мало пам'яті для TLS");
    } else {
        xSemaphoreTake(g_tls_mutex, portMAX_DELAY);
        ok = fetch_channel(gen, err, sizeof(err));
        xSemaphoreGive(g_tls_mutex);
    }
    if (ok) {
        s_fails = 0;
        ESP_LOGI(TAG, "Канал ДТЕК прочитано, останній пост про відключення у вас: %lu", (unsigned long)s_ch_hit);
    } else {
        s_fails++;
        ESP_LOGW(TAG, "Канал ДТЕК не прочитано: %s", err);
    }
    if (ok || s_fails >= cfg::kDtekFailMax) {
        s_ch_known = true;
    }
    {
        Lock l;
        copy_str(s_ch_error, sizeof(s_ch_error), err);
        if (ok) {
            s_ch_ts = time(nullptr);
        }
    }
    s_ch_next_ms = esp_timer_get_time() / 1000 + (ok ? cfg::kDtekRefreshMs : cfg::kSchedRetryMs);
}

// Об'єднати банер і канал: зміни — у Telegram
void update_emerg(uint32_t gen)
{
    static uint32_t s_posted = UINT32_MAX;   // останній пост, про який сповістили (MAX — ще не прочитано)
    static uint32_t s_posted_gen = 0;
    if (s_posted == UINT32_MAX) {
        storage_load_emerg_post(&s_posted);
    }
    if (s_posted_gen != gen) {   // нове місце — про його пости ще не сповіщали
        s_posted = 0;
        s_posted_gen = gen;
    }
    const int64_t ts = time(nullptr);
    uint8_t channel = 0;
    uint8_t expired = 0;
    uint8_t old;
    uint8_t now;
    bool named_new;
    uint32_t hit;
    {
        Lock l;
        if (gen != s_place_gen) {
            return;
        }
        uint8_t target = place_mask();
        for (int k = 0; k < 2; k++) {
            uint8_t bit = k == 0 ? kSchedEmergAvar : kSchedEmergExtra;
            for (int i = 0; i < 8; i++) {
                uint32_t on = (target & (1u << i)) ? s_ch.on_ts[k][i] : 0;
                if (on) {
                    (ts - on < cfg::kDtekTtlSec ? channel : expired) |= bit;
                }
            }
        }
        old = s_emerg.load();
        now = s_banner | channel;
        if (!s_banner_known || !s_ch_known) {
            now |= old;   // скасовуємо, лише коли відомі обидва джерела
        }
        s_emerg = now;
        s_ch_flags = channel;
        hit = s_ch_hit;
        named_new = s_district && channel && s_ch_named > s_posted;
    }
    for (uint8_t bit : {kSchedEmergAvar, kSchedEmergExtra}) {
        if ((now ^ old) & bit) {
            bool on = (now & bit) != 0;
            bool exp = !on && (expired & bit);
            ESP_LOGW(TAG, "ДТЕК: %s відключення %s", bit == kSchedEmergAvar ? "аварійні" : "екстрені",
                     on ? "запроваджено" : exp ? "давно не підтверджено" : "скасовано");
            schedule_post_emerg_event(exp ? bit | kSchedEmergExpired : bit, on, false);
        }
    }
    if (now != old) {
        storage_save_emerg(now);
    }
    bool started = (now & ~old & channel) != 0;
    if (!started && named_new) {   // уже діють, але ДТЕК знову написав саме про цей район
        uint8_t kind = (channel & kSchedEmergExtra) ? kSchedEmergExtra : kSchedEmergAvar;
        ESP_LOGI(TAG, "Новий пост ДТЕК про район користувача: %lu", (unsigned long)hit);
        schedule_post_emerg_event(kind | kSchedEmergOngoing, true, false);
    }
    if ((started || named_new) && hit > s_posted) {
        s_posted = hit;
        storage_save_emerg_post(hit);
    }
}

void post_sched_event(TgEventType type, uint8_t flags)
{
    TgEvent ev = {};
    ev.type = type;
    ev.lost_boot_mono_us = -1;
    ev.ts = time(nullptr);
    ev.mono_us = esp_timer_get_time();
    ev.off_mono_us = -1;
    ev.sched_start = local_midnight(ev.ts, 0);
    ev.sched_flags = flags;
    {
        Lock l;
        copy_str(ev.sched_group, sizeof(ev.sched_group), s_group);
    }
    telegram_post(ev);
}

// Щоденний графік на сьогодні о kSchedDailyHour; за 10 хв до того — свіже завантаження
void check_daily()
{
    static int64_t s_sent_day = -1;      // -1 — ще не прочитано з NVS
    static int64_t s_prefetch_day = 0;
    if (!time_is_synced()) {
        return;
    }
    bool have_today;
    {
        Lock l;
        if (!s_group[0]) {
            return;
        }
        have_today = find_day(s_cache, local_midnight(time(nullptr), 0)) != nullptr;
    }
    if (s_sent_day < 0) {
        storage_load_sched_daily(&s_sent_day);
    }
    int64_t now = time(nullptr);
    time_t t = static_cast<time_t>(now);
    struct tm tm;
    localtime_r(&t, &tm);
    int64_t today = local_midnight(now, 0);
    int minute_of_day = tm.tm_hour * 60 + tm.tm_min;
    if (minute_of_day >= cfg::kSchedDailyHour * 60 - 10 && minute_of_day < cfg::kSchedDailyHour * 60 &&
        s_prefetch_day != today) {
        s_prefetch_day = today;
        s_force = true;   // завантажити графік перед щоденним повідомленням
        return;
    }
    if (tm.tm_hour < cfg::kSchedDailyHour || tm.tm_hour >= cfg::kSchedDailyLastHour || s_sent_day == today ||
        !have_today) {   // графіка ще немає — надішлемо, щойно завантажиться
        return;
    }
    s_sent_day = today;
    storage_save_sched_daily(today);
    post_sched_event(TgEventType::SchedDaily, 0);
    ESP_LOGI(TAG, "Щоденний графік на сьогодні поставлено в чергу Telegram");
}

// Перехід на літній/зимовий час. Стан у NVS — перехід помітиться й після вимкнення.
void check_dst()
{
    static int s_last = -2;   // -2 — ще не прочитано з NVS
    int cur = time_dst_active();
    if (cur < 0) {
        return;   // час ще не синхронізовано
    }
    if (s_last == -2) {
        uint8_t saved = 0xFF;
        s_last = storage_load_dst(&saved) == ESP_OK && saved <= 1 ? saved : -1;
        if (s_last < 0) {
            // Перший запуск: просто запам'ятовуємо поточний стан
            storage_save_dst(static_cast<uint8_t>(cur));
            s_last = cur;
            ESP_LOGI(TAG, "Літній час: %s", time_dst_text());
            return;
        }
    }
    if (cur == s_last) {
        return;
    }
    s_last = cur;
    storage_save_dst(static_cast<uint8_t>(cur));
    ESP_LOGW(TAG, "Автоматичний перехід на %s час виконано", cur ? "літній" : "зимовий");
    schedule_post_dst_event(cur == 1);
}

// Тиждень без NTP — сповіщення (повтор раз на kNtpAlertSec)
void check_ntp()
{
    static int64_t s_saved_ts = -1;      // з NVS; -1 — ще не прочитано
    static int64_t s_alert_mono = -1;    // коли надіслали останнє сповіщення
    if (s_saved_ts < 0) {
        storage_load_ntp_ok(&s_saved_ts);
    }
    int64_t now_mono = esp_timer_get_time();
    int64_t last_mono = time_last_sync_mono();
    int64_t elapsed;
    int64_t last_ts;
    if (last_mono >= 0) {
        last_ts = time_last_sync_ts();
        if (last_ts - s_saved_ts >= cfg::kNtpPersistSec) {
            storage_save_ntp_ok(last_ts);
            s_saved_ts = last_ts;
        }
        elapsed = (now_mono - last_mono) / 1000000;
    } else {
        // У цьому завантаженні синхронізації ще не було: рахуємо від запуску або від збереженої
        last_ts = s_saved_ts;
        elapsed = now_mono / 1000000;
        if (s_saved_ts > 0 && time_is_synced()) {
            int64_t since_saved = static_cast<int64_t>(time(nullptr)) - s_saved_ts;
            if (since_saved > elapsed) {
                elapsed = since_saved;
            }
        }
    }
    if (elapsed < cfg::kNtpAlertSec) {
        s_alert_mono = -1;
        return;
    }
    if (s_alert_mono >= 0 && now_mono - s_alert_mono < cfg::kNtpAlertSec * 1000000) {
        return;
    }
    s_alert_mono = now_mono;
    ESP_LOGW(TAG, "Немає синхронізації з NTP уже %lld с — сповіщення в Telegram", (long long)elapsed);
    schedule_post_ntp_event(elapsed, last_ts);
}

// Мало пам'яті кілька перевірок поспіль — сповіщення (не частіше раз на добу)
void check_heap()
{
    static int s_low = 0;
    static int64_t s_alert_mono = -1;
    size_t total = heap_caps_get_total_size(MALLOC_CAP_8BIT);
    size_t free_b = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    size_t blk = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    bool low = free_b * 100 < total * cfg::kHeapWarnPct || blk < cfg::kHeapWarnBlock;
    if (!low) {
        s_low = 0;
        return;
    }
    if (++s_low < cfg::kHeapWarnChecks) {
        return;
    }
    int64_t now_mono = esp_timer_get_time();
    if (s_alert_mono >= 0 && now_mono - s_alert_mono < cfg::kHeapAlertRepeatSec * 1000000) {
        return;
    }
    s_alert_mono = now_mono;
    ESP_LOGW(TAG, "Мало пам'яті: вільно %u з %u, блок %u — сповіщення в Telegram", (unsigned)free_b,
             (unsigned)total, (unsigned)blk);
    schedule_post_mem_event();
}

// Графік не завантажується kSchedAlertSec — сповіщення, повтор з тим самим інтервалом.
// Час успіху в NVS раз на добу; зміна черги — новий відлік.
void check_sched_fetch()
{
    static int64_t s_saved = -1;            // з NVS; -1 — ще не прочитано
    static int64_t s_base_mono = 0;         // відлік, якщо успіху ще не було
    static uint32_t s_gen_seen = 0;
    static bool s_gen_init = false;
    static int64_t s_alert_mono = -1;
    if (s_saved < 0) {
        storage_load_sched_ok(&s_saved);
    }
    char group[kSchedGroupLen];
    bool failing;
    int64_t fetched;
    uint32_t gen;
    {
        Lock l;
        copy_str(group, sizeof(group), s_group);
        failing = s_error[0] != '\0' && !s_loading;
        fetched = s_cache.fetched_ts;
        gen = s_gen;
    }
    int64_t now_mono = esp_timer_get_time();
    if (!s_gen_init) {
        s_gen_seen = gen;
        s_gen_init = true;
    } else if (gen != s_gen_seen) {
        // Чергу змінили: старий успіх стосувався іншої черги
        s_gen_seen = gen;
        s_base_mono = now_mono;
        s_saved = 0;
        storage_save_sched_ok(0);
        s_alert_mono = -1;
    }
    if (!group[0]) {
        s_alert_mono = -1;
        return;
    }
    if (fetched - s_saved >= 24 * 3600) {
        storage_save_sched_ok(fetched);
        s_saved = fetched;
    }
    if (!failing) {
        s_alert_mono = -1;   // графік завантажується нормально (або ще пробуємо вперше)
        return;
    }
    int64_t last_ok = fetched > s_saved ? fetched : s_saved;
    int64_t elapsed;
    if (last_ok > 0 && time_is_synced()) {
        elapsed = static_cast<int64_t>(time(nullptr)) - last_ok;
    } else {
        elapsed = (now_mono - s_base_mono) / 1000000;
    }
    if (elapsed < cfg::kSchedAlertSec) {
        return;
    }
    if (s_alert_mono >= 0 && now_mono - s_alert_mono < cfg::kSchedAlertSec * 1000000) {
        return;
    }
    s_alert_mono = now_mono;
    ESP_LOGW(TAG, "Графік черги %s не завантажується вже %lld с — сповіщення в Telegram", group, (long long)elapsed);
    schedule_post_sched_lost_event(elapsed, last_ok);
}

void sched_task(void *)
{
    static Cache fresh;
    int64_t next_ms = 0;
    uint32_t place_seen = 0;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10000));
        check_reminder();
        check_daily();
        check_dst();
        check_ntp();
        check_heap();
        check_sched_fetch();
        ping_poll();   // бот Cloudflare (у цій же задачі — не одночасно із завантаженням графіка)
        ota_poll();    // заплановане оновлення прошивки
        if (!g_have_ip) {
            check_done(false, "немає підключення до Wi-Fi");
            continue;
        }
        if (!time_is_synced()) {
            check_done(false, "час ще не синхронізовано (NTP) — без нього сертифікат дзеркала не перевірити");
            continue;
        }
        char group[kSchedGroupLen];
        char region[kSchedRegionLen];
        uint32_t gen;
        {
            Lock l;
            copy_str(group, sizeof(group), s_group);
            copy_str(region, sizeof(region), s_region);
            gen = s_gen;
        }
        if (!group[0] || !region[0]) {
            check_done(false, "синхронізацію з графіками ДТЕК вимкнено");
            continue;
        }
        uint32_t place = s_place_gen.load();
        if (place != place_seen) {   // нове розташування чи район — джерела перечитуються
            place_seen = place;
            Lock l;
            s_banner = 0;
            s_banner_known = s_ch_known = false;
            s_ch_hit = s_ch_named = 0;
            s_ch_next_ms = next_ms = 0;
        }
        channel_poll(place);
        update_emerg(place);
        int64_t now_ms = esp_timer_get_time() / 1000;
        if (!s_force.exchange(false) && now_ms < next_ms) {
            continue;
        }
        if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < cfg::kSchedMinFreeBlock) {
            ESP_LOGW(TAG, "Мало пам'яті для TLS — графік завантажимо пізніше");
            check_done(false, "мало пам'яті для TLS — спробуйте за кілька хвилин");
            next_ms = now_ms + cfg::kSchedRetryMs;
            continue;
        }
        {
            Lock l;
            s_loading = true;
        }
        char err[64] = "";
        xSemaphoreTake(g_tls_mutex, portMAX_DELAY);   // не тримаємо два TLS-з'єднання одночасно
        bool parsed = false;
        bool ok = fetch(region, group, &fresh, err, sizeof(err), &parsed);
        xSemaphoreGive(g_tls_mutex);

        bool save = false;
        bool stale = false;
        uint8_t changes = 0;
        {
            Lock l;
            s_loading = false;
            if (gen != s_gen) {
                stale = true;   // чергу змінили — результат застарів
            } else if (ok) {
                save = !same_content(s_cache, fresh);
                changes = detect_changes(s_cache, fresh);
                if (changes) {
                    s_old = s_cache;
                }
                s_cache = fresh;
                s_error[0] = '\0';
            } else {
                copy_str(s_error, sizeof(s_error), err);
            }
        }
        if (stale) {
            ESP_LOGI(TAG, "Черга змінилася під час завантаження — завантажуємо для нової");
            s_force = true;
            continue;
        }
        if (ok) {
            if (save) {
                storage_save_sched_cache(&fresh, sizeof(fresh));
            }
            ESP_LOGI(TAG, "Графік черги %s оновлено (ДТЕК: %s)%s", group, fresh.src_update,
                     save ? " — є зміни, збережено" : "");
            if (changes) {
                ESP_LOGI(TAG, "Графік черги змінився (прапорці 0x%x) — сповіщення в Telegram", changes);
                post_sched_event(TgEventType::SchedUpdate, changes);
            }
        } else {
            ESP_LOGW(TAG, "Графік черги %s не завантажено: %s", group, err);
        }
        if (parsed) {
            utf8_trim(s_sax.attention);
            process_banner(s_sax.attention);
            update_emerg(place);
        }
        if (ok) {
            check_done(true, "графік черги %s завантажено з дзеркала (ДТЕК оновив: %s)", group, fresh.src_update);
        } else {
            check_done(false, "%s", err);
        }
        next_ms = esp_timer_get_time() / 1000 + (ok ? cfg::kSchedRefreshMs : cfg::kSchedRetryMs);
    }
}

} // namespace

uint8_t schedule_emergency() { return s_emerg.load(); }

void schedule_attention(char *buf, size_t size)
{
    Lock l;
    copy_str(buf, size, s_attention);
}

uint32_t schedule_emerg_text(uint8_t kind, char *buf, size_t size)
{
    Lock l;
    bool ch = (s_ch_flags & kind) && s_ch_text[0];
    copy_str(buf, size, ch ? s_ch_text : s_attention);
    return ch ? s_ch_hit : 0;
}

int64_t schedule_channel_info(char *err, size_t size)
{
    Lock l;
    copy_str(err, size, s_ch_error);
    return s_ch_ts;
}

uint8_t schedule_district()
{
    Lock l;
    return s_district;
}

esp_err_t schedule_set_district(int n)
{
    if (n < 0 || n > kDtekDistricts) {
        return ESP_ERR_INVALID_ARG;
    }
    {
        Lock l;
        if (s_district == n) {
            return ESP_OK;
        }
        s_district = static_cast<uint8_t>(n);
        s_place_gen++;
        s_emerg = 0;
        s_ch_flags = 0;
        s_ch_text[0] = '\0';
    }
    storage_save_emerg(0);
    storage_save_emerg_post(0);
    esp_err_t err = storage_save_sched_district(static_cast<uint8_t>(n));
    ESP_LOGW(TAG, "Район: %s", n ? dtek_district_name(n) : "не вибрано");
    notify_task();
    return err;
}

void schedule_post_emerg_event(uint8_t kind, bool on, bool test)
{
    TgEvent ev = {};
    ev.type = on ? TgEventType::EmergOn : TgEventType::EmergOff;
    ev.lost_boot_mono_us = -1;
    ev.ts = time(nullptr);
    ev.mono_us = esp_timer_get_time();
    ev.off_mono_us = -1;
    ev.sched_flags = kind;
    ev.sched_possible = test;   // тест: текст банера — зразок
    telegram_post(ev);
}

void schedule_post_dst_event(bool summer)
{
    TgEvent ev = {};
    ev.type = TgEventType::DstChange;
    ev.lost_boot_mono_us = -1;
    ev.ts = time(nullptr);
    ev.mono_us = esp_timer_get_time();
    ev.off_mono_us = -1;
    ev.dst_summer = summer;
    telegram_post(ev);
}

void schedule_post_sched_lost_event(int64_t elapsed_s, int64_t last_ok_ts)
{
    TgEvent ev = {};
    ev.type = TgEventType::SchedLost;
    ev.lost_boot_mono_us = -1;
    ev.ts = time(nullptr);
    ev.mono_us = esp_timer_get_time();
    ev.off_mono_us = -1;
    ev.ntp_elapsed_s = elapsed_s;
    ev.ntp_last_ts = last_ok_ts;
    {
        Lock l;
        copy_str(ev.sched_group, sizeof(ev.sched_group), s_group);
    }
    telegram_post(ev);
}

void schedule_post_ntp_event(int64_t elapsed_s, int64_t last_ts)
{
    TgEvent ev = {};
    ev.type = TgEventType::NtpLost;
    ev.lost_boot_mono_us = -1;
    ev.ts = time(nullptr);   // > 0 завжди: подія не чекає синхронізації часу
    ev.mono_us = esp_timer_get_time();
    ev.off_mono_us = -1;
    ev.ntp_elapsed_s = elapsed_s;
    ev.ntp_last_ts = last_ts;
    telegram_post(ev);
}

void schedule_post_mem_event()
{
    TgEvent ev = {};
    ev.type = TgEventType::LowMemory;
    ev.lost_boot_mono_us = -1;
    ev.ts = time(nullptr);
    ev.mono_us = esp_timer_get_time();
    ev.off_mono_us = -1;
    size_t total = heap_caps_get_total_size(MALLOC_CAP_8BIT);
    ev.mem_total = (uint32_t)total;
    ev.mem_used = (uint32_t)(total - heap_caps_get_free_size(MALLOC_CAP_8BIT));
    ev.mem_block = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    ev.mem_min = (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT);
    telegram_post(ev);
}

// ---------------------------------------------------------------------------
void schedule_init()
{
    s_mtx = xSemaphoreCreateMutex();
    configASSERT(s_mtx);
    clear_cache(&s_cache);
    char reg[kSchedRegionLen];
    if (storage_load_sched_region(reg, sizeof(reg)) != ESP_OK || (strcmp(reg, "off") && !schedule_region_valid(reg))) {
        copy_str(reg, sizeof(reg), cfg::kSchedDefaultRegion);   // старі налаштування — Київська область
    }
    copy_str(s_region, sizeof(s_region), strcmp(reg, "off") ? reg : "");
    storage_load_sched_group(s_group, sizeof(s_group));
    storage_load_sched_district(&s_district);
    if (s_district > kDtekDistricts) {
        s_district = 0;
    }
    uint8_t em = 0;
    storage_load_emerg(&em);
    s_emerg = em & (kSchedEmergAvar | kSchedEmergExtra);
    if (em) {
        ESP_LOGW(TAG, "Діють надзвичайні відключення за оголошенням ДТЕК (0x%x)", em);
    }
    if (!s_region[0]) {
        s_group[0] = '\0';   // синхронізацію вимкнено: збережена черга лишається в NVS
        s_emerg = 0;
        ESP_LOGI(TAG, "Синхронізацію з графіками ДТЕК вимкнено");
        return;
    }
    if (!schedule_group_valid(s_group)) {
        copy_str(s_group, sizeof(s_group), cfg::kSchedDefaultGroup);
    }
    static Cache loaded;
    if (storage_load_sched_cache(&loaded, sizeof(loaded)) == ESP_OK && loaded.version == kCacheVersion &&
        !strcmp(loaded.group, s_group) && !strcmp(loaded.region, s_region)) {
        s_cache = loaded;
        ESP_LOGI(TAG, "Черга %s, збережений графік від %s", s_group, s_cache.src_update);
    } else {
        ESP_LOGI(TAG, "Черга %s, збереженого графіка немає", s_group[0] ? s_group : "не задана");
    }
}

void schedule_start()
{
    xTaskCreate(sched_task, "sched", cfg::kSchedTaskStack, nullptr, cfg::kSchedTaskPrio, &s_task);
}

void schedule_request_check()
{
    s_check_state = 1;
    notify_task();   // примусове завантаження графіка зараз
}

int schedule_check_result(char *text, size_t size)
{
    int st = s_check_state.load();
    snprintf(text, size, "%s", st >= 2 ? s_check_text : "");
    return st;
}

void schedule_wake()
{
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

bool schedule_region_valid(const char *r)
{
    return r && (!strcmp(r, "kyiv") || !strcmp(r, "kyiv-region"));
}

const char *schedule_region_name(const char *r)
{
    return !strcmp(r, "kyiv") ? "Київ" : !strcmp(r, "kyiv-region") ? "Київська область" : "вимкнено";
}

int schedule_group_max(const char *r) { return !strcmp(r, "kyiv") ? 60 : 6; }

// "N.M": Київська область — N 1…6, M 1…2; Київ — N 1…60, M 1…2
static bool group_valid_for(const char *region, const char *g)
{
    if (!g || !schedule_region_valid(region)) {
        return false;
    }
    char *end = nullptr;
    long n = strtol(g, &end, 10);
    return end != g && end[0] == '.' && (end[1] == '1' || end[1] == '2') && end[2] == '\0' && n >= 1 &&
           n <= schedule_group_max(region) && g[0] != '0' && g[0] != '+' && g[0] != '-' && g[0] != ' ';
}

bool schedule_group_valid(const char *g)
{
    char r[kSchedRegionLen];
    {
        Lock l;
        copy_str(r, sizeof(r), s_region);
    }
    return group_valid_for(r, g);
}

// Вимкнути ("" / "off") або вибрати розташування; при зміні старий графік видаляється
esp_err_t schedule_set_region(const char *region)
{
    bool off = !region || !region[0] || !strcmp(region, "off");
    if (!off && !schedule_region_valid(region)) {
        return ESP_ERR_INVALID_ARG;
    }
    char group[kSchedGroupLen] = "";
    if (!off) {
        storage_load_sched_group(group, sizeof(group));
        if (!group_valid_for(region, group)) {
            copy_str(group, sizeof(group), cfg::kSchedDefaultGroup);
            storage_save_sched_group(group);
        }
    }
    {
        Lock l;
        if (!strcmp(s_region, off ? "" : region)) {
            return ESP_OK;
        }
        copy_str(s_region, sizeof(s_region), off ? "" : region);
        copy_str(s_group, sizeof(s_group), group);
        s_gen++;
        clear_cache(&s_cache);
        s_error[0] = '\0';
        s_attention[0] = '\0';
        s_place_gen++;
        s_emerg = 0;   // для нового місця — з нуля
        s_ch_flags = 0;
        s_ch_text[0] = '\0';
    }
    storage_save_emerg(0);
    storage_save_emerg_post(0);
    esp_err_t err = storage_save_sched_region(off ? "off" : region);
    storage_clear_sched_cache();
    if (off) {
        ESP_LOGW(TAG, "Синхронізацію з графіками ДТЕК вимкнено");
    } else {
        ESP_LOGW(TAG, "Розташування: %s, черга %s — завантажуємо графік", schedule_region_name(region), group);
    }
    notify_task();
    return err;
}

esp_err_t schedule_set_group(const char *group)
{
    if (!schedule_group_valid(group)) {
        return ESP_ERR_INVALID_ARG;
    }
    char old[kSchedGroupLen];
    {
        Lock l;
        if (!strcmp(s_group, group)) {
            return notify_task();   // та сама черга — лише оновити графік
        }
        copy_str(old, sizeof(old), s_group);
        copy_str(s_group, sizeof(s_group), group);
        s_gen++;
        clear_cache(&s_cache);
        s_error[0] = '\0';
    }
    esp_err_t err = storage_save_sched_group(group);
    storage_clear_sched_cache();
    ESP_LOGW(TAG, "Черга змінена: %s -> %s, старий графік видалено", old[0] ? old : "—", group);
    notify_task();
    return err;
}

void schedule_get_info(SchedInfo *out)
{
    Lock l;
    memset(out, 0, sizeof(*out));
    copy_str(out->region, sizeof(out->region), s_region);
    copy_str(out->group, sizeof(out->group), s_group);
    out->fetched_ts = s_cache.fetched_ts;
    copy_str(out->src_update, sizeof(out->src_update), s_cache.src_update);
    copy_str(out->error, sizeof(out->error), s_error);
    if (!s_group[0]) {
        out->state = SchedState::NoGroup;
    } else if (s_cache.fetched_ts == 0 || s_loading) {
        out->state = (s_error[0] && !s_loading) ? SchedState::Error : SchedState::Loading;
    } else {
        out->state = s_error[0] ? SchedState::Error : SchedState::Ok;
    }
}

SchedVerdict schedule_classify(int64_t ts)
{
    Lock l;
    SchedVerdict v = {};
    copy_str(v.group, sizeof(v.group), s_group);
    if (!s_group[0]) {
        v.kind = SchedKind::NoGroup;
        return v;
    }
    uint8_t now = ts > 0 ? slot_at(ts) : static_cast<uint8_t>(kNone);
    if (now == kNone) {
        v.kind = SchedKind::Unknown;
        return v;
    }
    // Фактично вимикають не секунда в секунду: дивимося і на сусідні моменти в межах допуску
    const int64_t tol = cfg::kSchedToleranceSec;
    const int64_t probes[] = {ts, ts + tol};   // раніше за графік — так; після його кінця світло вже мало бути
    for (int64_t p : probes) {
        uint8_t s = slot_at(p);
        if (s == kOff) {
            v.kind = SchedKind::Planned;
            v.until_ts = block_end(p, &v.known_ts);
            v.from_ts = block_start(p);
            return v;
        }
    }
    for (int64_t p : probes) {
        if (slot_at(p) == kMaybe) {
            v.kind = SchedKind::Possible;
            v.until_ts = block_end(p, &v.known_ts);
            v.from_ts = block_start(p);
            return v;
        }
    }
    v.kind = SchedKind::Unplanned;
    return v;
}

RestoreVerdict schedule_classify_restore(int64_t off_ts, int64_t on_ts)
{
    RestoreVerdict v = {};
    {
        Lock l;
        copy_str(v.group, sizeof(v.group), s_group);
        if (!s_group[0]) {
            return v;   // None
        }
    }
    if (on_ts <= 0) {
        v.kind = RestoreKind::Unknown;
        return v;
    }
    // Кінець блоку графіка: від початку відключення або (поза графіком) від появи світла
    int64_t end = 0;
    SchedVerdict off = off_ts > 0 ? schedule_classify(off_ts) : SchedVerdict{};
    if (off.kind == SchedKind::Planned || off.kind == SchedKind::Possible) {
        end = off.until_ts;
    } else {
        Lock l;
        uint8_t now = slot_at(on_ts);
        if (now == kNone) {
            v.kind = RestoreKind::Unknown;
            return v;
        }
        if (is_off(now)) {
            end = block_end(on_ts);
        } else if (off.kind == SchedKind::Unknown) {
            v.kind = RestoreKind::Unknown;
            return v;
        } else {
            return v;   // None: і відключення, і поява світла — поза графіком
        }
    }
    if (end <= 0) {
        v.kind = RestoreKind::Unknown;   // кінець за межами відомого графіка
        return v;
    }
    v.sched_end = end;
    int64_t d = on_ts - end;
    if (d > cfg::kSchedToleranceSec) {
        v.kind = RestoreKind::Late;
        v.diff_s = d;
    } else if (-d > cfg::kSchedToleranceSec) {
        v.kind = RestoreKind::Early;
        v.diff_s = -d;
    } else {
        v.kind = RestoreKind::OnTime;
    }
    return v;
}

// Під s_mtx: проміжки без світла з графіка c
static bool day_text(const Cache &c, int day_offset, char *buf, size_t size, int *off_min)
{
    buf[0] = '\0';
    if (off_min) {
        *off_min = 0;
    }
    const Day *day = find_day(c, local_midnight(time(nullptr), day_offset));
    if (!day) {
        return false;
    }
    size_t n = 0;
    for (int i = 0; i < kHalves;) {
        if (!is_off(day->half[i])) {
            i++;
            continue;
        }
        int j = i;
        while (j < kHalves && day->half[j] == day->half[i]) {   // «можливо» — окремим проміжком
            j++;
        }
        if (off_min) {
            *off_min += (j - i) * 30;
        }
        int written = snprintf(buf + n, size - n, "%s%02d:%02d–%02d:%02d%s", n ? ", " : "", i / 2, (i % 2) * 30,
                               j / 2, (j % 2) * 30, day->half[i] == kMaybe ? " (можливо)" : "");
        if (written < 0 || static_cast<size_t>(written) >= size - n) {
            buf[n] = '\0';   // не вмістилося — без обрізаного хвоста
            break;
        }
        n += static_cast<size_t>(written);
        i = j;
    }
    if (n == 0) {
        snprintf(buf, size, "відключень немає");
    }
    return true;
}

bool schedule_day_text(int day_offset, char *buf, size_t size, int *off_min)
{
    buf[0] = '\0';
    if (!time_is_synced()) {
        return false;
    }
    Lock l;
    return day_text(s_cache, day_offset, buf, size, off_min);
}

bool schedule_old_day_text(int day_offset, char *buf, size_t size)
{
    buf[0] = '\0';
    if (!time_is_synced()) {
        return false;
    }
    Lock l;
    return !strcmp(s_old.group, s_group) && !strcmp(s_old.region, s_region) && day_text(s_old, day_offset, buf, size, nullptr);
}

bool schedule_in_off_block(int64_t ts, int64_t *until)
{
    *until = 0;
    Lock l;
    if (!s_group[0] || ts <= 0 || !is_off(slot_at(ts))) {
        return false;
    }
    int64_t t = slot_start(ts);
    for (int i = 0; i < kHalves * kDays; i++, t += kHalfSec) {
        const uint8_t s = slot_at(t);
        if (!is_off(s)) {
            *until = s == kOn ? t : 0;
            break;
        }
    }
    return true;
}

bool schedule_next_off(int64_t ts, int64_t *start, int64_t *end, bool *possible)
{
    Lock l;
    if (!s_group[0] || ts <= 0) {
        return false;
    }
    int64_t t = slot_start(ts);
    int i = 0;
    // Пропускаємо поточний блок відключення (світло могли дати раніше за графік)
    for (; i < kHalves * kDays && is_off(slot_at(t)); i++, t += kHalfSec) {
    }
    for (; i < kHalves * kDays; i++, t += kHalfSec) {
        uint8_t s = slot_at(t);
        if (s == kNone) {
            return false;
        }
        if (is_off(s)) {
            *start = t;
            *end = block_end(t);
            if (possible) {
                *possible = s == kMaybe;
            }
            return true;
        }
    }
    return false;
}
