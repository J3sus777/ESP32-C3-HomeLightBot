#include "serial_cmd.h"

#include <Arduino.h>

#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "app_state.h"
#include "auth.h"
#include "config.h"
#include "dtek_channel.h"
#include "net_info.h"
#include "ping.h"
#include "power_monitor.h"
#include "schedule.h"
#include "storage.h"
#include "telegram.h"
#include "time_sync.h"
#include "hlb_log.h"   // останнім: перевизначає ESP_LOGx

static const char *TAG = "cmd";

static constexpr size_t kLineMax = 160;
static constexpr uint32_t kIdleMs = 300;   // Serial Monitor з «No Line Ending»: рядок завершує пауза

static char s_line[kLineMax];
static size_t s_len = 0;
static bool s_overflow = false;
static uint32_t s_last_rx_ms = 0;

const char *reset_reason_str()
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "увімкнення живлення";
    case ESP_RST_EXT:       return "кнопка RESET";
    case ESP_RST_SW:        return "програмний перезапуск (reboot, нова прошивка, зміна Wi-Fi)";
    case ESP_RST_PANIC:     return "ЗБІЙ ПРОГРАМИ (panic)";
    case ESP_RST_INT_WDT:   return "ЗАВИСАННЯ (сторожовий таймер переривань)";
    case ESP_RST_TASK_WDT:  return "ЗАВИСАННЯ (сторожовий таймер задач)";
    case ESP_RST_WDT:       return "ЗАВИСАННЯ (сторожовий таймер)";
    case ESP_RST_BROWNOUT:  return "ПРОСІДАННЯ ЖИВЛЕННЯ (brownout) — слабкий USB-блок або кабель";
    case ESP_RST_DEEPSLEEP: return "вихід зі сну";
    case ESP_RST_USB:       return "перезапуск через USB (прошивка / Serial Monitor)";
    case ESP_RST_JTAG:      return "перезапуск через JTAG";
    default:                return "невідома";
    }
}

void app_reset_settings()
{
    ESP_LOGW(TAG, "Скидання налаштувань: Telegram, бот Cloudflare, пароль веб-інтерфейсу, пароль точки доступу");
    storage_clear_telegram();
    ping_set("", "");
    storage_clear_password();
    storage_clear_pin();
    TelegramSettings empty = {};
    state_set_telegram(empty);
    telegram_notify_settings_changed();
    auth_reset();
    net_ap_reset_password();
}

static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...)
{
    char buf[384];   // кирилиця — 2 байти на літеру; найдовший рядок — «Пам'ять: …» у status
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    Serial.print(buf);
    Serial.print("\r\n");
    Serial.flush();   // буфер USB CDC малий: без цього довгий вивід (help) губить рядки
}

static void cmd_help()
{
    out("Команди (введіть у рядок зверху Serial Monitor і натисніть Enter):");
    out("  help                     - цей список");
    out("  status                   - стан: світло, Wi-Fi, точка доступу, Telegram, пам'ять");
    out("  reboot                   - перезапустити плату");
    out("  ap                       - увімкнути точку доступу на %u хв", (unsigned)(cfg::kApTimeoutMs / 60000));
    out("  ap off                   - вимкнути точку доступу");
    out("  scan                     - знайти мережі Wi-Fi поруч");
    out("  wifi <мережа> <пароль>   - задати Wi-Fi і перезапуститися (назву з пробілами - в лапках:");
    out("                             wifi \"My Net\" pass123; відкрита мережа - без пароля)");
    out("  wifi_reset               - забути мережу Wi-Fi і перезапуститися");
    out("  dst_test [summer]        - тестове сповіщення в Telegram про перехід на зимовий (літній) час");
    out("  ntp_test / mem_test      - тестове сповіщення в Telegram: немає NTP / проблеми з пам'яттю");
    out("  sched_test               - тестове сповіщення в Telegram: графік ДТЕК не оновлюється");
    out("  login_test               - тестове сповіщення в Telegram: невдалі спроби входу");
    out("  resume                   - зняти паузу бота (/pause), якщо немає доступу до Telegram");
    out("  emerg_test [extra] [off] - тестове сповіщення: аварійні (екстрені) відключення запроваджено (скасовано)");
    out("  banner                   - банер і канал ДТЕК: чи діють аварійні / екстрені відключення");
    out("  sched_district <0-7>     - район Київської області для постів ДТЕК (без номера — список)");
    out("  sched_region <kyiv|kyiv-region|off> - розташування для графіка: Київ, Київська область, вимкнути");
    out("  sched_at ГГ:ХХ           - як графік оцінить відключення сьогодні о ГГ:ХХ (без Telegram)");
    out("  cf_test                  - тестове сповіщення в Telegram: немає зв'язку з Cloudflare");
    out("  tg_check                 - перевірити зв'язок з Telegram (без повідомлень у чат)");
    out("  sched_check              - перевірити зв'язок з дзеркалом графіка ДТЕК (завантажити графік зараз)");
    out("  ping                     - пінг бота Cloudflare зараз і його стан");
    out("  ping_set <адреса> <ключ> - задати бота Cloudflare: ping_set https://назва.піддомен.workers.dev КЛЮЧ");
    out("  ping_off                 - вимкнути пінг бота Cloudflare");
    out("  ping_interval <сек.>     - періодичність пінгу: %u...%u сек. (зараз - команда ping)",
        (unsigned)(cfg::kPingIntervalMinMs / 1000), (unsigned)(cfg::kPingIntervalMaxMs / 1000));
    out("  pw_reset                 - скинути пароль веб-інтерфейсу (якщо забули), решта налаштувань лишається");
    out("  settings_reset           - скинути Telegram, бота Cloudflare, пароль веб-інтерфейсу;");
    out("                             пароль точки доступу -> стандартний");
}

