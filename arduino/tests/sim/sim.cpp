#include "sim.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_http_client.h"
#include "esp_netif_sntp.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "nvs.h"

#include "app_state.h"
#include "auth.h"
#include "net_info.h"
#include "ota.h"
#include "ping.h"
#include "power_monitor.h"
#include "schedule.h"
#include "telegram.h"
#include "time_sync.h"

World *W;
void (*g_sntp_cb)(struct timeval *);
static std::vector<std::pair<int64_t, std::function<void()>>> s_acts;
static int64_t s_until_us;
static std::string s_pin;

enum { kExitEnd = 0, kExitRestart = 10, kExitDead = 11 };

// ---------------- Час ----------------
int64_t esp_timer_get_time() { return W->now_us - W->boot_us; }

extern "C" time_t time(time_t *out)
{
    const int64_t us = W->clock_ok ? W->now_us : W->now_us - W->boot_us;
    const time_t t = static_cast<time_t>(us / 1000000);
    if (out) *out = t;
    return t;
}

extern "C" int settimeofday(const struct timeval *, const struct timezone *) noexcept
{
    W->clock_ok = true;
    return 0;
}

// ---------------- Задачі ----------------
struct SimTask {
    ucontext_t ctx;
    void (*fn)(void *);
    int64_t wake_us;
    bool notified;
    bool waits_notify;
};
static std::vector<SimTask *> s_tasks;
static SimTask *s_run;
static ucontext_t s_main;

static bool net_up() { return !W->dead && W->wifi; }

static void world_step(int64_t to_us)   // пересунути час, виконуючи дії сценарію
{
    for (;;) {
        const int64_t t = W->act < s_acts.size() ? s_acts[W->act].first : INT64_MAX;
        const int64_t next = t < to_us ? t : to_us;
        if (next > W->now_us) W->now_us = next;
        if (t > to_us) break;
        const size_t i = W->act++;
        s_acts[i].second();
        if (W->dead) _exit(kExitDead);
    }
    const bool ip = net_up() && W->now_us - W->net_since_us > 3 * 1000000LL && esp_timer_get_time() > 4 * 1000000LL;
    g_have_ip = ip;
    if (ip && W->inet && W->ntp && time_last_sync_mono() < 0 && g_sntp_cb) {
        W->clock_ok = true;
        struct timeval tv = {static_cast<time_t>(W->now_us / 1000000), 0};
        g_sntp_cb(&tv);
    }
    if (W->now_us >= s_until_us) _exit(kExitEnd);
}

static void tramp()
{
    s_run->fn(nullptr);
    abort();
}

int xTaskCreate(void (*fn)(void *), const char *, uint32_t, void *, int, TaskHandle_t *out)
{
    auto *t = new SimTask();
    t->fn = fn;
    t->wake_us = W->now_us;
    getcontext(&t->ctx);
    t->ctx.uc_stack.ss_sp = malloc(1 << 20);
    t->ctx.uc_stack.ss_size = 1 << 20;
    t->ctx.uc_link = nullptr;
    makecontext(&t->ctx, tramp, 0);
    s_tasks.push_back(t);
    if (out) *out = t;
    return pdTRUE;
}

static void sleep_until(int64_t us)
{
    if (!s_run) {   // setup()
        world_step(us);
        return;
    }
    s_run->wake_us = us;
    swapcontext(&s_run->ctx, &s_main);
}

void vTaskDelay(TickType_t ms) { sleep_until(W->now_us + ms * 1000LL); }
TickType_t xTaskGetTickCount() { return static_cast<TickType_t>(esp_timer_get_time() / 1000); }

void vTaskDelayUntil(TickType_t *wake, TickType_t ms)
{
    *wake += ms;
    const int64_t us = W->boot_us + *wake * 1000LL;
    sleep_until(us > W->now_us ? us : W->now_us);
}

uint32_t ulTaskNotifyTake(int, TickType_t ms)
{
    if (!s_run->notified) {
        s_run->waits_notify = true;
        sleep_until(W->now_us + ms * 1000LL);
        s_run->waits_notify = false;
    }
    const bool n = s_run->notified;
    s_run->notified = false;
    return n;
}

void xTaskNotifyGive(TaskHandle_t t)
{
    t->notified = true;
    if (t->waits_notify) t->wake_us = W->now_us;
}

