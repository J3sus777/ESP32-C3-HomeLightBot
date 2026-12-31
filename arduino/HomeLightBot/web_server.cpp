#include "web_server.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "lwip/sockets.h"
#include "hlb_log.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "app_state.h"
#include "auth.h"
#include "config.h"
#include "dtek_channel.h"
#include "net_info.h"
#include "ota.h"
#include "ping.h"
#include "power_monitor.h"
#include "schedule.h"
#include "storage.h"
#include "telegram.h"
#include "time_sync.h"
#include "web_pages.h"

static const char *TAG = "web";

// Сторінки з web_pages.h (генерує web_src/gen_pages.py)
static const char *const app_html_start = kAppHtml;
static const char *const app_html_end = kAppHtml + sizeof(kAppHtml) - 1;
static const char *const login_html_start = kLoginHtml;
static const char *const login_html_end = kLoginHtml + sizeof(kLoginHtml) - 1;

static httpd_handle_t s_server = nullptr;
static esp_timer_handle_t s_restart_timer = nullptr;

// ---------------------------------------------------------------------------
// Допоміжні
// ---------------------------------------------------------------------------
static esp_err_t send_page(httpd_req_t *req, const char *start, const char *end)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    // EMBED_TXTFILES додає завершальний '\0' — його не надсилаємо
    size_t total = static_cast<size_t>(end - start);
    if (total > 0 && start[total - 1] == '\0') {
        total--;
    }
    for (size_t off = 0; off < total; off += cfg::kHttpChunk) {
        size_t n = total - off < cfg::kHttpChunk ? total - off : cfg::kHttpChunk;
        if (httpd_resp_send_chunk(req, start + off, static_cast<ssize_t>(n)) != ESP_OK) {
            httpd_resp_send_chunk(req, nullptr, 0);
            return ESP_FAIL;
        }
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t json_ok(httpd_req_t *req) { return send_json(req, "200 OK", "{\"ok\":true}"); }

static esp_err_t json_err(httpd_req_t *req, const char *status, const char *msg)
{
    char esc[320];
    char buf[360];   // кирилиця — 2 байти на літеру: у 160 довгі пояснення обрізалися й ламали JSON
    ESP_LOGW(TAG, "%s → %s: %s", req->uri, status, msg);
    net_json_escape(esc, sizeof(esc), msg);
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"error\":\"%s\"}", esc);
    return send_json(req, status, buf);
}

static bool get_session(httpd_req_t *req, char *sid, size_t size)
{
    size_t len = size;
    return httpd_req_get_cookie_val(req, cfg::kSessionCookie, sid, &len) == ESP_OK;
}

static bool is_authed(httpd_req_t *req)
{
    char sid[kSessionHexLen + 2];
    return get_session(req, sid, sizeof(sid)) && auth_session_valid(sid);
}

static void set_session_cookie(httpd_req_t *req, char *cookie_buf, size_t size)
{
    char sid[kSessionHexLen + 1];
    auth_session_create(sid);
    snprintf(cookie_buf, size, "%s=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=%u", cfg::kSessionCookie, sid,
             (unsigned)cfg::kSessionTtlSec);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie_buf);
}

// Захист від CSRF: POST має містити заголовок X-LW (чужий сайт його не додасть без CORS).
static bool check_origin(httpd_req_t *req)
{
    if (req->method != HTTP_POST || httpd_req_get_hdr_value_len(req, "X-LW") > 0) {
        return true;
    }
    json_err(req, "403 Forbidden", "Запит відхилено");
    return false;
}

// Доступ до /api/*: false — відповідь уже надіслано. Без пароля інтерфейс відкритий.
static bool require_auth(httpd_req_t *req)
{
    if (req->method == HTTP_POST) {
        ESP_LOGI(TAG, "POST %s", req->uri);
    }
    if (!check_origin(req)) {
        ESP_LOGW(TAG, "POST %s відхилено: немає заголовка X-LW", req->uri);
        return false;
    }
    if (!auth_has_password()) {
        return true;
    }
    if (!is_authed(req)) {
        json_err(req, "401 Unauthorized", "auth");
        return false;
    }
    return true;
}

// IP клієнта (IPv4; для IPv6 з вбудованою IPv4 — її частина)
static void client_ip(httpd_req_t *req, char *out, size_t size)
{
    out[0] = '\0';
    int fd = httpd_req_to_sockfd(req);
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    if (fd < 0 || getpeername(fd, reinterpret_cast<struct sockaddr *>(&ss), &len) != 0) {
        return;
    }
    if (ss.ss_family == AF_INET) {
        inet_ntop(AF_INET, &reinterpret_cast<struct sockaddr_in *>(&ss)->sin_addr, out, size);
    }
#if LWIP_IPV6
    else if (ss.ss_family == AF_INET6) {
        const struct sockaddr_in6 *a6 = reinterpret_cast<struct sockaddr_in6 *>(&ss);
        const uint8_t *b = reinterpret_cast<const uint8_t *>(&a6->sin6_addr);
        snprintf(out, size, "%u.%u.%u.%u", b[12], b[13], b[14], b[15]);
    }
#endif
}

