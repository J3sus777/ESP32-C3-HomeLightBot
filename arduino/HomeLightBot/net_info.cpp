#include <Arduino.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <WiFi.h>

#include <atomic>
#include <cstdio>
#include <cstring>

#include "esp_mac.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "app_state.h"
#include "config.h"
#include "net_info.h"
#include "storage.h"
#include "hlb_log.h"   // останнім: перевизначає ESP_LOGx після заголовків Arduino

static const char *TAG = "net";

static SemaphoreHandle_t s_mtx;                 // виклики бібліотеки WiFi з різних задач
static char s_ssid[cfg::kSsidMaxLen + 1];
static char s_pass[cfg::kWifiPassMaxLen + 1];
static char s_ap_ssid[33];
static char s_ap_pass[cfg::kWifiPassMaxLen + 1];

static std::atomic<uint32_t> s_ip4{0};          // IPv4 у мережевому порядку байтів
static std::atomic<bool> s_ever_connected{false};
static std::atomic<int> s_ap_req{0};            // 1 — увімкнути, -1 — вимкнути
static std::atomic<bool> s_ap_on{false};
static std::atomic<uint32_t> s_ap_start_ms{0};

// Змінюються лише з net_loop()
static DNSServer s_dns;
static uint32_t s_boot_ms = 0;
static uint32_t s_last_try_ms = 0;
static bool s_fallback_done = false;
static bool s_mdns_on = false;