static void schedule_tasks()
{
    for (;;) {
        SimTask *best = s_tasks[0];
        for (SimTask *t : s_tasks) {
            if (t->wake_us < best->wake_us) best = t;
        }
        world_step(best->wake_us > W->now_us ? best->wake_us : W->now_us);
        s_run = best;
        swapcontext(&s_main, &best->ctx);
        s_run = nullptr;
    }
}

// ---------------- Плата ----------------
esp_err_t adc_oneshot_read(adc_oneshot_unit_handle_t, adc_channel_t, int *raw)
{
    *raw = W->power ? 3800 : 100;
    return ESP_OK;
}
esp_reset_reason_t esp_reset_reason() { return static_cast<esp_reset_reason_t>(W->reset_reason); }
void esp_restart() { _exit(kExitRestart); }

void hlb_log_init() {}
void hlb_log(char level, const char *tag, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void hlb_log(char level, const char *tag, const char *fmt, ...)
{
    char b[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (level == 'E') {
        W->errors++;
        snprintf(W->last_error, sizeof(W->last_error), "%s: %.150s", tag, b);
    }
    if (getenv("SIM_LOG")) {
        const time_t t = W->now_us / 1000000;
        struct tm tm;
        localtime_r(&t, &tm);
        printf("%02d %02d:%02d:%02d %c %s: %s\n", tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, level, tag, b);
        fflush(stdout);
    }
}

void sim_nvs_put(const char *key, const void *v, size_t len) { sim_nvs_set(key, v, len); }

static SimNvs *nvs_find(const char *key)
{
    for (size_t i = 0; i < W->nvs_n; i++) {
        if (!strcmp(W->nvs[i].key, key)) return &W->nvs[i];
    }
    return nullptr;
}
esp_err_t sim_nvs_get(const char *key, void *out, size_t *len)
{
    const SimNvs *e = nvs_find(key);
    if (!e || !e->len) return ESP_ERR_NVS_NOT_FOUND;
    if (!out) {
        *len = e->len;
        return ESP_OK;
    }
    if (e->len > *len) return ESP_ERR_INVALID_SIZE;
    memcpy(out, e->data, e->len);
    *len = e->len;
    return ESP_OK;
}
esp_err_t sim_nvs_set(const char *key, const void *in, size_t len)
{
    if (strlen(key) > 15 || len > sizeof(W->nvs[0].data)) abort();
    if (W->nvs_fail && !strcmp(key, "power_log")) {
        W->nvs_fail--;
        return ESP_FAIL;
    }
    SimNvs *e = nvs_find(key);
    if (!e) {
        if (W->nvs_n == 64) abort();
        e = &W->nvs[W->nvs_n++];
        snprintf(e->key, sizeof(e->key), "%s", key);
    }
    memcpy(e->data, in, len);
    e->len = static_cast<uint32_t>(len);
    return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t, const char *key)
{
    if (SimNvs *e = nvs_find(key)) e->len = 0;
    return ESP_OK;
}

int net_get_rssi() { return -73; }
void net_request_ap(bool) {}
bool net_ap_active() { return false; }
bool net_clear_credentials() { return true; }
int gpio_get_level(gpio_num_t) { return W->btn ? 0 : 1; }
esp_err_t gpio_set_level(gpio_num_t, uint32_t v)
{
    if (v != W->led) W->led_flips++;
    W->led = v;
    return ESP_OK;
}
void ota_versions(char *a, char *b, size_t n) { snprintf(a, n, "2.0.1"); snprintf(b, n, "2.1.0"); }
void ota_poll() {}
void ota_flash_usage(uint32_t *u, uint32_t *t) { *u = 1457000; *t = 1966080; }

// ---------------- Мережа ----------------
struct SimHttp {
    esp_http_client_config_t cfg;
    std::string url, body, resp;
    size_t pos;
    int status;
};

static void record(const char *method, const std::string &body)
{
    if (W->out_n == 400) abort();
    SimOut &o = W->out[W->out_n++];
    o.t = W->now_us / 1000000;
    snprintf(o.method, sizeof(o.method), "%s", method);
    snprintf(o.body, sizeof(o.body), "%s", body.c_str());
    cJSON *r = cJSON_Parse(body.c_str());
    if (!r) abort();   // бот надіслав зіпсований JSON
    const cJSON *t = cJSON_GetObjectItem(r, "text");
    const cJSON *c = cJSON_GetObjectItem(r, "chat_id");
    snprintf(o.text, sizeof(o.text), "%s", cJSON_IsString(t) ? t->valuestring : "");
    snprintf(o.chat, sizeof(o.chat), "%s", cJSON_IsString(c) ? c->valuestring : "");
    cJSON_Delete(r);
    if (strlen(o.text) > W->max_text) W->max_text = strlen(o.text);
    if (body.size() > W->max_body) W->max_body = body.size();
}

static std::string schedule_json()
{
    std::string s = "{\"fact\":{\"data\":{";
    bool first = true;
    for (int d = 0; d < 3; d++) {
        if (!W->sched[d][0]) continue;
        s += (first ? "\"" : ",\"") + std::to_string(sched_midnight(W->day0, d)) + "\":{\"GPV6.1\":{";
        first = false;
        for (int h = 0; h < 24; h++) {
            const char a = W->sched[d][h * 2];
            const char b = W->sched[d][h * 2 + 1];
            const char *v = a == '+' ? (b == '+' ? "yes" : b == '-' ? "second" : "msecond")
                          : a == '-' ? (b == '-' ? "no" : "first") : (b == '?' ? "maybe" : "mfirst");
            s += std::string(h ? "," : "") + "\"" + std::to_string(h + 1) + "\":\"" + v + "\"";
        }
        s += "}}";
    }
    s += "},\"update\":\"29.12.2026 00:01\"},\"attention\":{\"text\":\"";
    s += W->emergency ? "Застосовано екстрені відключення" : "";
    return s + "\"}}";
}

static void respond(SimHttp *c)
{
    c->status = 200;
    c->pos = 0;
    c->resp = "{\"ok\":true,\"result\":true}";
    const std::string &u = c->url;
    if (u.find("outage-data-ua") != std::string::npos) {
        c->resp = schedule_json();
        return;
    }
    if (u.find("workers.dev") != std::string::npos) {
        c->resp = "ok";
        return;
    }
    if (u.find("api.telegram.org") == std::string::npos) {
        c->status = 503;   // канал ДТЕК недоступний
        return;
    }
    const std::string m = u.substr(u.find('/', u.find("/bot") + 4) + 1);
    if (!m.compare(0, 11, "getUpdates?")) {
        const long long off = atoll(strstr(m.c_str(), "offset=") + 7);
        const int limit = atoi(strstr(m.c_str(), "limit=") + 6);
        std::string s = "{\"ok\":true,\"result\":[";
        int n = 0;
        for (size_t i = off < 0 && W->upd_n ? W->upd_n - 1 : 0; i < W->upd_n && n < limit; i++) {
            if (off >= 0 && W->upd[i].id < off) continue;
            s += (n++ ? "," : "") + std::string(W->upd[i].json);
        }
        c->resp = s + "]}";
    } else if (!m.compare(0, 5, "getMe")) {
        c->resp = std::string("{\"ok\":true,\"result\":{\"id\":123456,\"username\":\"HlbBot\",\"can_read_all_group_messages\":") +
                  (W->read_all ? "true" : "false") + "}}";
    } else if (!m.compare(0, 14, "getChatMember?")) {
        if (m != std::string("getChatMember?chat_id=") + kGroup + "&user_id=123456") abort();
        if (!W->group_status[0]) {
            c->status = 400;
            c->resp = "{\"ok\":false,\"error_code\":400,\"description\":\"Bad Request: chat not found\"}";
        } else {
            c->resp = std::string("{\"ok\":true,\"result\":{\"user\":{\"id\":123456},\"status\":\"") + W->group_status + "\"}}";
        }
    } else {
        record(m.c_str(), c->body);
    }
}

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg)
{
    auto *c = new SimHttp();
    c->cfg = *cfg;
    c->url = cfg->url;
    return c;
}
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c) { delete c; return ESP_OK; }
esp_err_t esp_http_client_set_url(esp_http_client_handle_t c, const char *u) { c->url = u; return ESP_OK; }
esp_err_t esp_http_client_set_post_field(esp_http_client_handle_t c, const char *b, int n)
{
    c->body = b ? std::string(b, static_cast<size_t>(n)) : "";
    return ESP_OK;
}
esp_err_t esp_http_client_open(esp_http_client_handle_t c, int)
{
    const bool ok = net_up() && W->inet;
    W->now_us += ok ? 200000 : 5000000;
    if (!ok) return ESP_FAIL;
    respond(c);
    return ESP_OK;
}
esp_err_t esp_http_client_perform(esp_http_client_handle_t c)
{
    if (esp_http_client_open(c, 0) != ESP_OK) return ESP_FAIL;
    if (c->cfg.event_handler) {
        char date[64];
        const time_t t = W->now_us / 1000000;
        struct tm tm;
        gmtime_r(&t, &tm);
        strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", &tm);
        esp_http_client_event_t e = {HTTP_EVENT_ON_HEADER, "Date", date, nullptr, 0};
        c->cfg.event_handler(&e);
        e = {HTTP_EVENT_ON_DATA, nullptr, nullptr, c->resp.data(), static_cast<int>(c->resp.size())};
        c->cfg.event_handler(&e);
    }
    return ESP_OK;
}
int esp_http_client_read(esp_http_client_handle_t c, char *buf, int n)
{
    size_t k = c->resp.size() - c->pos;
    k = k > static_cast<size_t>(n) ? static_cast<size_t>(n) : k;
    memcpy(buf, c->resp.data() + c->pos, k);
    c->pos += k;
    return static_cast<int>(k);
}
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t) { return true; }
int esp_http_client_get_status_code(esp_http_client_handle_t c) { return c->status; }