static void cmd_status()
{
    char buf[80];
    PowerState ps;
    state_get_power(&ps);
    int64_t up_s = esp_timer_get_time() / 1000000;

    out("--- HomeLightBot v%s (Arduino) ---", cfg::kFwVersion);
    fmt_duration(up_s, buf, sizeof(buf));
    out("Працює:          %s", buf);
    out("Причина запуску: %s", reset_reason_str());
    power_fmt_since(ps, buf, sizeof(buf));
    out("Світло:          %s (%s)", ps.power_on ? "присутнє" : "відсутнє", buf);
    out("Час:             %s", time_is_synced() ? "синхронізовано" : "ще не синхронізовано");
    out("Літній час:      %s", time_dst_text());
    {
        bool to_summer = false;
        char d[16];
        if (time_next_dst_date(d, sizeof(d), &to_summer)) {
            out("Наступний перехід на %s час: %s", to_summer ? "літній" : "зимовий", d);
        }
    }

    char ssid[cfg::kSsidMaxLen + 1];
    net_get_ssid(ssid, sizeof(ssid));
    if (!ssid[0]) {
        out("Wi-Fi:           мережу не задано");
    } else {
        char ip[20];
        net_get_ip(ip, sizeof(ip));
        if (ip[0]) {
            out("Wi-Fi:           «%s», підключено, IP %s, сигнал %d dBm", ssid, ip, net_get_rssi());
            out("Веб-інтерфейс:   http://%s  або  http://homelightbot.local", ip);
        } else {
            out("Wi-Fi:           «%s», не підключено (пробую знову)", ssid);
        }
    }

    {
        char mac[18];
        net_get_mac(mac, sizeof(mac));
        out("MAC:             %s", mac);
    }

    if (net_ap_active()) {
        char ap_ssid[40], ap_pass[cfg::kWifiPassMaxLen + 1];
        net_ap_ssid(ap_ssid, sizeof(ap_ssid));
        net_ap_password(ap_pass, sizeof(ap_pass));
        uint32_t left = net_ap_left_s();
        out("Точка доступу:   «%s», пароль %s, ще %u:%02u, під'єднано %d (http://192.168.4.1)", ap_ssid,
            ap_pass, (unsigned)(left / 60), (unsigned)(left % 60), net_ap_clients());
    } else {
        out("Точка доступу:   вимкнена (команда ap - увімкнути)");
    }

    out("Telegram:        %s", state_telegram_configured() ? "налаштовано" : "не налаштовано");
    {
        char pt[256];
        ping_status_text(pt, sizeof(pt));
        out("Бот Cloudflare:  %s", pt);
    }
    out("Пароль веб:      %s", auth_has_password() ? "задано" : "не задано");
    {
        size_t total = heap_caps_get_total_size(MALLOC_CAP_8BIT);
        size_t used = total - heap_caps_get_free_size(MALLOC_CAP_8BIT);
        out("Пам'ять:         зайнято %u КБ з %u КБ (%u%%), найбільший суцільний вільний блок пам'яті %u КБ, вільна пам'ять при макс. навантаженні %u КБ",
            (unsigned)(used / 1024), (unsigned)(total / 1024), (unsigned)(used * 100 / total),
            (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024),
            (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT) / 1024));
    }
    {
        int64_t lm = time_last_sync_mono();
        if (lm >= 0) {
            char d[48];
            fmt_duration((esp_timer_get_time() - lm) / 1000000, d, sizeof(d));
            out("NTP:             остання синхронізація %s тому", d);
        } else {
            out("NTP:             у цьому запуску синхронізації ще не було");
        }
    }
}

