// Пошук у графіку відключень і рядок ⏳ для повідомлень.
// Без ESP-IDF: графік і поточний час — параметрами, перевіряється на комп'ютері (arduino/tests)
#pragma once

#include <cstddef>
#include <cstdint>

constexpr int kSchedHalves = 48;
constexpr int kSchedDays = 3;
constexpr int64_t kSchedHalfSec = 1800;
constexpr int64_t kSchedTolSec = 15 * 60;   // допуск: вимикають не секунда в секунду
constexpr size_t kSchedGroupLen = 8;        // "6.1" + запас

// Біти: ДТЕК оголосив (банер або Telegram-канал) аварійні / екстрені відключення
constexpr uint8_t kSchedEmergAvar = 1;
constexpr uint8_t kSchedEmergExtra = 2;

// Стан півгодини
enum : uint8_t { kSlotOn = 0, kSlotOff = 1, kSlotMaybe = 2, kSlotNone = 0xFF };

struct SchedDay {
    int64_t midnight;          // Unix-час початку доби (ключ дня в дзеркалі), 0 — дня немає
    uint8_t half[kSchedHalves];
};

enum class SchedKind : uint8_t {
    NoGroup,     // черга не задана — рядок у сповіщення не додаємо
    Unknown,     // немає графіка на цей день або невідомий час
    Planned,     // за графіком світла нема
    Possible,    // за графіком можливе відключення
    Unplanned,   // за графіком світло мало бути
};

struct SchedVerdict {
    SchedKind kind;
    int64_t until_ts;   // коли за графіком мало з'явитися світло (0 — невідомо)
    int64_t from_ts;    // початок блоку відключення за графіком (0 — невідомо)
    int64_t known_ts;   // якщо until_ts = 0: до якого часу графік відомий (0 — невідомо)
    char group[kSchedGroupLen];
};

// days — масив із kSchedDays днів
int64_t sched_midnight(int64_t ts, int day_offset);
uint8_t sched_slot_at(const SchedDay *days, int64_t ts);
int64_t sched_slot_start(int64_t ts);
inline bool sched_is_off(uint8_t s) { return s == kSlotOff || s == kSlotMaybe; }
// Кінець блоку відключення, що містить ts: початок першої півгодини зі світлом; 0 — невідомо.
// known — до якого часу графік відомий, якщо кінець невідомий.
int64_t sched_block_end(const SchedDay *days, int64_t ts, int64_t *known = nullptr);
int64_t sched_block_start(const SchedDay *days, int64_t ts);
// Проміжки без світла: "04:00–08:00, 17:00–19:00 (можливо)"; "" — відключень немає.
// old — графік до зміни (nullptr — не порівнювати): проміжки, яких у ньому не було, — у <b>…</b>.
void sched_day_text(const uint8_t *half, const uint8_t *old, char *buf, size_t size, int *off_min = nullptr);
// Проміжки з old, від яких у новому графіку нічого не лишилося; "" — таких немає
void sched_removed_text(const uint8_t *half, const uint8_t *old, char *buf, size_t size);
// Чи було відключення о ts за графіком (групу заповнює той, хто викликав)
SchedVerdict sched_classify(const SchedDay *days, int64_t ts);
// Останній проміжок без світла, що закінчився після after і не пізніше now; 0 — такого немає
int64_t sched_ended_block(const SchedDay *days, int64_t after, int64_t now);

// Скільки днів за календарем від a до b (0 — той самий день)
int sched_day_diff(int64_t a, int64_t b);
// "13:01" — сьогодні; "23:40 учора"; "13:01 27.12"; "" — час невідомий
void sched_clock_text(int64_t ts, int64_t now, char *buf, size_t size);

// Рядок ⏳ на момент now
struct SchedHintIn {
    bool power_on;
    int64_t off_ts;         // початок поточного відключення (0 — невідомо)
    int64_t now;
    uint8_t emerg;          // біти kSchedEmerg*
    bool has_group;
    const SchedDay *days;
};
bool sched_hint(const SchedHintIn &in, char *buf, size_t size);   // false — рядка немає
// «⏳ Орієнтовний час відключення: 13:00–22:00 (за графіком)»; until 0 — кінець невідомий
void sched_window_text(int64_t from, int64_t until, bool possible, char *buf, size_t size);
