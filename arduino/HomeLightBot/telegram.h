// Сповіщення та команди Telegram (esp_http_client + cJSON)
#pragma once

#include <cstddef>
#include <cstdint>

enum class TgEventType : uint8_t {
    PowerOff,      // 🔴 СВІТЛО ВИМКНУЛИ
    PowerOn,       // 🟢 СВІТЛО З'ЯВИЛОСЯ + тривалість
    BatteryDead,   // 🟢 СВІТЛО З'ЯВИЛОСЯ + акумулятор розрядився
    Startup,       // ⚡ HomeLightBot активовано
    Reminder,      // ⏰ за графіком світло відключать через N хв
    SchedDaily,    // 📅 графік на сьогодні (щодня о 08:00)
    SchedUpdate,   // 🔄 графік оновлено / 🆕 опубліковано графік на завтра
    DstChange,     // ☀️/❄️ автоматичний перехід на літній/зимовий час
    NtpLost,       // ⚠️ тиждень немає синхронізації часу з NTP
    LowMemory,     // ⚠️ проблеми з пам'яттю: зайнято X з Y
    SchedLost,     // ⚠️ тиждень не вдається завантажити графік ДТЕК для заданої черги
    CfLost,        // ⚠️ Telegram працює, а пінг бота Cloudflare — ні
    CfRestored,    // ✅ пінг бота Cloudflare відновився (після CfLost)
    LoginFail,     // 🚨 невдалі спроби входу у веб-інтерфейс
    EmergOn,       // 🚨/⚡ ДТЕК запровадив аварійні / екстрені відключення (sched_flags — який вид)
    EmergOff,      // ✅ ДТЕК скасував аварійні / екстрені відключення
    OtaScheduled,  // 🗓 заплановано оновлення прошивки (sched_start — коли)
    OtaCancel,     // ❎ заплановане оновлення скасовано
    OtaStart,      // 🔄 оновлення почалося: бот на паузі, плата перезапускається
    OtaDone,       // ✅/⚠️ після перезапуску: sched_flags 1 — успішно; sched_possible — зняти паузу
};

struct TgEvent {
    TgEventType type;
    bool startup_power_on;  // для Startup: стан мережі під час запуску
    bool was_unpowered;     // BatteryDead: плата була без живлення (а не просто перезапустилася)
    uint8_t sent_mask;      // біт 0 — chat_id, біт 1 — group_id (щоб не дублювати при повторі)
    int64_t ts;             // Unix-час події (0 — невідомо)
    int64_t mono_us;        // esp_timer події
    int64_t off_ts;         // початок стану, що закінчився: PowerOn/BatteryDead — відключення, PowerOff — поява світла
    int64_t off_mono_us;    // те саме за esp_timer, -1 — не в цьому завантаженні
    int64_t lost_boot_mono_us;  // PowerOn: початок відключення втрачено, відомий лише запуск (-1 — ні)
    int64_t lost_boot_ts;       // PowerOn: Unix-час того запуску (0 — невідомо)
    int64_t sched_start;    // Reminder: початок відключення; SchedDaily/SchedUpdate: північ дня події
    int64_t sched_end;      // для Reminder: кінець (0 — невідомо)
    bool sched_possible;    // для Reminder: можливе (не гарантоване) відключення
    uint8_t sched_flags;    // для SchedUpdate: SchedChange* (див. schedule.h)
    char sched_group[8];    // для Reminder: черга
    bool dst_summer;        // для DstChange: true — перехід на літній час, false — на зимовий
    // NtpLost / SchedLost / CfLost / CfRestored: ntp_last_ts — останній успіх (0 — невідомо),
    // ntp_elapsed_s — скільки без нього. LowMemory: розміри в байтах.
    int64_t ntp_last_ts;
    int64_t ntp_elapsed_s;
    uint32_t mem_used;
    uint32_t mem_total;
    uint32_t mem_block;
    uint32_t mem_min;
    char ip[16];            // LoginFail: IP пристрою, з якого вводили пароль
    bool owner_only;   // лише власнику (оновлення прошивки, коли бот уже на паузі)
};

enum class TgTestResult : int { None = 0, Pending = 1, Ok = 2, Fail = 3 };

void telegram_init();                 // черга (до power_monitor_start)
void telegram_start();                // задача
bool telegram_post(const TgEvent &ev);
void telegram_request_test();
TgTestResult telegram_test_result();
// Перевірка зв'язку без повідомлень у чат (токен, власник, група)
void telegram_request_check();
// Звільнити ~35 КБ перед іншим TLS-з'єднанням. Викликати, тримаючи g_tls_mutex
void telegram_close_idle();
TgTestResult telegram_check_result(char *text, size_t size);
void telegram_notify_settings_changed();

// Пауза: сповіщення не надсилаються. 0 — немає паузи, INT64_MAX — поки власник не зніме
int64_t telegram_pause_until();
bool telegram_paused();   // пауза діє зараз
bool telegram_stats_frozen();   // пауза власника (планові роботи): відключення не рахуємо; оновлення — рахуємо
// Пауза на час оновлення прошивки (без повідомлення). false — бот уже був на паузі
bool telegram_pause_for_update(int64_t until);
bool telegram_idle();     // черга сповіщень порожня
void telegram_request_resume();   // зняти паузу (Serial Monitor)