static void cmd_scan()
{
    out("Пошук мереж... (до 5 с)");
    int idx = 0;
    int n = net_scan(
        [](const char *ssid, int rssi, bool locked, void *p) -> bool {
            int &i = *static_cast<int *>(p);
            const char *q = rssi >= -55 ? "відмінний" : rssi >= -67 ? "добрий" : rssi >= -75 ? "слабкий" : "дуже слабкий";
            out("  %2d. %-32s %4d dBm  %-12s %s", ++i, ssid, rssi, q, locked ? "з паролем" : "відкрита");
            return true;
        },
        &idx);
    if (n < 0) {
        out("Пошук не вдався, спробуйте ще раз");
    } else if (n == 0) {
        out("Мереж не знайдено");
    } else {
        out("Знайдено мереж: %d. Підключитися: wifi <мережа> <пароль>", n);
    }
}

// Наступне слово рядка; "лапки" дозволяють пробіли. Повертає false, якщо слів більше немає.
static bool next_arg(char *&p, char *dst, size_t size, bool *too_long)
{
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) return false;
    bool quoted = (*p == '"');
    if (quoted) p++;
    size_t n = 0;
    while (*p && (quoted ? *p != '"' : (*p != ' ' && *p != '\t'))) {
        if (n + 1 < size) dst[n++] = *p;
        else *too_long = true;
        p++;
    }
    if (quoted && *p == '"') p++;
    dst[n] = '\0';
    return true;
}

static void cmd_wifi(char *args)
{
    char ssid[cfg::kSsidMaxLen + 1];
    char pass[cfg::kWifiPassMaxLen + 1];
    bool too_long = false;
    if (!next_arg(args, ssid, sizeof(ssid), &too_long) || !ssid[0]) {
        out("Потрібна назва мережі: wifi <мережа> <пароль>");
        return;
    }
    if (!next_arg(args, pass, sizeof(pass), &too_long)) pass[0] = '\0';
    if (too_long) {
        out("Задовга назва (до %u символів) або пароль (до %u)", (unsigned)cfg::kSsidMaxLen,
            (unsigned)(cfg::kWifiPassMaxLen - 1));
        return;
    }
    size_t pl = strlen(pass);
    if (pl > 0 && pl < cfg::kWifiPassMinLen) {
        out("Пароль Wi-Fi має бути від %u символів (або без пароля для відкритої мережі)",
            (unsigned)cfg::kWifiPassMinLen);
        return;
    }
    if (!net_save_credentials(ssid, pass)) {
        out("Не вдалося зберегти мережу");
        return;
    }
    out("Мережу «%s» збережено%s. Перезапуск...", ssid, pl ? "" : " (відкрита, без пароля)");
    delay(500);
    esp_restart();
}

static void cmd_ping_set(char *args)
{
    char url[cfg::kPingUrlMaxLen + 1];
    char key[cfg::kPingKeyMaxLen + 1];
    bool too_long = false;
    if (!next_arg(args, url, sizeof(url), &too_long) || !next_arg(args, key, sizeof(key), &too_long)) {
        out("Потрібні адреса і ключ: ping_set https://назва.піддомен.workers.dev КЛЮЧ");
        return;
    }
    if (too_long || !ping_url_valid(url)) {
        out("Адреса має починатися з https:// і бути без пробілів, ? і # (до %u символів)", (unsigned)cfg::kPingUrlMaxLen);
    } else if (!ping_key_valid(key)) {
        out("Ключ - лише латинські літери й цифри, від %u до %u символів", (unsigned)cfg::kPingKeyMinLen,
            (unsigned)cfg::kPingKeyMaxLen);
    } else if (ping_set(url, key) != ESP_OK) {
        out("Не вдалося зберегти");
    } else {
        out("Бота Cloudflare збережено, перший пінг - за кілька секунд (команда ping - стан)");
    }
    memset(key, 0, sizeof(key));
}