// ---------------- Сценарій ----------------
void sim_reset(int64_t start_ts, const char *pin)
{
    if (!W) {
        W = static_cast<World *>(mmap(nullptr, sizeof(World), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    }
    memset(static_cast<void *>(W), 0, sizeof(*W));
    s_acts.clear();
    s_pin = pin ? pin : "";
    W->now_us = start_ts * 1000000;
    W->day0 = sched_midnight(start_ts, 0);
    W->power = W->wifi = W->inet = W->ntp = true;
    W->dead = true;
    W->reset_reason = ESP_RST_POWERON;
    snprintf(W->group_status, sizeof(W->group_status), "administrator");
    W->upd_id = 500;
    sim_nvs_put("token", "123456:TESTTOKEN", 17);
    sim_nvs_put("chat_id", kOwner, strlen(kOwner) + 1);
    sim_nvs_put("group_id", kGroup, strlen(kGroup) + 1);
    sim_nvs_put("sched_grp", "6.1", 4);
    sim_nvs_put("ping_url", "https://test.workers.dev", 25);
    sim_nvs_put("ping_key", "TESTKEY123", 11);
}

void sim_at(int64_t ts, std::function<void()> fn) { s_acts.emplace_back(ts * 1000000, std::move(fn)); }

void sim_boot()
{
    W->dead = false;
    W->reset_reason = ESP_RST_POWERON;
    W->clock_ok = false;
}
void sim_die() { W->dead = true; }
void sim_crash() { _exit(kExitRestart); }

static void board()
{
    W->boot_us = W->now_us;
    W->boots++;
    vTaskDelay(1500);
    state_init();
    storage_init();
    auth_init();
    TelegramSettings tg;
    storage_load_telegram(&tg);
    state_set_telegram(tg);
    time_sync_init_tz();
    if (!s_pin.empty() && !auth_has_pin()) auth_set_pin(s_pin.c_str());
    power_monitor_init();
    telegram_init();
    schedule_init();
    ping_init();
    time_sync_start();
    power_monitor_start();
    telegram_start();
    schedule_start();
    schedule_tasks();
}

void sim_run(int64_t until_ts)
{
    s_until_us = until_ts * 1000000;
    sim_boot();
    for (;;) {
        while (W->dead) {   // плата не працює — світ живе далі
            if (W->act >= s_acts.size()) return;
            const size_t i = W->act++;
            W->now_us = s_acts[i].first;
            s_acts[i].second();
        }
        fflush(stdout);
        const pid_t pid = fork();
        if (pid == 0) {
            alarm(60);
            board();
        }
        int st = 0;
        waitpid(pid, &st, 0);
        if (!WIFEXITED(st)) {
            printf("ПОМИЛКА: плата впала, сигнал %d\n", WTERMSIG(st));
            W->errors++;
            return;
        }
        if (WEXITSTATUS(st) == kExitEnd) return;
        if (WEXITSTATUS(st) == kExitRestart) W->reset_reason = ESP_RST_SW;
    }
}

static void push_update(const std::string &body)
{
    if (W->upd_n == 300) abort();
    SimUpd &u = W->upd[W->upd_n++];
    u.id = W->upd_id++;
    u.t = W->now_us / 1000000;
    if (snprintf(u.json, sizeof(u.json), "{\"update_id\":%lld,%s}", static_cast<long long>(u.id), body.c_str()) >=
        static_cast<int>(sizeof(u.json))) abort();
    if (strlen(u.json) > W->max_upd) W->max_upd = strlen(u.json);
}

static std::string message(const char *chat, const char *from, const char *text)
{
    char b[400];
    snprintf(b, sizeof(b), "\"message\":{\"message_id\":%lld,\"date\":%lld,\"chat\":{\"id\":%s},\"from\":{\"id\":%s,\"first_name\":\"Оля <3\"},\"text\":\"%s\"}",
             static_cast<long long>(W->upd_id), static_cast<long long>(W->now_us / 1000000), chat, from, text);
    return b;
}

void sim_say(const char *chat, const char *text) { push_update(message(chat, strcmp(chat, kOwner) ? "777" : kOwner, text)); }

// Telegram віддає все, що не ASCII, як \uXXXX: літера кирилиці займає 6 байтів, емодзі — 12
static std::string ascii_json(const char *s)
{
    std::string r;
    char b[16];
    for (const auto *p = reinterpret_cast<const unsigned char *>(s); *p;) {
        if (*p < 0x80) {
            r += static_cast<char>(*p++);
            continue;
        }
        const int n = *p >= 0xF0 ? 4 : *p >= 0xE0 ? 3 : 2;
        unsigned c = *p & (0xFF >> (n + 1));
        for (int i = 1; i < n; i++) c = c << 6 | (p[i] & 0x3F);
        p += n;
        if (c >= 0x10000) {
            snprintf(b, sizeof(b), "\\u%04x\\u%04x", 0xD800 + ((c - 0x10000) >> 10), 0xDC00 + ((c - 0x10000) & 0x3FF));
        } else {
            snprintf(b, sizeof(b), "\\u%04x", c);
        }
        r += b;
    }
    return r;
}

// Разом із натисканням Telegram надсилає все повідомлення з кнопками: текст, форматування, клавіатуру
void sim_press(const char *chat, const char *data)
{
    std::string body = "\"text\":\"x\"";
    for (size_t i = W->out_n; i-- > 0;) {
        const SimOut &o = W->out[i];
        if (strcmp(o.chat, chat) || !strstr(o.body, (std::string("\"callback_data\":\"") + data + "\"").c_str())) continue;
        cJSON *r = cJSON_Parse(o.body);
        char *t = cJSON_PrintUnformatted(cJSON_GetObjectItem(r, "text"));
        char *k = cJSON_PrintUnformatted(cJSON_GetObjectItem(r, "reply_markup"));
        body = "\"text\":" + ascii_json(t) + ",\"entities\":[";
        for (const char *p = o.text; (p = strstr(p, "<b>")) != nullptr; p += 3) {
            body += std::string(body.back() == '[' ? "" : ",") + "{\"offset\":100,\"length\":10,\"type\":\"bold\"}";
        }
        body += "],\"reply_markup\":" + ascii_json(k);
        free(t);
        free(k);
        cJSON_Delete(r);
        break;
    }
    const char *who = strcmp(chat, kOwner) ? "777" : kOwner;
    char head[900];
    snprintf(head, sizeof(head), "\"callback_query\":{\"id\":\"cb%lld\",\"from\":{\"id\":%s,\"is_bot\":false,\"first_name\":\"\\u041e\\u043b\\u0435\\u043a\\u0441\\u0430\\u043d\\u0434\\u0440\\u0430\",\"last_name\":\"\\u041a\\u043e\\u0432\\u0430\\u043b\\u0435\\u043d\\u043a\\u043e\","
             "\"username\":\"some_user_name\",\"language_code\":\"uk\"},\"message\":{\"message_id\":%lld,\"from\":{\"id\":123456,"
             "\"is_bot\":true,\"first_name\":\"Home Light Bot\",\"username\":\"HlbBot\"},\"chat\":{\"id\":%s,\"first_name\":\"\\u041e\\u043b\\u0435\\u043a\\u0441\\u0430\\u043d\\u0434\\u0440\\u0430\",\"last_name\":\"\\u041a\\u043e\\u0432\\u0430\\u043b\\u0435\\u043d\\u043a\\u043e\","
             "\"username\":\"some_user_name\",\"type\":\"private\"},\"date\":%lld,", static_cast<long long>(W->upd_id), who,
             static_cast<long long>(W->upd_id), chat, static_cast<long long>(W->now_us / 1000000));
    push_update(head + body + "},\"chat_instance\":\"-1234567890123456789\",\"data\":\"" + data + "\"}");
}