namespace {
class Lock {
public:
    Lock() { xSemaphoreTake(s_mtx, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(s_mtx); }
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
};
} // namespace

static void ip_to_str(uint32_t ip, char *buf, size_t size)
{
    snprintf(buf, size, "%u.%u.%u.%u", static_cast<unsigned>(ip & 0xFF), static_cast<unsigned>((ip >> 8) & 0xFF),
             static_cast<unsigned>((ip >> 16) & 0xFF), static_cast<unsigned>(ip >> 24));
}

// ESP32-C3 SuperMini: на повній потужності роутер часто не приймає кадри (див. config.h)
static void apply_tx_power()
{
    if (cfg::kWifiLimitTxPower) {
        WiFi.setTxPower(WIFI_POWER_8_5dBm);
    }
}

static void on_event(arduino_event_id_t id, arduino_event_info_t info)
{
    switch (id) {
    case ARDUINO_EVENT_WIFI_STA_GOT_IP: {
        s_ip4 = info.got_ip.ip_info.ip.addr;
        g_have_ip = true;
        s_ever_connected = true;
        char ip[16];
        ip_to_str(info.got_ip.ip_info.ip.addr, ip, sizeof(ip));
        ESP_LOGI(TAG, "Отримано IP: %s", ip);
        ESP_LOGI(TAG, "Веб-інтерфейс: http://%s.local або http://%s", cfg::kMdnsHost, ip);
        break;
    }
    case ARDUINO_EVENT_WIFI_STA_LOST_IP:
        ESP_LOGW(TAG, "IP-адресу втрачено");
        g_have_ip = false;
        s_ip4 = 0;
        break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
        if (g_have_ip) {
            ESP_LOGW(TAG, "Wi-Fi: з'єднання втрачено (причина %u) — перепідключення",
                     info.wifi_sta_disconnected.reason);
        } else {
            ESP_LOGW(TAG, "Wi-Fi: не вдалося підключитися (причина %u, RSSI %d dBm)",
                     info.wifi_sta_disconnected.reason, info.wifi_sta_disconnected.rssi);
        }
        g_have_ip = false;
        s_ip4 = 0;
        break;
    case ARDUINO_EVENT_WIFI_AP_STACONNECTED:
        ESP_LOGI(TAG, "До точки доступу під'єдналися (клієнтів: %d)", WiFi.softAPgetStationNum());
        break;
    default:
        break;
    }
}

// Пароль точки доступу: заданий у веб-інтерфейсі > kApPassword з config.h > згенерований випадковий
static void load_ap_password()
{
    if (storage_load_ap_pass(s_ap_pass, sizeof(s_ap_pass)) == ESP_OK && strlen(s_ap_pass) >= cfg::kWifiPassMinLen) {
        return;
    }
    if (strlen(cfg::kApPassword) >= cfg::kWifiPassMinLen && strlen(cfg::kApPassword) < cfg::kWifiPassMaxLen) {
        // Пароль за замовчуванням у NVS не пишемо: зміна в config.h діятиме після перепрошивки
        snprintf(s_ap_pass, sizeof(s_ap_pass), "%s", cfg::kApPassword);
        return;
    } else {
        // Без схожих символів (l/1, O/0), щоб легко переписати з Serial Monitor
        static const char kAlphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
        for (size_t i = 0; i < cfg::kApGeneratedLen; i++) {
            s_ap_pass[i] = kAlphabet[esp_random() % (sizeof(kAlphabet) - 1)];
        }
        s_ap_pass[cfg::kApGeneratedLen] = '\0';
    }
    storage_save_ap_pass(s_ap_pass);
}

static void sta_connect()
{
    s_last_try_ms = millis();
    if (!s_ssid[0]) {
        return;
    }
    WiFi.begin(s_ssid, s_pass[0] ? s_pass : nullptr);
}

static void ap_start(const char *reason)
{
    if (s_ap_on) {
        s_ap_start_ms = millis();   // уже працює — просто продовжуємо таймер
        ESP_LOGI(TAG, "Точку доступу продовжено ще на %u хв", static_cast<unsigned>(cfg::kApTimeoutMs / 60000));
        return;
    }
    {
        Lock l;
        WiFi.mode(WIFI_AP_STA);
        IPAddress ip(192, 168, 4, 1);
        WiFi.softAPConfig(ip, ip, IPAddress(255, 255, 255, 0));
        int channel = g_have_ip ? WiFi.channel() : 1;   // з підключеною мережею — той самий канал
        if (!WiFi.softAP(s_ap_ssid, s_ap_pass, channel, 0, cfg::kApMaxClients)) {
            ESP_LOGE(TAG, "Не вдалося запустити точку доступу");
            WiFi.mode(WIFI_STA);
            return;
        }
        apply_tx_power();
        s_dns.start(53, "*", ip);   // будь-яка адреса веде на сторінку налаштування
    }
    s_ap_start_ms = millis();
    s_ap_on = true;
    ESP_LOGW(TAG, "Точка доступу для налаштування увімкнена (%s) на %u хв:", reason,
             static_cast<unsigned>(cfg::kApTimeoutMs / 60000));
    ESP_LOGW(TAG, "  мережа «%s», пароль: %s", s_ap_ssid, s_ap_pass);
    ESP_LOGW(TAG, "  після під'єднання відкрийте http://192.168.4.1");
}

static void ap_stop(const char *reason)
{
    if (!s_ap_on) {
        return;
    }
    {
        Lock l;
        s_dns.stop();
        WiFi.softAPdisconnect(true);
        WiFi.mode(WIFI_STA);
        apply_tx_power();
    }
    s_ap_on = false;
    ESP_LOGI(TAG, "Точку доступу вимкнено (%s)", reason);
    if (s_ssid[0] && !g_have_ip) {
        Lock l;
        sta_connect();
    }
}

void net_start()
{
    s_mtx = xSemaphoreCreateMutex();
    configASSERT(s_mtx);
    storage_load_wifi(s_ssid, sizeof(s_ssid), s_pass, sizeof(s_pass));
    load_ap_password();
    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%s-%02X%02X", cfg::kApSsidPrefix, mac[4], mac[5]);

    WiFi.persistent(false);         // власне збереження в NVS (namespace "lw")
    WiFi.setAutoReconnect(false);   // повтори робить net_loop(): так точка доступу не «стрибає» каналами
    WiFi.setHostname(cfg::kMdnsHost);
    WiFi.onEvent(on_event);
    WiFi.mode(WIFI_STA);
    apply_tx_power();
    s_boot_ms = millis();

    if (s_ssid[0]) {
        ESP_LOGI(TAG, "Підключення до Wi-Fi «%s»…", s_ssid);
        sta_connect();
    } else {
        ESP_LOGW(TAG, "Мережу Wi-Fi ще не задано");
        ap_start("мережу Wi-Fi не задано");
    }
}

void net_loop()
{
    uint32_t now = millis();

    int req = s_ap_req.exchange(0);
    if (req > 0) {
        ap_start("запит користувача");
    } else if (req < 0) {
        ap_stop("запит користувача");
    }

    // Після запуску жодного разу не підключилися — один раз вмикаємо точку доступу.
    // Якщо зв'язок був і зник (немає світла), просто чекаємо на роутер.
    if (s_ssid[0] && !s_ever_connected && !s_fallback_done && now - s_boot_ms >= cfg::kWifiFallbackMs) {
        s_fallback_done = true;
        ap_start("не вдалося підключитися до Wi-Fi");
    }

    if (s_ap_on) {
        // millis() заново: ap_start() вище триває ~2 с, і зі старим now різниця переповнилася б
        uint32_t elapsed = millis() - s_ap_start_ms;
        int clients = WiFi.softAPgetStationNum();
        // Поки хтось під'єднаний — не обриваємо налаштування, але не довше за kApMaxMs
        if ((elapsed >= cfg::kApTimeoutMs && clients == 0) || elapsed >= cfg::kApMaxMs) {
            ap_stop("спрацював таймер");
        } else {
            s_dns.processNextRequest();
        }
    }

    now = millis();
    if (s_ssid[0] && !g_have_ip) {
        uint32_t interval = s_ap_on ? cfg::kWifiRetryApMs : cfg::kWifiRetryMs;
        if (now - s_last_try_ms >= interval) {
            Lock l;
            sta_connect();
        }
    }

    if (g_have_ip && !s_mdns_on) {
        if (MDNS.begin(cfg::kMdnsHost)) {
            MDNS.addService("http", "tcp", cfg::kHttpPort);
            s_mdns_on = true;
            ESP_LOGI(TAG, "mDNS: %s.local зареєстровано", cfg::kMdnsHost);
        }
    }
}

void net_get_ip(char *buf, size_t size)
{
    uint32_t ip = s_ip4;
    if (ip == 0) {
        buf[0] = '\0';
        return;
    }
    ip_to_str(ip, buf, size);
}

void net_get_mac(char *buf, size_t size)
{
    uint8_t m[6] = {};
    esp_read_mac(m, ESP_MAC_WIFI_STA);   // MAC Wi-Fi-клієнта — її бачить роутер (список пристроїв, DHCP)
    snprintf(buf, size, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

int net_get_rssi()
{
    return g_have_ip ? WiFi.RSSI() : 0;
}

bool net_has_credentials()
{
    Lock l;
    return s_ssid[0] != '\0';
}

bool net_has_wifi_pass()
{
    Lock l;
    return s_ssid[0] && s_pass[0];
}

void net_get_ssid(char *buf, size_t size)
{
    Lock l;
    snprintf(buf, size, "%s", s_ssid);
}

bool net_save_credentials(const char *ssid, const char *pass)
{
    Lock l;
    if (storage_save_wifi(ssid, pass) != ESP_OK) {
        return false;
    }
    snprintf(s_ssid, sizeof(s_ssid), "%s", ssid);
    snprintf(s_pass, sizeof(s_pass), "%s", pass);
    ESP_LOGI(TAG, "Мережу Wi-Fi «%s» збережено", ssid);
    return true;
}

bool net_clear_credentials()
{
    Lock l;
    s_ssid[0] = '\0';
    s_pass[0] = '\0';
    return storage_clear_wifi() == ESP_OK;
}

void net_request_ap(bool on)
{
    s_ap_req = on ? 1 : -1;
}

bool net_ap_active()
{
    return s_ap_on;
}

uint32_t net_ap_left_s()
{
    if (!s_ap_on) {
        return 0;
    }
    uint32_t elapsed = millis() - s_ap_start_ms;
    return elapsed >= cfg::kApTimeoutMs ? 0 : (cfg::kApTimeoutMs - elapsed) / 1000;
}

int net_ap_clients()
{
    return s_ap_on ? WiFi.softAPgetStationNum() : 0;
}

void net_ap_ssid(char *buf, size_t size)
{
    snprintf(buf, size, "%s", s_ap_ssid);
}

void net_ap_password(char *buf, size_t size)
{
    Lock l;
    snprintf(buf, size, "%s", s_ap_pass);
}

bool net_ap_set_password(const char *pw)
{
    size_t len = strlen(pw);
    if (len < cfg::kWifiPassMinLen || len > cfg::kWifiPassMaxLen - 1) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (pw[i] < 0x20 || pw[i] > 0x7E) {
            return false;
        }
    }
    Lock l;
    if (storage_save_ap_pass(pw) != ESP_OK) {
        return false;
    }
    snprintf(s_ap_pass, sizeof(s_ap_pass), "%s", pw);
    ESP_LOGI(TAG, "Пароль точки доступу змінено (діятиме з наступного ввімкнення)");
    return true;
}

void net_ap_reset_password()
{
    Lock l;
    storage_clear_ap_pass();
    load_ap_password();
    ESP_LOGI(TAG, "Пароль точки доступу повернуто до стандартного (діятиме з наступного ввімкнення)");
}

void net_json_escape(char *dst, size_t size, const char *src)
{
    size_t o = 0;
    for (const char *p = src; *p && o + 7 < size; p++) {
        unsigned char c = static_cast<unsigned char>(*p);
        if (c == '"' || c == '\\') {
            dst[o++] = '\\';
            dst[o++] = static_cast<char>(c);
        } else if (c < 0x20) {
            o += snprintf(dst + o, size - o, "\\u%04x", c);
        } else {
            dst[o++] = static_cast<char>(c);
        }
    }
    dst[o] = '\0';
}

int net_scan(NetScanCb cb, void *ctx)
{
    Lock l;
    int n = WiFi.scanNetworks(false, false);
    if (n < 0) {
        WiFi.scanDelete();
        return -1;
    }
    int shown = 0;
    // Результати вже відсортовані за силою сигналу; прибираємо повтори однієї мережі і приховані
    for (int i = 0; i < n && shown < cfg::kScanMaxNetworks; i++) {
        String name = WiFi.SSID(i);
        if (name.length() == 0) {
            continue;
        }
        bool dup = false;
        for (int j = 0; j < i; j++) {
            if (WiFi.SSID(j) == name) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        if (!cb(name.c_str(), static_cast<int>(WiFi.RSSI(i)), WiFi.encryptionType(i) != WIFI_AUTH_OPEN, ctx)) {
            break;
        }
        shown++;
    }
    WiFi.scanDelete();
    return shown;
}

namespace {
struct JsonCtx {
    char *buf;
    size_t size;
    size_t o;
    int count;
};
} // namespace

bool net_scan_json(char *buf, size_t size)
{
    JsonCtx c = {buf, size, (size_t)snprintf(buf, size, "["), 0};
    int n = net_scan(
        [](const char *ssid, int rssi, bool locked, void *p) -> bool {
            JsonCtx &c = *static_cast<JsonCtx *>(p);
            char esc[cfg::kSsidMaxLen * 6 + 1];
            net_json_escape(esc, sizeof(esc), ssid);
            int w = snprintf(c.buf + c.o, c.size - c.o, "%s{\"s\":\"%s\",\"r\":%d,\"l\":%d}", c.count ? "," : "",
                             esc, rssi, locked ? 1 : 0);
            if (w < 0 || c.o + w + 2 >= c.size) {
                c.buf[c.o] = '\0';   // запис не вліз — обрізаємо до попереднього
                return false;
            }
            c.o += w;
            c.count++;
            return true;
        },
        &c);
    if (n < 0) {
        return false;
    }
    snprintf(buf + c.o, size - c.o, "]");
    return true;
}
