// Симулятор плати: справжні модулі прошивки, підставні ESP-IDF, час, Wi-Fi, NVS і Telegram.
// Кожне ввімкнення плати — окремий процес (fork), тож після «перезапуску» живе лише NVS.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct SimOut {
    int64_t t;
    char method[24];
    char chat[24];
    char text[2100];
    char body[3200];   // JSON повністю
};

struct SimUpd {
    int64_t id, t;
    char json[12000];
};

struct SimNvs {
    char key[16];
    uint32_t len;
    uint8_t data[1700];
};

struct World {
    int64_t now_us;          // справжній час
    int64_t boot_us;
    bool power, wifi, inet, ntp;
    bool dead;               // плата без живлення
    bool clock_ok;           // годинник плати знає час
    int64_t net_since_us;
    int reset_reason;
    size_t act;              // наступна дія сценарію
    int boots;
    bool btn;                // кнопку BOOT натиснуто
    int led_flips;           // скільки разів світлодіод змінив стан
    uint32_t led;
    int note[3];             // що сценарій помітив (плата — окремий процес)
    int errors;              // записи журналу рівня E
    char last_error[200];
    char sched[3][49];       // графік: день 0 — перший день сценарію; '+', '-', '?'; "" — немає
    int64_t day0;
    bool emergency;
    char group_status[16];   // getChatMember
    bool read_all;
    int nvs_fail;            // стільки наступних записів журналу не вдасться
    size_t out_n, upd_n, nvs_n;
    int64_t upd_id;
    size_t max_text, max_body, max_upd;
    SimOut out[400];
    SimUpd upd[300];
    SimNvs nvs[64];
};
extern World *W;

constexpr const char *kOwner = "1000";
constexpr const char *kGroup = "-100200";

void sim_reset(int64_t start_ts, const char *pin);   // новий світ: плата вимкнена, світло, Wi-Fi й інтернет є
void sim_at(int64_t ts, std::function<void()> fn);
void sim_run(int64_t until_ts);                      // плату вмикають на початку сценарію
void sim_boot();                                     // дія: ввімкнути плату (після sim_die)
void sim_die();                                      // дія: сів акумулятор
void sim_crash();                                    // дія: перезапуск без попередження
void sim_say(const char *chat, const char *text);
void sim_press(const char *chat, const char *data);
void sim_nvs_put(const char *key, const void *v, size_t len);