// Сповіщення про блокування входу (не частіше kLoginAlertRepeatSec)
static void login_fail_alert(httpd_req_t *req, bool just_locked)
{
    static int64_t last_us = -1;
    int64_t now = esp_timer_get_time();
    if (!just_locked || (last_us >= 0 && now - last_us < static_cast<int64_t>(cfg::kLoginAlertRepeatSec) * 1000000)) {
        return;
    }
    last_us = now;
    TgEvent ev = {};
    ev.type = TgEventType::LoginFail;
    ev.lost_boot_mono_us = -1;
    ev.off_mono_us = -1;
    ev.ts = time(nullptr);
    ev.mono_us = now;
    client_ip(req, ev.ip, sizeof(ev.ip));
    ESP_LOGW(TAG, "Блокування входу: %d невірні паролі з %s", cfg::kMaxLoginFails, ev.ip[0] ? ev.ip : "?");
    telegram_post(ev);
}

static void url_decode(char *s)
{
    char *o = s;
    for (char *p = s; *p; p++) {
        if (*p == '+') {
            *o++ = ' ';
        } else if (*p == '%' && isxdigit(static_cast<unsigned char>(p[1])) &&
                   isxdigit(static_cast<unsigned char>(p[2]))) {
            char hex[3] = {p[1], p[2], 0};
            *o++ = static_cast<char>(strtol(hex, nullptr, 16));
            p += 2;
        } else {
            *o++ = *p;
        }
    }
    *o = '\0';
}

// Читає тіло application/x-www-form-urlencoded у buf. false — помилку вже надіслано.
static bool read_body(httpd_req_t *req, char *buf, size_t size)
{
    if (req->content_len >= size) {
        json_err(req, "413 Content Too Large", "Завеликий запит");
        return false;
    }
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            return false;
        }
        got += static_cast<size_t>(r);
    }
    buf[got] = '\0';
    return true;
}

static bool form_get(const char *body, const char *key, char *val, size_t size)
{
    if (httpd_query_key_value(body, key, val, size) != ESP_OK) {
        val[0] = '\0';
        return false;
    }
    url_decode(val);
    return true;
}

