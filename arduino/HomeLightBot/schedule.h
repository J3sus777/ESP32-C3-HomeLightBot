// Графік відключень ДТЕК (дзеркало outage-data-ua) для черги користувача
#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

constexpr size_t kSchedGroupLen = 8;   // "6.1" + запас
constexpr size_t kSchedAttentionLen = 400;   // банер ДТЕК (UTF-8)
constexpr size_t kSchedRegionLen = 16;       // "kyiv-region"
// Біти: ДТЕК оголосив (банер або Telegram-канал) аварійні / екстрені відключення
constexpr uint8_t kSchedEmergAvar = 1;
constexpr uint8_t kSchedEmergExtra = 2;
// Уточнення для сповіщень (разом із видом у TgEvent::sched_flags)
constexpr uint8_t kSchedEmergOngoing = 0x40;   // тривають: новий пост ДТЕК про район користувача
constexpr uint8_t kSchedEmergExpired = 0x80;   // скасування не було, але ДТЕК давно не підтверджував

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

enum class SchedState : uint8_t { NoGroup, Loading, Ok, Error };

struct SchedInfo {
    SchedState state;
    char region[kSchedRegionLen];   // "" — синхронізацію з графіками вимкнено
    char group[kSchedGroupLen];
    int64_t fetched_ts;     // коли графік востаннє завантажено (0 — ще ні)
    char src_update[20];    // коли ДТЕК оновив графік (за даними дзеркала)
    char error[64];         // остання помилка завантаження
};

// Прапорці SchedUpdate
constexpr uint8_t kSchedChangeToday = 1;          // змінився графік на сьогодні
constexpr uint8_t kSchedChangeTomorrow = 2;       // змінився графік на завтра
constexpr uint8_t kSchedNewTomorrow = 4;          // опубліковано графік на завтра

void schedule_init();    // черга і збережений графік з NVS — до старту мережі
void schedule_start();   // задача завантаження графіка (також перевірки раз на 10 с і пінг Cloudflare)
void schedule_wake();    // розбудити задачу зараз (без примусового оновлення графіка)

// Розташування: "kyiv" / "kyiv-region"; "" або "off" — вимкнути синхронізацію
bool schedule_region_valid(const char *region);
const char *schedule_region_name(const char *region);   // "Київ" / "Київська область"
esp_err_t schedule_set_region(const char *region);
// Район Київської області для постів каналу ДТЕК: 1…7 (dtek_district_name), 0 — не вибрано
uint8_t schedule_district();
esp_err_t schedule_set_district(int n);
// Найбільший номер черги в розташуванні (6 або 60) і чи є підчерга .2
int schedule_group_max(const char *region);
bool schedule_group_valid(const char *group);   // для поточного розташування
// Зміна черги: старий графік видаляється, новий завантажується одразу.
esp_err_t schedule_set_group(const char *group);
void schedule_get_info(SchedInfo *out);
// Перевірка зв'язку з дзеркалом: завантажити графік зараз.
// Результат: 0 — не просили, 1 — триває, 2 — успіх, 3 — помилка; text — пояснення.
void schedule_request_check();
int schedule_check_result(char *text, size_t size);

// Службові сповіщення (автоматично або командами *_test у Serial Monitor)
void schedule_post_dst_event(bool summer);
void schedule_post_ntp_event(int64_t elapsed_s, int64_t last_ts);
void schedule_post_mem_event();
void schedule_post_sched_lost_event(int64_t elapsed_s, int64_t last_ok_ts);

// Банер і канал ДТЕК: які надзвичайні відключення оголошено (біти kSchedEmerg*) і його текст
uint8_t schedule_emergency();
void schedule_attention(char *buf, size_t size);
// Текст оголошення про відключення виду kind: пост каналу або банер; повертає номер поста (0 — банер)
uint32_t schedule_emerg_text(uint8_t kind, char *buf, size_t size);
// Канал ДТЕК: коли востаннє прочитано (0 — ще ні) і остання помилка ("" — немає)
int64_t schedule_channel_info(char *err, size_t size);
// Тестове сповіщення: kind — kSchedEmergAvar / kSchedEmergExtra, on — запроваджено / скасовано
void schedule_post_emerg_event(uint8_t kind, bool on, bool test);

// Чи було відключення о ts за графіком (допуск cfg::kSchedToleranceSec)
SchedVerdict schedule_classify(int64_t ts);

enum class RestoreKind : uint8_t {
    None,      // черга не задана або відключення було не за графіком і світло дали поза графіком
    Unknown,   // графіка на цей час немає
    OnTime,    // світло з'явилося за графіком (у межах допуску)
    Late,      // пізніше за графік на diff_s
    Early,     // раніше за графік на diff_s
};

struct RestoreVerdict {
    RestoreKind kind;
    int64_t sched_end;   // коли за графіком мало з'явитися світло
    int64_t diff_s;      // запізнення або випередження, с
    char group[kSchedGroupLen];
};

// Чи з'явилося світло о on_ts за графіком; off_ts — початок відключення (0 — невідомо)
RestoreVerdict schedule_classify_restore(int64_t off_ts, int64_t on_ts);

// Відключення дня (0 — сьогодні, 1 — завтра): "04:00–08:30, …". false — графіка немає.
// off_min — скільки хвилин без світла за день (0 — відключень немає)
bool schedule_day_text(int day_offset, char *buf, size_t size, int *off_min = nullptr);
// Те саме до останньої зміни графіка — для «Було: …»; false — не змінювався
bool schedule_old_day_text(int day_offset, char *buf, size_t size);
// Чи має за графіком не бути світла в момент ts; until — до якого часу (0 — невідомо)
bool schedule_in_off_block(int64_t ts, int64_t *until);
// Наступне відключення після ts (поточне пропускається); end = 0 — кінець невідомий.
bool schedule_next_off(int64_t ts, int64_t *start, int64_t *end, bool *possible = nullptr);
