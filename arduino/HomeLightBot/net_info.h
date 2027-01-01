// Wi-Fi: підключення до домашньої мережі, точка доступу для налаштування, homelightbot.local
#pragma once

#include <cstddef>
#include <cstdint>

void net_start();               // з setup(): підключення до збереженої мережі або точка доступу
void net_loop();                // з loop(): таймер точки доступу, повтори підключення, mDNS

void net_get_ip(char *buf, size_t size);   // "" якщо адреси немає
void net_get_mac(char *buf, size_t size);  // MAC-адреса Wi-Fi "AA:BB:CC:DD:EE:FF"
int net_get_rssi();             // 0 якщо немає з'єднання
bool net_has_credentials();
bool net_has_wifi_pass();                  // для збереженої мережі задано пароль
void net_get_ssid(char *buf, size_t size); // збережена мережа ("" — не задано)
bool net_save_credentials(const char *ssid, const char *pass);   // перезапуск робить той, хто викликав
bool net_clear_credentials();

// Точка доступу для налаштування (з паролем, вимикається сама за таймером)
void net_request_ap(bool on);   // безпечно з будь-якої задачі; виконується в net_loop()
bool net_ap_active();
uint32_t net_ap_left_s();       // скільки ще працюватиме (0 — вимкнена)
int net_ap_clients();
void net_ap_ssid(char *buf, size_t size);
void net_ap_password(char *buf, size_t size);
bool net_ap_set_password(const char *pw);   // 8–63 друковані символи ASCII
void net_ap_reset_password();   // повернути пароль за замовчуванням (cfg::kApPassword)

// Пошук мереж (блокує ~2–5 с): cb для кожної, сильніші першими; cb -> false зупиняє.
// Повертає кількість мереж або -1.
typedef bool (*NetScanCb)(const char *ssid, int rssi, bool locked, void *ctx);
int net_scan(NetScanCb cb, void *ctx);

// Пошук мереж: JSON-масив [{"s":"назва","r":-60,"l":1},...]; false — помилка
bool net_scan_json(char *buf, size_t size);

// Екранування рядка для JSON (лапки, зворотна коса, керівні символи)
void net_json_escape(char *dst, size_t size, const char *src);