// Копіювання вже перевіреного за довжиною рядка
static void copy_str(char *dst, size_t size, const char *src)
{
    size_t n = strnlen(src, size - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool valid_chat_id(const char *s, bool allow_empty)
{
    if (!*s) {
        return allow_empty;
    }
    size_t i = (s[0] == '-') ? 1 : 0;
    if (!s[i]) {
        return false;
    }
    for (; s[i]; i++) {
        if (!isdigit(static_cast<unsigned char>(s[i]))) {
            return false;
        }
    }
    return strlen(s) <= cfg::kChatIdMaxLen;
}

static bool valid_token(const char *s)
{
    size_t len = strlen(s);
    if (len < 20 || len > cfg::kTokenMaxLen || !strchr(s, ':')) {
        return false;
    }
    for (; *s; s++) {
        char c = *s;
        if (!(isalnum(static_cast<unsigned char>(c)) || c == ':' || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Сторінки
// ---------------------------------------------------------------------------
static esp_err_t h_root(httpd_req_t *req)
{
    if (auth_has_password() && !is_authed(req)) {
        return send_page(req, login_html_start, login_html_end);
    }
    return send_page(req, app_html_start, app_html_end);
}

static esp_err_t h_redirect(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, nullptr, 0);
}

// ---------------------------------------------------------------------------
// Пароль і сесії
// ---------------------------------------------------------------------------
static esp_err_t h_setup(httpd_req_t *req)
{
    if (!check_origin(req)) {
        return ESP_OK;
    }
    if (auth_has_password()) {
        return json_err(req, "403 Forbidden", "Пароль уже задано");
    }
    char body[cfg::kHttpMaxBody];
    char pw[cfg::kPwMaxLen * 3 + 1];
    char pw2[cfg::kPwMaxLen * 3 + 1];
    if (!read_body(req, body, sizeof(body))) {
        return ESP_OK;
    }
    form_get(body, "new", pw, sizeof(pw));
    form_get(body, "repeat", pw2, sizeof(pw2));
    if (strcmp(pw, pw2) != 0) {
        return json_err(req, "400 Bad Request", "Паролі не збігаються");
    }
    if (strlen(pw) < cfg::kPwMinLen || strlen(pw) > cfg::kPwMaxLen) {
        return json_err(req, "400 Bad Request", "Пароль має містити від 8 до 64 символів");
    }
    if (auth_set_password(pw) != ESP_OK) {
        return json_err(req, "500 Internal Server Error", "Не вдалося зберегти пароль");
    }
    memset(pw, 0, sizeof(pw));
    memset(pw2, 0, sizeof(pw2));
    char cookie[96];
    set_session_cookie(req, cookie, sizeof(cookie));
    return json_ok(req);
}

static esp_err_t h_login(httpd_req_t *req)
{
    if (!check_origin(req)) {
        return ESP_OK;
    }
    if (!auth_has_password()) {
        return json_err(req, "401 Unauthorized", "setup");
    }
    char body[cfg::kHttpMaxBody];
    char pw[cfg::kPwMaxLen * 3 + 1];
    if (!read_body(req, body, sizeof(body))) {
        return ESP_OK;
    }
    form_get(body, "password", pw, sizeof(pw));
    uint32_t left = 0;
    bool just_locked = false;
    AuthResult r = auth_check_password(pw, &left, &just_locked);
    memset(pw, 0, sizeof(pw));
    login_fail_alert(req, just_locked);
    if (r == AuthResult::Locked) {
        char msg[160];
        snprintf(msg, sizeof(msg), "Забагато неправильних паролів. Спробуйте за %u хв", (unsigned)((left + 59) / 60));
        return json_err(req, "429 Too Many Requests", msg);
    }
    if (r != AuthResult::Ok) {
        return json_err(req, "403 Forbidden", "Невірний пароль");
    }
    char cookie[96];
    set_session_cookie(req, cookie, sizeof(cookie));
    return json_ok(req);
}

static esp_err_t h_logout(httpd_req_t *req)
{
    if (!check_origin(req)) {
        return ESP_OK;
    }
    char sid[kSessionHexLen + 2];
    if (get_session(req, sid, sizeof(sid))) {
        auth_session_remove(sid);
    }
    char cookie[80];
    snprintf(cookie, sizeof(cookie), "%s=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0", cfg::kSessionCookie);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    return json_ok(req);
}

static esp_err_t h_password(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char body[cfg::kHttpMaxBody];
    char cur[cfg::kPwMaxLen * 3 + 1];
    char pw[cfg::kPwMaxLen * 3 + 1];
    char pw2[cfg::kPwMaxLen * 3 + 1];
    if (!read_body(req, body, sizeof(body))) {
        return ESP_OK;
    }
    form_get(body, "current", cur, sizeof(cur));
    form_get(body, "new", pw, sizeof(pw));
    form_get(body, "repeat", pw2, sizeof(pw2));
    uint32_t left = 0;
    bool just_locked = false;
    AuthResult r = auth_check_password(cur, &left, &just_locked);
    memset(cur, 0, sizeof(cur));
    login_fail_alert(req, just_locked);
    if (r == AuthResult::Locked) {
        return json_err(req, "429 Too Many Requests", "Забагато спроб. Зачекайте 5 хв");
    }
    if (r != AuthResult::Ok) {
        return json_err(req, "403 Forbidden", "Поточний пароль невірний");
    }
    if (strcmp(pw, pw2) != 0) {
        return json_err(req, "400 Bad Request", "Паролі не збігаються");
    }
    if (strlen(pw) < cfg::kPwMinLen || strlen(pw) > cfg::kPwMaxLen) {
        return json_err(req, "400 Bad Request", "Пароль має містити від 8 до 64 символів");
    }
    if (auth_set_password(pw) != ESP_OK) {
        return json_err(req, "500 Internal Server Error", "Не вдалося зберегти пароль");
    }
    memset(pw, 0, sizeof(pw));
    memset(pw2, 0, sizeof(pw2));
    // Усі інші сесії стають недійсними, поточному клієнту — нова
    auth_sessions_clear();
    char cookie[96];
    set_session_cookie(req, cookie, sizeof(cookie));
    return json_ok(req);
}

// ---------------------------------------------------------------------------
// Стан
// ---------------------------------------------------------------------------
static esp_err_t h_status(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    PowerState st;
    state_get_power(&st);
    char since[128];
    char now_s[24];
    char last_out[48];
    char cur_out[96];
    char uptime[48];
    char ip[16];
    char ssid[cfg::kSsidMaxLen + 1];
    char ssid_esc[cfg::kSsidMaxLen * 6 + 1];
    char ntp[96];
    power_fmt_since(st, since, sizeof(since));
    fmt_datetime(time_is_synced() ? static_cast<int64_t>(time(nullptr)) : 0, now_s, sizeof(now_s));
    if (st.stats.last_out_s) {
        fmt_duration(st.stats.last_out_s, last_out, sizeof(last_out));
    } else {
        snprintf(last_out, sizeof(last_out), "—");
    }
    power_fmt_state_duration(st, cur_out, sizeof(cur_out));
    fmt_duration(esp_timer_get_time() / 1000000, uptime, sizeof(uptime));
    net_get_ip(ip, sizeof(ip));
    char mac[18];
    net_get_mac(mac, sizeof(mac));
    net_get_ssid(ssid, sizeof(ssid));
    net_json_escape(ssid_esc, sizeof(ssid_esc), ssid);
    time_ntp_server(ntp, sizeof(ntp));
    char dst_next[16];
    bool dst_to_summer = false;
    if (!time_next_dst_date(dst_next, sizeof(dst_next), &dst_to_summer)) {
        dst_next[0] = '\0';
    }
    char ping[384];
    char ping_esc[420];
    ping_status_text(ping, sizeof(ping));
    net_json_escape(ping_esc, sizeof(ping_esc), ping);

    uint32_t fl_used = 0;
    uint32_t fl_total = 0;
    ota_flash_usage(&fl_used, &fl_total);

    static char json[2048];   // лише HTTP-задача: на її стеку (6 КБ) стільки тримати ризиковано
    snprintf(json, sizeof(json),
             "{\"power\":%s,\"since\":\"%s\",\"outages\":%u,\"last_out\":\"%s\",\"cur_out\":\"%s\","
             "\"time\":\"%s\",\"wifi\":%s,\"ip\":\"%s\",\"mac\":\"%s\",\"rssi\":%d,\"ssid\":\"%s\",\"ap\":%s,\"ap_left\":%u,"
             "\"heap\":%u,\"heap_min\":%u,\"heap_blk\":%u,\"heap_total\":%u,\"uptime\":\"%s\",\"ntp\":\"%s\",\"dst\":%d,\"dst_next\":\"%s\",\"dst_to_summer\":%s,\"tg\":%s,\"tg_test\":%d,\"ping_on\":%s,\"ping\":\"%s\",\"pw\":%s,\"fw\":\"%s\",\"fl_used\":%u,\"fl_total\":%u}",
             st.power_on ? "true" : "false", since, (unsigned)st.stats.outage_cnt, last_out, cur_out, now_s,
             g_have_ip ? "true" : "false", ip, mac, net_get_rssi(), ssid_esc, net_ap_active() ? "true" : "false",
             static_cast<unsigned>(net_ap_left_s()),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_total_size(MALLOC_CAP_8BIT), uptime, ntp, time_dst_active(),
             dst_next, dst_to_summer ? "true" : "false",
             state_telegram_configured() ? "true" : "false", static_cast<int>(telegram_test_result()),
             ping_esc[0] && strcmp(ping, "вимкнено") ? "true" : "false", ping_esc,
             auth_has_password() ? "true" : "false",
             cfg::kFwVersion, (unsigned)fl_used, (unsigned)fl_total);
    return send_json(req, "200 OK", json);
}

// ---------------------------------------------------------------------------
// Telegram
// ---------------------------------------------------------------------------
static esp_err_t h_tg_get(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    TelegramSettings tg;
    state_get_telegram(&tg);
    // Токен не віддаємо — лише останні 4 символи; Chat ID і Group ID — лише чи їх задано
    char hint[8] = "";
    size_t tl = strlen(tg.token);
    if (tl >= 4) {
        snprintf(hint, sizeof(hint), "%s", tg.token + tl - 4);
    }
    char json[160];
    snprintf(json, sizeof(json), "{\"token_hint\":\"%s\",\"chat\":%s,\"group\":%s}", hint, tg.chat_id[0] ? "true" : "false",
             tg.group_id[0] ? "true" : "false");
    return send_json(req, "200 OK", json);
}

static esp_err_t h_tg_post(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char body[cfg::kHttpMaxBody];
    if (!read_body(req, body, sizeof(body))) {
        return ESP_OK;
    }
    TelegramSettings cur;
    state_get_telegram(&cur);
    TelegramSettings next = cur;
    char token[cfg::kTokenMaxLen * 3 + 1];
    char chat[cfg::kChatIdMaxLen * 3 + 1];
    char group[cfg::kChatIdMaxLen * 3 + 1];
    form_get(body, "token", token, sizeof(token));
    form_get(body, "chat_id", chat, sizeof(chat));
    form_get(body, "group_id", group, sizeof(group));

    if (token[0]) {   // порожнє поле = не змінювати
        if (!valid_token(token)) {
            return json_err(req, "400 Bad Request", "Невірний формат токена");
        }
        copy_str(next.token, sizeof(next.token), token);
    }
    if (!chat[0]) {
        copy_str(chat, sizeof(chat), cur.chat_id);
    }
    char off[4];
    form_get(body, "group_off", off, sizeof(off));   // кнопка «Прибрати групу»
    if (off[0]) {
        group[0] = '\0';
    } else if (!group[0]) {
        copy_str(group, sizeof(group), cur.group_id);
    }
    if (!valid_chat_id(chat, false)) {
        return json_err(req, "400 Bad Request", "Chat ID має бути числом");
    }
    if (!valid_chat_id(group, true)) {
        return json_err(req, "400 Bad Request", "Group ID має бути числом (зазвичай починається з -100)");
    }
    copy_str(next.chat_id, sizeof(next.chat_id), chat);
    copy_str(next.group_id, sizeof(next.group_id), group);
    memset(token, 0, sizeof(token));

    if (storage_save_telegram(next) != ESP_OK) {
        return json_err(req, "500 Internal Server Error", "Не вдалося зберегти");
    }
    state_set_telegram(next);
    telegram_notify_settings_changed();
    ESP_LOGI(TAG, "Налаштування Telegram оновлено");
    return json_ok(req);
}

static esp_err_t h_tg_test(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    if (!state_telegram_configured()) {
        return json_err(req, "400 Bad Request", "Спочатку збережіть токен і chat ID");
    }
    telegram_request_test();
    return json_ok(req);
}

// ---------------------------------------------------------------------------
// Бот Cloudflare
// ---------------------------------------------------------------------------
static esp_err_t h_ping_get(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    PingInfo pi;
    ping_get_info(&pi);
    char url_esc[cfg::kPingUrlMaxLen * 2 + 1];
    net_json_escape(url_esc, sizeof(url_esc), pi.url);
    char json[cfg::kPingUrlMaxLen * 2 + 160];
    snprintf(json, sizeof(json),
             "{\"url\":\"%s\",\"key_hint\":\"%s\",\"interval_s\":%u,\"interval_min_s\":%u,\"interval_max_s\":%u}",
             url_esc, pi.key_hint, (unsigned)(pi.interval_ms / 1000), (unsigned)(cfg::kPingIntervalMinMs / 1000),
             (unsigned)(cfg::kPingIntervalMaxMs / 1000));
    return send_json(req, "200 OK", json);
}

static esp_err_t h_ping_post(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char body[cfg::kHttpMaxBody];
    if (!read_body(req, body, sizeof(body))) {
        return ESP_OK;
    }
    char url[cfg::kPingUrlMaxLen * 3 + 1];
    char key[cfg::kPingKeyMaxLen * 3 + 1];
    form_get(body, "url", url, sizeof(url));
    form_get(body, "key", key, sizeof(key));
    char ival[16];
    form_get(body, "interval", ival, sizeof(ival));
    uint32_t interval = 0;
    if (ival[0]) {
        char *end = nullptr;
        unsigned long v = strtoul(ival, &end, 10);   // секунди
        if (*end || v > cfg::kPingIntervalMaxMs / 1000 || !ping_interval_valid(static_cast<uint32_t>(v * 1000))) {
            char e[96];
            snprintf(e, sizeof(e), "Періодичність — від %u до %u сек.", (unsigned)(cfg::kPingIntervalMinMs / 1000),
                     (unsigned)(cfg::kPingIntervalMaxMs / 1000));
            return json_err(req, "400 Bad Request", e);
        }
        interval = static_cast<uint32_t>(v * 1000);
    }
    if (url[0]) {
        if (!ping_url_valid(url)) {
            return json_err(req, "400 Bad Request",
                            "Адреса має починатися з https:// і бути без пробілів, ? і # (напр. https://назва.піддомен.workers.dev)");
        }
        PingInfo pi;
        ping_get_info(&pi);
        if (!key[0] && !pi.key_hint[0]) {
            return json_err(req, "400 Bad Request", "Введіть ключ (PING_KEY з налаштувань Worker'а)");
        }
    }
    if (key[0] && !ping_key_valid(key)) {
        memset(key, 0, sizeof(key));
        return json_err(req, "400 Bad Request", "Ключ — лише латинські літери й цифри, від 8 до 64 символів");
    }
    if (interval && ping_set_interval(interval) != ESP_OK) {
        return json_err(req, "500 Internal Server Error", "Не вдалося зберегти періодичність");
    }
    esp_err_t err = ping_set(url, key);
    memset(key, 0, sizeof(key));
    if (err != ESP_OK) {
        return json_err(req, "500 Internal Server Error", "Не вдалося зберегти");
    }
    return json_ok(req);
}

static esp_err_t h_ping_test(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    PingInfo pi;
    ping_get_info(&pi);
    if (!pi.enabled) {
        return json_err(req, "400 Bad Request", "Спочатку збережіть адресу і ключ");
    }
    ping_request_now();
    return json_ok(req);
}

static esp_err_t h_tg_check_post(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    if (!state_telegram_configured()) {
        return json_err(req, "400 Bad Request", "Спочатку збережіть токен і chat ID");
    }
    telegram_request_check();
    return json_ok(req);
}

static esp_err_t h_tg_check_get(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char text[320];
    char esc[400];
    int st = static_cast<int>(telegram_check_result(text, sizeof(text)));
    net_json_escape(esc, sizeof(esc), text);
    char json[460];
    snprintf(json, sizeof(json), "{\"state\":%d,\"text\":\"%s\"}", st, esc);
    return send_json(req, "200 OK", json);
}

// ---------------------------------------------------------------------------
// Сервіс
// ---------------------------------------------------------------------------
static esp_err_t h_clear(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    power_monitor_request_clear();
    return json_ok(req);
}

// Скидання пароля веб-інтерфейсу: потрібен поточний пароль
static esp_err_t h_password_reset(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char body[cfg::kHttpMaxBody];
    char cur[cfg::kPwMaxLen * 3 + 1];
    if (!read_body(req, body, sizeof(body))) {
        return ESP_OK;
    }
    form_get(body, "current", cur, sizeof(cur));
    memset(body, 0, sizeof(body));
    uint32_t left = 0;
    bool just_locked = false;
    AuthResult r = auth_check_password(cur, &left, &just_locked);
    memset(cur, 0, sizeof(cur));
    login_fail_alert(req, just_locked);
    if (r == AuthResult::Locked) {
        return json_err(req, "429 Too Many Requests", "Забагато спроб. Зачекайте 5 хв");
    }
    if (r != AuthResult::Ok) {
        return json_err(req, "403 Forbidden", "Поточний пароль невірний");
    }
    if (auth_clear_password() != ESP_OK) {
        return json_err(req, "500 Internal Server Error", "Не вдалося скинути пароль");
    }
    return json_ok(req);
}

// ---------------------------------------------------------------------------
// Оновлення прошивки (вкладка «Оновлення»)
static esp_err_t h_ota_get(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    OtaInfo oi;
    ota_get_info(&oi);
    char when[24] = "";
    if (oi.sched_ts > 0) {
        fmt_datetime(oi.sched_ts, when, sizeof(when));
    }
    char json[320];
    snprintf(json, sizeof(json),
             "{\"supported\":%s,\"max\":%u,\"running\":\"%s\",\"staged\":\"%s\",\"sched\":%lld,"
             "\"sched_txt\":\"%s\",\"busy\":%s,\"now\":%lld,\"pw\":%s}",
             oi.supported ? "true" : "false", (unsigned)oi.max_size, oi.running, oi.staged, (long long)oi.sched_ts,
             when, oi.busy ? "true" : "false", time_is_synced() ? (long long)time(nullptr) : 0LL,
             auth_has_password() ? "true" : "false");
    return send_json(req, "200 OK", json);
}

// Тіло — сам файл .bin; заголовок X-When: 0 — оновити зараз, інакше Unix-час
static esp_err_t h_ota_upload(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    if (!auth_has_password()) {   // без пароля прошивку міг би залити будь-хто в мережі
        return json_err(req, "403 Forbidden", "Спершу задайте пароль веб-інтерфейсу (вкладка «Безпека»)");
    }
    char hdr[24] = "0";
    httpd_req_get_hdr_value_str(req, "X-When", hdr, sizeof(hdr));
    long long when = strtoll(hdr, nullptr, 10);
    if (when > 0) {
        long long now = time_is_synced() ? (long long)time(nullptr) : 0;
        if (!now) {
            return json_err(req, "400 Bad Request", "Час ще не синхронізовано — заплануйте пізніше");
        }
        if (when < now + 60 || when > now + (long long)cfg::kOtaMaxScheduleSec) {
            return json_err(req, "400 Bad Request", "Час оновлення — від 1 хв до 30 днів від зараз");
        }
    }
    char err[128];
    if (ota_begin(req->content_len, err, sizeof(err)) != ESP_OK) {
        return json_err(req, "400 Bad Request", err);
    }
    static char buf[2048];   // лише HTTP-задача
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf, sizeof(buf));
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            ota_abort();
            ESP_LOGW(TAG, "Завантаження прошивки обірвалося (%u Б)", (unsigned)got);
            return ESP_FAIL;
        }
        if (ota_write(buf, static_cast<size_t>(r), err, sizeof(err)) != ESP_OK) {
            ota_abort();
            return json_err(req, "500 Internal Server Error", err);
        }
        got += static_cast<size_t>(r);
    }
    if (ota_finish(when, err, sizeof(err)) != ESP_OK) {
        return json_err(req, "400 Bad Request", err);
    }
    return json_ok(req);
}

static esp_err_t h_ota_cancel(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    if (ota_cancel_scheduled() != ESP_OK) {
        return json_err(req, "400 Bad Request", "Оновлення не заплановано");
    }
    return json_ok(req);
}

static esp_err_t h_ota_now(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    if (!auth_has_password()) {
        return json_err(req, "403 Forbidden", "Спершу задайте пароль веб-інтерфейсу (вкладка «Безпека»)");
    }
    if (ota_apply_now() != ESP_OK) {
        return json_err(req, "400 Bad Request", "Немає завантаженої прошивки або оновлення вже триває");
    }
    return json_ok(req);
}

// PIN-код команд Telegram (вкладка «Безпека»)
static esp_err_t h_pin_get(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    return send_json(req, "200 OK", auth_has_pin() ? "{\"pin_set\":true}" : "{\"pin_set\":false}");
}

static esp_err_t h_pin_post(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char body[cfg::kHttpMaxBody];
    if (!read_body(req, body, sizeof(body))) {
        return ESP_OK;
    }
    char pin[cfg::kTgPinMaxLen * 3 + 1];
    form_get(body, "pin", pin, sizeof(pin));
    memset(body, 0, sizeof(body));
    if (!auth_pin_valid_format(pin)) {
        memset(pin, 0, sizeof(pin));
        return json_err(req, "400 Bad Request", "PIN-код — від 4 до 8 цифр");
    }
    esp_err_t err = auth_set_pin(pin);
    memset(pin, 0, sizeof(pin));
    if (err != ESP_OK) {
        return json_err(req, "500 Internal Server Error", "Не вдалося зберегти PIN-код");
    }
    return json_ok(req);
}

static esp_err_t h_pin_reset(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    if (auth_clear_pin() != ESP_OK) {
        return json_err(req, "500 Internal Server Error", "Не вдалося скинути PIN-код");
    }
    return json_ok(req);
}

static void restart_cb(void *) { esp_restart(); }

static esp_err_t h_restart(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    ESP_LOGW(TAG, "Перезавантаження з веб-інтерфейсу");
    json_ok(req);
    esp_timer_start_once(s_restart_timer, 1000 * 1000);
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// Wi-Fi і точка доступу
// ---------------------------------------------------------------------------
static esp_err_t h_wifi_get(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char ssid[cfg::kSsidMaxLen + 1];
    char ap_ssid[33];
    char ap_pass[cfg::kWifiPassMaxLen + 1];
    char ssid_esc[cfg::kSsidMaxLen * 6 + 1];
    char pass_esc[cfg::kWifiPassMaxLen * 6 + 1];
    net_get_ssid(ssid, sizeof(ssid));
    net_ap_ssid(ap_ssid, sizeof(ap_ssid));
    net_ap_password(ap_pass, sizeof(ap_pass));
    net_json_escape(ssid_esc, sizeof(ssid_esc), ssid);
    net_json_escape(pass_esc, sizeof(pass_esc), ap_pass);
    memset(ap_pass, 0, sizeof(ap_pass));
    char json[768];
    snprintf(json, sizeof(json),
             "{\"ssid\":\"%s\",\"connected\":%s,\"ap\":%s,\"ap_ssid\":\"%s\",\"ap_pass\":\"%s\","
             "\"ap_left\":%u,\"ap_clients\":%d,\"ap_min\":%u}",
             ssid_esc, g_have_ip ? "true" : "false", net_ap_active() ? "true" : "false", ap_ssid, pass_esc,
             static_cast<unsigned>(net_ap_left_s()), net_ap_clients(),
             static_cast<unsigned>(cfg::kApTimeoutMs / 60000));
    memset(pass_esc, 0, sizeof(pass_esc));
    return send_json(req, "200 OK", json);
}

// Нова мережа: зберегти й перезавантажитися (як в оригінальному Light Watcher)
static esp_err_t h_wifi_post(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char body[cfg::kHttpMaxBody];
    if (!read_body(req, body, sizeof(body))) {
        return ESP_OK;
    }
    char ssid[cfg::kSsidMaxLen * 3 + 1];
    char pass[cfg::kWifiPassMaxLen * 3 + 1];
    form_get(body, "ssid", ssid, sizeof(ssid));
    form_get(body, "pass", pass, sizeof(pass));
    memset(body, 0, sizeof(body));
    size_t sl = strlen(ssid);
    size_t pl = strlen(pass);
    if (sl == 0 || sl > cfg::kSsidMaxLen) {
        return json_err(req, "400 Bad Request", "Назва мережі: від 1 до 32 байт");
    }
    char cur[cfg::kSsidMaxLen + 1];
    net_get_ssid(cur, sizeof(cur));
    if (pl == 0 && strcmp(cur, ssid) == 0) {
        memset(pass, 0, sizeof(pass));
        return json_err(req, "400 Bad Request", "Введіть пароль Wi-Fi");
    }
    if (pl != 0 && (pl < cfg::kWifiPassMinLen || pl > cfg::kWifiPassMaxLen - 1)) {
        memset(pass, 0, sizeof(pass));
        return json_err(req, "400 Bad Request", "Пароль Wi-Fi: від 8 до 63 символів (порожньо — відкрита мережа)");
    }
    bool ok = net_save_credentials(ssid, pass);
    memset(pass, 0, sizeof(pass));
    if (!ok) {
        return json_err(req, "500 Internal Server Error", "Не вдалося зберегти");
    }
    ESP_LOGW(TAG, "Нова мережа Wi-Fi — перезавантаження");
    json_ok(req);
    esp_timer_start_once(s_restart_timer, 1500 * 1000);
    return ESP_OK;
}

static esp_err_t h_wifi_scan(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char *buf = static_cast<char *>(malloc(cfg::kScanJsonSize));
    if (!buf) {
        return json_err(req, "503 Service Unavailable", "Мало пам'яті");
    }
    esp_err_t r;
    if (net_scan_json(buf, cfg::kScanJsonSize)) {
        r = send_json(req, "200 OK", buf);
    } else {
        r = json_err(req, "503 Service Unavailable", "Пошук не вдався, спробуйте ще раз");
    }
    free(buf);
    return r;
}

// action=on|off — увімкнути/вимкнути точку доступу; ap_pass=… — новий пароль
static esp_err_t h_ap_post(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char body[cfg::kHttpMaxBody];
    if (!read_body(req, body, sizeof(body))) {
        return ESP_OK;
    }
    char action[8];
    char pw[cfg::kWifiPassMaxLen * 3 + 1];
    form_get(body, "action", action, sizeof(action));
    form_get(body, "ap_pass", pw, sizeof(pw));
    memset(body, 0, sizeof(body));
    if (pw[0]) {
        bool ok = net_ap_set_password(pw);
        memset(pw, 0, sizeof(pw));
        if (!ok) {
            return json_err(req, "400 Bad Request", "Пароль точки доступу: 8–63 латинські літери, цифри або знаки");
        }
        return json_ok(req);
    }
    if (strcmp(action, "on") == 0) {
        net_request_ap(true);
    } else if (strcmp(action, "off") == 0) {
        net_request_ap(false);
    } else {
        return json_err(req, "400 Bad Request", "Невідома дія");
    }
    return json_ok(req);
}

// ---------------------------------------------------------------------------
// Графік відключень
// ---------------------------------------------------------------------------
static esp_err_t h_sched_get(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    SchedInfo si;
    schedule_get_info(&si);
    char today[128];
    char tomorrow[128];
    char fetched[24];
    if (!schedule_day_text(0, today, sizeof(today))) {
        today[0] = '\0';
    }
    if (!schedule_day_text(1, tomorrow, sizeof(tomorrow))) {
        tomorrow[0] = '\0';
    }
    if (si.fetched_ts > 0) {
        fmt_datetime(si.fetched_ts, fetched, sizeof(fetched));
    } else {
        fetched[0] = '\0';
    }
    static const char *const kStates[] = {"nogroup", "loading", "ok", "error"};
    char ch_err[64];
    char chan[96];
    int64_t ch_ts = schedule_channel_info(ch_err, sizeof(ch_err));
    if (ch_err[0]) {
        snprintf(chan, sizeof(chan), "помилка: %s", ch_err);
    } else if (ch_ts > 0) {
        fmt_datetime(ch_ts, chan, sizeof(chan));
    } else {
        chan[0] = '\0';
    }
    char json[800];
    snprintf(json, sizeof(json),
             "{\"region\":\"%s\",\"gmax\":%d,\"group\":\"%s\",\"state\":\"%s\",\"src\":\"%s\",\"fetched\":\"%s\",\"today\":\"%s\","
             "\"tomorrow\":\"%s\",\"err\":\"%s\",\"emerg\":%u,\"district\":%u,\"chan\":\"%s\"}",
             si.region, schedule_group_max(si.region), si.group, kStates[static_cast<int>(si.state)], si.src_update,
             fetched, today, tomorrow, si.error,
             (unsigned)schedule_emergency(), (unsigned)schedule_district(), chan);
    return send_json(req, "200 OK", json);
}

static esp_err_t h_sched_post(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char body[cfg::kHttpMaxBody];
    char group[kSchedGroupLen];
    char region[kSchedRegionLen];
    if (!read_body(req, body, sizeof(body))) {
        return ESP_OK;
    }
    form_get(body, "region", region, sizeof(region));
    form_get(body, "group", group, sizeof(group));
    char district[4];
    form_get(body, "district", district, sizeof(district));
    if (district[0]) {   // район області: 0 — не вибрано, 1…7
        if (district[0] < '0' || district[0] > '0' + kDtekDistricts || district[1]) {
            return json_err(req, "400 Bad Request", "Невідомий район");
        }
        if (schedule_set_district(district[0] - '0') != ESP_OK) {
            return json_err(req, "500 Internal Server Error", "Не вдалося зберегти район");
        }
        if (!region[0] && !group[0]) {
            return json_ok(req);
        }
    }
    if (region[0]) {   // розташування або "off" — вимкнути синхронізацію
        if (schedule_set_region(region) != ESP_OK) {
            return json_err(req, "400 Bad Request", "Невідоме розташування");
        }
        if (!group[0]) {
            return json_ok(req);
        }
    }
    if (!schedule_group_valid(group)) {
        return json_err(req, "400 Bad Request", "Невідома черга (або синхронізацію вимкнено)");
    }
    if (schedule_set_group(group) != ESP_OK) {
        return json_err(req, "500 Internal Server Error", "Не вдалося зберегти чергу");
    }
    return json_ok(req);
}

static esp_err_t h_sched_check_post(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    SchedInfo si;
    schedule_get_info(&si);
    if (!si.group[0]) {
        return json_err(req, "400 Bad Request", "Спочатку виберіть чергу");
    }
    schedule_request_check();
    return json_ok(req);
}

static esp_err_t h_sched_check_get(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char text[160];
    char esc[340];
    int st = schedule_check_result(text, sizeof(text));
    net_json_escape(esc, sizeof(esc), text);
    char json[400];
    snprintf(json, sizeof(json), "{\"state\":%d,\"text\":\"%s\"}", st, esc);
    return send_json(req, "200 OK", json);
}

// ---------------------------------------------------------------------------
esp_err_t web_server_start()
{
    esp_timer_create_args_t targs = {};
    targs.callback = restart_cb;
    targs.name = "restart";
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_restart_timer));

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = cfg::kHttpPort;
    config.max_open_sockets = cfg::kHttpMaxSockets;
    config.lru_purge_enable = true;
    config.stack_size = cfg::kHttpStack;
    config.max_uri_handlers = 36;
    config.uri_match_fn = httpd_uri_match_wildcard;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Не вдалося запустити HTTP-сервер: %s", esp_err_to_name(err));
        return err;
    }

    struct Route {
        const char *uri;
        httpd_method_t method;
        esp_err_t (*handler)(httpd_req_t *);
    };
    static const Route routes[] = {
        {"/", HTTP_GET, h_root},
        {"/api/setup", HTTP_POST, h_setup},
        {"/api/login", HTTP_POST, h_login},
        {"/api/logout", HTTP_POST, h_logout},
        {"/api/password", HTTP_POST, h_password},
        {"/api/password/reset", HTTP_POST, h_password_reset},
        {"/api/status", HTTP_GET, h_status},
        {"/api/telegram", HTTP_GET, h_tg_get},
        {"/api/telegram", HTTP_POST, h_tg_post},
        {"/api/telegram/test", HTTP_POST, h_tg_test},
        {"/api/telegram/check", HTTP_POST, h_tg_check_post},
        {"/api/telegram/check", HTTP_GET, h_tg_check_get},
        {"/api/ping", HTTP_GET, h_ping_get},
        {"/api/ping", HTTP_POST, h_ping_post},
        {"/api/ping/test", HTTP_POST, h_ping_test},
        {"/api/ota", HTTP_GET, h_ota_get},
        {"/api/ota/upload", HTTP_POST, h_ota_upload},
        {"/api/ota/cancel", HTTP_POST, h_ota_cancel},
        {"/api/ota/now", HTTP_POST, h_ota_now},
        {"/api/tgpin", HTTP_GET, h_pin_get},
        {"/api/tgpin", HTTP_POST, h_pin_post},
        {"/api/tgpin/reset", HTTP_POST, h_pin_reset},
        {"/api/clear_stats", HTTP_POST, h_clear},
        {"/api/restart", HTTP_POST, h_restart},
        {"/api/schedule", HTTP_GET, h_sched_get},
        {"/api/schedule", HTTP_POST, h_sched_post},
        {"/api/schedule/check", HTTP_POST, h_sched_check_post},
        {"/api/schedule/check", HTTP_GET, h_sched_check_get},
        {"/api/wifi", HTTP_GET, h_wifi_get},
        {"/api/wifi", HTTP_POST, h_wifi_post},
        {"/api/wifi/scan", HTTP_GET, h_wifi_scan},
        {"/api/wifi/ap", HTTP_POST, h_ap_post},
        {"/*", HTTP_GET, h_redirect},   // будь-яка інша сторінка веде на головну
    };
    for (const Route &r : routes) {
        httpd_uri_t u = {};
        u.uri = r.uri;
        u.method = r.method;
        u.handler = r.handler;
        httpd_register_uri_handler(s_server, &u);
    }
    ESP_LOGI(TAG, "Веб-інтерфейс запущено на порту %u", cfg::kHttpPort);
    return ESP_OK;
}