static void execute(char *line)
{
    // Обрізати пробіли з країв
    while (*line == ' ' || *line == '\t') line++;
    size_t n = strlen(line);
    while (n && (line[n - 1] == ' ' || line[n - 1] == '\t')) line[--n] = '\0';
    if (!n) return;

    // Перше слово — команда (без урахування регістру), решта — аргументи
    char *args = line;
    while (*args && *args != ' ' && *args != '\t') {
        *args = (char)tolower((unsigned char)*args);
        args++;
    }
    if (*args) *args++ = '\0';

    if (!strcmp(line, "wifi")) {
        out("> wifi ...");   // пароль у відповідь не повторюємо
        cmd_wifi(args);
        return;
    }
    if (!strcmp(line, "ping_set")) {
        out("> ping_set ...");   // ключ у відповідь не повторюємо
        cmd_ping_set(args);
        return;
    }
    out("> %s%s%s", line, *args ? " " : "", args);

    if (!strcmp(line, "help") || !strcmp(line, "?")) {
        cmd_help();
    } else if (!strcmp(line, "status")) {
        cmd_status();
    } else if (!strcmp(line, "scan")) {
        cmd_scan();
    } else if (!strcmp(line, "sched_check")) {
        schedule_request_check();
        out("Перевіряю зв'язок з дзеркалом графіка - результат за кілька секунд у журналі (рядок sched:)");
    } else if (!strcmp(line, "tg_check")) {
        if (!state_telegram_configured()) {
            out("Telegram не налаштовано");
        } else {
            telegram_request_check();
            out("Перевіряю зв'язок з Telegram - результат за кілька секунд у журналі (рядок telegram: Перевірка зв'язку)");
        }
    } else if (!strcmp(line, "ping")) {
        PingInfo pi;
        ping_get_info(&pi);
        if (!pi.enabled) {
            out("Бота Cloudflare не налаштовано: ping_set <адреса> <ключ> або веб-інтерфейс, вкладка «Налаштування синхронізації»");
        } else {
            char pt[256];
            ping_status_text(pt, sizeof(pt));
            out("Бот Cloudflare: %s (ключ ...%s), пінг кожні %u сек., зараз: %s", pi.url, pi.key_hint,
                (unsigned)(pi.interval_ms / 1000), pt);
            ping_request_now();
            out("Пінг запущено - результат за кілька секунд у журналі (рядок ping:) і в команді status");
        }
    } else if (!strcmp(line, "ping_interval")) {
        char *end = nullptr;
        unsigned long v = strtoul(args, &end, 10);   // секунди
        if (!*args || *end || v > cfg::kPingIntervalMaxMs / 1000 || !ping_interval_valid(static_cast<uint32_t>(v * 1000))) {
            out("Потрібно число від %u до %u сек.: ping_interval 300", (unsigned)(cfg::kPingIntervalMinMs / 1000),
                (unsigned)(cfg::kPingIntervalMaxMs / 1000));
        } else if (ping_set_interval(static_cast<uint32_t>(v * 1000)) != ESP_OK) {
            out("Не вдалося зберегти");
        } else {
            out("Періодичність пінгу: кожні %lu сек. (%lu хв %lu сек.)", v, v / 60, v % 60);
        }
    } else if (!strcmp(line, "ping_off")) {
        ping_set("", "");
        out("Пінг бота Cloudflare вимкнено");
    } else if (!strcmp(line, "emerg_test")) {
        if (!state_telegram_configured()) {
            out("Telegram не налаштовано — сповіщення нікуди надсилати");
        } else {
            uint8_t kind = strstr(args, "extra") ? kSchedEmergExtra : kSchedEmergAvar;
            bool on = strstr(args, "off") == nullptr;
            schedule_post_emerg_event(kind, on, true);
            out("Тестове сповіщення «%s відключення %s» поставлено в чергу",
                kind == kSchedEmergAvar ? "аварійні" : "екстрені", on ? "запроваджено" : "скасовано");
        }
    } else if (!strcmp(line, "resume")) {
        if (telegram_pause_until() == 0) {
            out("Бот не на паузі");
        } else {
            telegram_request_resume();
            out("Паузу буде знято — власник і група отримають повідомлення");
        }
    } else if (!strcmp(line, "sched_region")) {
        if (schedule_set_region(args) != ESP_OK) {
            out("Потрібно: sched_region kyiv (Київ), sched_region kyiv-region (Київська область) або sched_region off");
        } else {
            SchedInfo si;
            schedule_get_info(&si);
            out("Графік ДТЕК: %s%s%s", schedule_region_name(si.region), si.group[0] ? ", черга " : "", si.group);
        }
    } else if (!strcmp(line, "sched_district")) {
        bool valid = args[0] >= '0' && args[0] <= '0' + kDtekDistricts && !args[1];
        if (!valid || schedule_set_district(args[0] - '0') != ESP_OK) {
            out("Потрібно: sched_district <0-7> (0 — не вибрано):");
            for (int i = 1; i <= kDtekDistricts; i++) {
                out("  %d - %s", i, dtek_district_name(i));
            }
        }
        int d = schedule_district();
        out("Район: %s", d ? dtek_district_name(d) : "не вибрано (вся область)");
    } else if (!strcmp(line, "banner")) {
        static char att[kSchedAttentionLen];
        schedule_attention(att, sizeof(att));
        uint8_t f = schedule_emergency();
        char ch_err[64];
        bool ch_read = schedule_channel_info(ch_err, sizeof(ch_err)) > 0;
        out("Канал ДТЕК: %s", ch_err[0] ? ch_err : ch_read ? "прочитано" : "ще не прочитано");
        out("Банер ДТЕК: %s", att[0] ? att : "(немає або ще не завантажено)");
        out("Аварійні: %s, екстрені: %s", (f & kSchedEmergAvar) ? "так" : "ні", (f & kSchedEmergExtra) ? "так" : "ні");
    } else if (!strcmp(line, "login_test")) {
        if (!state_telegram_configured()) {
            out("Telegram не налаштовано — сповіщення нікуди надсилати");
        } else {
            TgEvent ev = {};
            ev.type = TgEventType::LoginFail;
            ev.lost_boot_mono_us = -1;
            ev.off_mono_us = -1;
            ev.ts = time(nullptr);
            ev.mono_us = esp_timer_get_time();
            snprintf(ev.ip, sizeof(ev.ip), "192.168.1.100");
            telegram_post(ev);
            out("Тестове сповіщення «Невдалі спроби входу» поставлено в чергу");
        }
    } else if (!strcmp(line, "cf_test")) {
        if (!state_telegram_configured()) {
            out("Telegram не налаштовано — сповіщення нікуди надсилати");
        } else {
            ping_post_test_event();
            out("Тестове сповіщення «Немає зв'язку з Cloudflare» поставлено в чергу Telegram (з реальними даними)");
        }
    } else if (!strcmp(line, "sched_at")) {
        int hh = -1;
        int mm = -1;
        time_t now = time(nullptr);
        if (sscanf(args, "%d:%d", &hh, &mm) != 2 || hh < 0 || hh > 23 || mm < 0 || mm > 59 || now < 1700000000) {
            out("Потрібно: sched_at 19:40 (і синхронізований час)");
        } else {
            struct tm tm;
            localtime_r(&now, &tm);
            tm.tm_hour = hh;
            tm.tm_min = mm;
            tm.tm_sec = 0;
            tm.tm_isdst = -1;
            SchedVerdict v = schedule_classify(static_cast<int64_t>(mktime(&tm)));
            static const char *const kinds[] = {"черга не задана", "графік невідомий", "ЗА ГРАФІКОМ",
                                                "можливе за графіком", "НЕ ЗА ГРАФІКОМ"};
            auto hm = [](int64_t ts, char *buf) {
                time_t x = static_cast<time_t>(ts);
                struct tm t2;
                localtime_r(&x, &t2);
                if (ts > 0) {
                    strftime(buf, 8, "%H:%M", &t2);
                } else {
                    strcpy(buf, "-");
                }
            };
            char f[8];
            char u[8];
            char k[8];
            hm(v.from_ts, f);
            hm(v.until_ts, u);
            hm(v.known_ts, k);
            out("%02d:%02d: %s (черга %s), блок з %s до %s, графік відомий до %s", hh, mm,
                kinds[static_cast<int>(v.kind)], v.group, f, u, k);
        }
    } else if (!strcmp(line, "sched_test")) {
        SchedInfo si;
        schedule_get_info(&si);
        if (!state_telegram_configured()) {
            out("Telegram не налаштовано — сповіщення нікуди надсилати");
        } else if (!si.group[0]) {
            out("Синхронізацію з графіками ДТЕК вимкнено або черга не задана (вкладка «Налаштування синхронізації»)");
        } else {
            int64_t ago = si.fetched_ts > 0 && time_is_synced() ? static_cast<int64_t>(time(nullptr)) - si.fetched_ts : 0;
            schedule_post_sched_lost_event(ago, si.fetched_ts);
            out("Тестове сповіщення «Графік ДТЕК не оновлюється» поставлено в чергу Telegram (з реальними даними)");
        }
    } else if (!strcmp(line, "ntp_test") || !strcmp(line, "mem_test")) {
        if (!state_telegram_configured()) {
            out("Telegram не налаштовано — сповіщення нікуди надсилати");
        } else if (line[0] == 'n') {
            int64_t last_mono = time_last_sync_mono();
            int64_t up = esp_timer_get_time() / 1000000;
            schedule_post_ntp_event(last_mono >= 0 ? up - last_mono / 1000000 : up, time_last_sync_ts());
            out("Тестове сповіщення «Немає синхронізації часу» поставлено в чергу Telegram (з реальними даними)");
        } else {
            schedule_post_mem_event();
            out("Тестове сповіщення «Проблеми з пам'яттю» поставлено в чергу Telegram (з поточними даними)");
        }
    } else if (!strcmp(line, "dst_test")) {
        while (*args == ' ') args++;
        bool summer = !strcasecmp(args, "summer");
        if (!state_telegram_configured()) {
            out("Telegram не налаштовано — сповіщення нікуди надсилати");
        } else if (!time_is_synced()) {
            out("Час ще не синхронізовано — спробуйте трохи пізніше");
        } else {
            schedule_post_dst_event(summer);
            out("Тестове сповіщення про перехід на %s час поставлено в чергу Telegram",
                summer ? "літній" : "зимовий");
        }
    } else if (!strcmp(line, "reboot") || !strcmp(line, "restart") || !strcmp(line, "reset")) {
        out("Перезапуск...");
        delay(300);
        esp_restart();
    } else if (!strcmp(line, "ap")) {
        while (*args == ' ') args++;
        if (!strcasecmp(args, "off")) {
            net_request_ap(false);
            out("Точку доступу буде вимкнено");
        } else if (!*args || !strcasecmp(args, "on")) {
            net_request_ap(true);
            out("Точку доступу буде увімкнено на %u хв (назва і пароль з'являться нижче; або команда status)",
                (unsigned)(cfg::kApTimeoutMs / 60000));
        } else {
            out("Використання: ap  або  ap off");
        }
    } else if (!strcmp(line, "wifi_reset")) {
        out("Мережу Wi-Fi забуто. Перезапуск, після нього увімкнеться точка доступу...");
        net_clear_credentials();
        delay(500);
        esp_restart();
    } else if (!strcmp(line, "pw_reset")) {
        auth_clear_password();
        out("Пароль веб-інтерфейсу скинуто. Відкрийте веб-інтерфейс і задайте новий (вкладка «Безпека»)");
    } else if (!strcmp(line, "settings_reset")) {
        app_reset_settings();
        out("Готово: Telegram, бота Cloudflare і пароль веб-інтерфейсу скинуто, пароль точки доступу - стандартний");
    } else {
        out("Невідома команда «%s». Введіть help", line);
    }
}

void serial_cmd_poll()
{
    uint32_t now = millis();
    while (Serial.available() > 0) {
        int c = Serial.read();
        if (c < 0) break;
        s_last_rx_ms = now;
        if (c == '\r' || c == '\n') {
            if (s_overflow) {
                out("Задовгий рядок (до %u символів)", (unsigned)(kLineMax - 1));
            } else {
                s_line[s_len] = '\0';
                execute(s_line);
            }
            s_len = 0;
            s_overflow = false;
            continue;
        }
        if (s_len + 1 < kLineMax) s_line[s_len++] = (char)c;
        else s_overflow = true;
    }
    // Без символу кінця рядка — виконати після паузи
    if ((s_len || s_overflow) && now - s_last_rx_ms > kIdleMs) {
        if (s_overflow) {
            out("Задовгий рядок (до %u символів)", (unsigned)(kLineMax - 1));
        } else {
            s_line[s_len] = '\0';
            execute(s_line);
        }
        s_len = 0;
        s_overflow = false;
    }
}
