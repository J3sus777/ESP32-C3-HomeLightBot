#include "ota.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "esp_image_format.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hlb_log.h"

#include "config.h"
#include "schedule.h"
#include "storage.h"
#include "telegram.h"
#include "time_sync.h"

static const char *TAG = "ota";

// Мітка прошивки: за нею в завантаженому файлі визначаємо версію і що це саме HomeLightBot
static const char kMarker[] __attribute__((used)) = "HLBFW|" HLB_FW_VERSION "|" __DATE__ " " __TIME__ "|";
static const char kPrefix[6] = {'H', 'L', 'B', 'F', 'W', '|'};

// Ключі NVS
static constexpr const char *kKeySched = "ota_sched";   // i64: коли оновити
static constexpr const char *kKeyStaged = "ota_ver";    // str: версія завантаженої прошивки
static constexpr const char *kKeyFrom = "ota_from";     // str: версія до оновлення
static constexpr const char *kKeyTo = "ota_to";
static constexpr const char *kKeyPart = "ota_part";     // str: розділ, з якого має запуститися нова
static constexpr const char *kKeyPend = "ota_pend";     // i64: 1 — перезапуск після оновлення
static constexpr const char *kKeyPause = "ota_pause";   // i64: 1 — паузу поставило оновлення

static SemaphoreHandle_t s_mtx;
static char s_running[kOtaVerLen];
static char s_staged[kOtaVerLen];
static char s_from[kOtaVerLen];
static char s_to[kOtaVerLen];
static int64_t s_sched_ts = 0;
static uint32_t s_flash_used = 0;   // рахуємо один раз після запуску
static uint32_t s_flash_total = 0;
static std::atomic<bool> s_busy{false};
static std::atomic<bool> s_apply_req{false};
static bool s_verify = false;       // нова прошивка ще не підтверджена (відкат можливий)
static bool s_verify_paused = false;

// Нову прошивку підтверджуємо самі через kOtaVerifySec; перезапуск раніше — відкат
extern "C" bool verifyRollbackLater() { return true; }

// Завантаження (лише HTTP-задача)
static esp_ota_handle_t s_handle = 0;
static const esp_partition_t *s_part = nullptr;
static int s_match = 0;
static bool s_capturing = false;
static char s_cap[64];
static size_t s_cap_len = 0;
static int s_bars = 0;
static char s_found[kOtaVerLen];

namespace {
class Lock {
public:
    Lock() { xSemaphoreTake(s_mtx, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(s_mtx); }
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
};
} // namespace

// "2.0.0|Dec 18 2026 23:01:05" -> "2.0.0"; false — не мітка
static bool fmt_marker(const char *fields, char *out, size_t size)
{
    const char *bar = strchr(fields, '|');
    if (!bar || bar == fields || bar - fields > 16) {
        return false;
    }
    for (const char *p = fields; p < bar; p++) {
        if (!((*p >= '0' && *p <= '9') || *p == '.')) {
            return false;
        }
    }
    static const char *const kMon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    char mon[4] = "";
    int day = 0;
    int year = 0;
    int hh = 0;
    int mm = 0;
    if (sscanf(bar + 1, "%3s %d %d %d:%d", mon, &day, &year, &hh, &mm) != 5) {
        return false;
    }
    int m = 0;
    for (int i = 0; i < 12; i++) {
        if (!strcmp(mon, kMon[i])) {
            m = i + 1;
        }
    }
    if (!m || day < 1 || day > 31 || year < 2020) {
        return false;
    }
    (void)hh;
    (void)mm;
    snprintf(out, size, "%.*s", static_cast<int>(bar - fields), fields);   // версія
    return true;
}

// "2.0.0 (a1b2c3d4)": версія + початок SHA-256 образу — різний для кожної збірки
static void add_hash(const esp_partition_t *part, char *ver, size_t size)
{
    uint8_t sha[32];
    if (part && esp_partition_get_sha256(part, sha) == ESP_OK) {
        size_t n = strlen(ver);
        snprintf(ver + n, size - n, " (%02x%02x%02x%02x)", sha[0], sha[1], sha[2], sha[3]);
    }
}

// Пошук мітки в потоці байтів прошивки
static void scan(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n && !s_found[0]; i++) {
        char c = static_cast<char>(p[i]);
        if (s_capturing) {
            if (c == '|' && ++s_bars == 2) {
                s_cap[s_cap_len] = '\0';
                if (!fmt_marker(s_cap, s_found, sizeof(s_found))) {
                    s_found[0] = '\0';
                }
                s_capturing = false;
                continue;
            }
            if (c < 0x20 || c > 0x7E || s_cap_len + 1 >= sizeof(s_cap)) {
                s_capturing = false;   // не мітка (наприклад, сам шаблон пошуку)
                continue;
            }
            s_cap[s_cap_len++] = c;
            continue;
        }
        if (c == kPrefix[s_match]) {
            if (++s_match == static_cast<int>(sizeof(kPrefix))) {
                s_match = 0;
                s_capturing = true;
                s_cap_len = 0;
                s_bars = 0;
            }
        } else {
            s_match = c == kPrefix[0] ? 1 : 0;
        }
    }
}

static void post(TgEventType type, bool flag_a, bool flag_b)
{
    TgEvent ev = {};
    ev.type = type;
    ev.lost_boot_mono_us = -1;
    ev.ts = time(nullptr);
    ev.mono_us = esp_timer_get_time();
    ev.off_mono_us = -1;
    ev.sched_flags = flag_a ? 1 : 0;   // OtaDone: 1 — успішно
    ev.sched_possible = flag_b;        // OtaDone: зняти паузу, поставлену оновленням
    // Бот уже стояв на паузі — хід оновлення бачить лише власник
    ev.owner_only = type == TgEventType::OtaDone ? !flag_b : telegram_paused();
    {
        Lock l;
        ev.sched_start = s_sched_ts;   // OtaScheduled: коли
    }
    telegram_post(ev);
}

static void clear_schedule()
{
    {
        Lock l;
        s_sched_ts = 0;
        s_staged[0] = '\0';
    }
    storage_erase(kKeySched);
    storage_erase(kKeyStaged);
}

void ota_init()
{
    s_mtx = xSemaphoreCreateMutex();
    configASSERT(s_mtx);
    if (!fmt_marker(kMarker + sizeof(kPrefix), s_running, sizeof(s_running))) {
        snprintf(s_running, sizeof(s_running), "%s", HLB_FW_VERSION);
    }
    const esp_partition_t *run = esp_ota_get_running_partition();
    add_hash(run, s_running, sizeof(s_running));
    if (run) {
        const esp_partition_pos_t pos = {run->address, run->size};
        static esp_image_metadata_t meta;   // не на стеку
        s_flash_total = run->size;
        s_flash_used = esp_image_get_metadata(&pos, &meta) == ESP_OK ? meta.image_len : 0;
    }
    esp_ota_img_states_t st;
    s_verify = run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
    ESP_LOGI(TAG, "Прошивка %s, розділ %s%s", s_running, run ? run->label : "?",
             s_verify ? " (нова — перевірка стабільності)" : "");

    // Заплановане оновлення: прошивка вже лежить у сусідньому розділі
    int64_t sched = 0;
    storage_get_i64(kKeySched, &sched);
    char staged[kOtaVerLen];
    storage_get_str(kKeyStaged, staged, sizeof(staged));
    const esp_partition_t *next = esp_ota_get_next_update_partition(nullptr);
    esp_app_desc_t desc;
    if (sched > 0 && staged[0] && next && esp_ota_get_partition_description(next, &desc) == ESP_OK) {
        Lock l;
        s_sched_ts = sched;
        snprintf(s_staged, sizeof(s_staged), "%s", staged);
        snprintf(s_from, sizeof(s_from), "%s", s_running);
        snprintf(s_to, sizeof(s_to), "%s", staged);
        ESP_LOGI(TAG, "Заплановано оновлення до %s", staged);
    } else if (sched > 0) {
        clear_schedule();
    }

    // Перезапуск після оновлення: чи запустилася нова прошивка
    int64_t pend = 0;
    storage_get_i64(kKeyPend, &pend);
    if (pend) {
        char part[20];
        int64_t paused = 0;
        storage_get_str(kKeyPart, part, sizeof(part));
        storage_get_i64(kKeyPause, &paused);
        bool ok = run && !strcmp(run->label, part);
        {
            Lock l;
            storage_get_str(kKeyFrom, s_from, sizeof(s_from));
            snprintf(s_to, sizeof(s_to), "%s", s_running);   // при невдачі — це попередня прошивка
        }
        if (ok && s_verify) {
            s_verify_paused = paused != 0;   // «успішно» — після перевірки стабільності (ota_poll)
            ESP_LOGW(TAG, "Нова прошивка запустилася, перевірка %u с", (unsigned)cfg::kOtaVerifySec);
        } else {
            ESP_LOGW(TAG, "Оновлення %s: %s", ok ? "пройшло" : "не вдалося (відкат)", s_running);
            storage_erase(kKeyPend);
            storage_erase(kKeyPart);
            storage_erase(kKeyPause);
            post(TgEventType::OtaDone, ok, paused != 0);
        }
    }
}

// Нова прошивка пропрацювала kOtaVerifySec без перезапуску — підтверджуємо її
static void verify_poll()
{
    if (!s_verify || esp_timer_get_time() < static_cast<int64_t>(cfg::kOtaVerifySec) * 1000000) {
        return;
    }
    s_verify = false;
    esp_ota_mark_app_valid_cancel_rollback();
    int64_t pend = 0;
    storage_get_i64(kKeyPend, &pend);
    ESP_LOGW(TAG, "Нову прошивку підтверджено — відкат вимкнено");
    if (pend) {
        storage_erase(kKeyPend);
        storage_erase(kKeyPart);
        storage_erase(kKeyPause);
        post(TgEventType::OtaDone, true, s_verify_paused);
    }
}

void ota_flash_usage(uint32_t *used, uint32_t *total)
{
    *used = s_flash_used;
    *total = s_flash_total;
}

void ota_get_info(OtaInfo *out)
{
    memset(out, 0, sizeof(*out));
    const esp_partition_t *next = esp_ota_get_next_update_partition(nullptr);
    const esp_partition_t *run = esp_ota_get_running_partition();
    out->supported = next && run && next != run;
    out->max_size = out->supported ? next->size : 0;
    out->busy = s_busy.load();
    Lock l;
    snprintf(out->running, sizeof(out->running), "%s", s_running);
    snprintf(out->staged, sizeof(out->staged), "%s", s_staged);
    out->sched_ts = s_sched_ts;
}

esp_err_t ota_begin(size_t size, char *err, size_t err_size)
{
    if (s_busy.exchange(true)) {
        snprintf(err, err_size, "Оновлення вже триває");
        return ESP_ERR_INVALID_STATE;
    }
    if (s_verify) {
        s_busy = false;
        snprintf(err, err_size, "Нова прошивка ще перевіряється (до %u с після запуску) — спробуйте за хвилину",
                 (unsigned)cfg::kOtaVerifySec);
        return ESP_ERR_INVALID_STATE;
    }
    s_part = esp_ota_get_next_update_partition(nullptr);
    if (!s_part || s_part == esp_ota_get_running_partition()) {
        s_busy = false;
        snprintf(err, err_size, "Схема розділів без місця для оновлення — прошийте плату через USB зі схемою min_spiffs");
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (size == 0 || size > s_part->size) {
        s_busy = false;
        snprintf(err, err_size, "Файл завеликий: %u Б, максимум %u Б", (unsigned)size, (unsigned)s_part->size);
        return ESP_ERR_INVALID_SIZE;
    }
    if (s_sched_ts) {
        clear_schedule();   // нова прошивка замінює заплановану
    }
    esp_err_t e = esp_ota_begin(s_part, size, &s_handle);
    if (e != ESP_OK) {
        s_busy = false;
        snprintf(err, err_size, "Не вдалося підготувати пам'ять: %s", esp_err_to_name(e));
        return e;
    }
    s_match = 0;
    s_capturing = false;
    s_found[0] = '\0';
    ESP_LOGW(TAG, "Завантаження прошивки (%u Б) у розділ %s", (unsigned)size, s_part->label);
    return ESP_OK;
}

esp_err_t ota_write(const void *data, size_t len, char *err, size_t err_size)
{
    scan(static_cast<const uint8_t *>(data), len);
    esp_err_t e = esp_ota_write(s_handle, data, len);
    if (e != ESP_OK) {
        snprintf(err, err_size, "Помилка запису: %s", esp_err_to_name(e));
    }
    return e;
}

void ota_abort()
{
    if (s_handle) {
        esp_ota_abort(s_handle);
        s_handle = 0;
    }
    s_busy = false;
}

esp_err_t ota_finish(int64_t when_ts, char *err, size_t err_size)
{
    esp_err_t e = esp_ota_end(s_handle);   // перевіряє цілісність образу
    s_handle = 0;
    if (e != ESP_OK) {
        s_busy = false;
        snprintf(err, err_size, "Файл пошкоджений або не для ESP32-C3 (%s)", esp_err_to_name(e));
        return e;
    }
    if (!s_found[0]) {
        s_busy = false;
        snprintf(err, err_size, "Це не прошивка HomeLightBot (немає мітки версії)");
        return ESP_ERR_INVALID_ARG;
    }
    add_hash(s_part, s_found, sizeof(s_found));
    {
        Lock l;
        snprintf(s_staged, sizeof(s_staged), "%s", s_found);
        snprintf(s_from, sizeof(s_from), "%s", s_running);
        snprintf(s_to, sizeof(s_to), "%s", s_found);
        s_sched_ts = when_ts;
    }
    storage_set_str(kKeyStaged, s_found);
    ESP_LOGW(TAG, "Прошивку %s завантажено", s_found);
    if (when_ts > 0) {
        storage_set_i64(kKeySched, when_ts);
        s_busy = false;
        post(TgEventType::OtaScheduled, false, false);
    } else {
        s_apply_req = true;   // застосує задача sched (після відповіді браузеру)
        schedule_wake();
    }
    return ESP_OK;
}

esp_err_t ota_cancel_scheduled()
{
    if (!s_sched_ts) {
        return ESP_ERR_NOT_FOUND;
    }
    clear_schedule();
    ESP_LOGW(TAG, "Заплановане оновлення скасовано");
    post(TgEventType::OtaCancel, false, false);
    return ESP_OK;
}

esp_err_t ota_apply_now()
{
    if (!s_staged[0] || s_busy.exchange(true)) {
        return ESP_ERR_INVALID_STATE;
    }
    s_apply_req = true;
    schedule_wake();
    return ESP_OK;
}

// Пауза, попередження, перемикання розділу і перезапуск
static void apply()
{
    const esp_partition_t *next = esp_ota_get_next_update_partition(nullptr);
    esp_app_desc_t desc;
    if (!next || esp_ota_get_partition_description(next, &desc) != ESP_OK) {
        ESP_LOGE(TAG, "Завантаженої прошивки немає або вона пошкоджена");
        clear_schedule();
        s_busy = false;
        return;
    }
    char from[kOtaVerLen];
    char to[kOtaVerLen];
    {
        Lock l;
        snprintf(from, sizeof(from), "%s", s_running);
        snprintf(to, sizeof(to), "%s", s_staged);
        snprintf(s_from, sizeof(s_from), "%s", from);
        snprintf(s_to, sizeof(s_to), "%s", to);
    }
    storage_set_str(kKeyFrom, from);
    storage_set_str(kKeyTo, to);
    storage_set_str(kKeyPart, next->label);
    post(TgEventType::OtaStart, false, false);
    int64_t until = time_is_synced() ? static_cast<int64_t>(time(nullptr)) + cfg::kOtaPauseSec : INT64_MAX;
    bool paused = telegram_pause_for_update(until);
    storage_set_i64(kKeyPause, paused ? 1 : 0);
    esp_err_t e = esp_ota_set_boot_partition(next);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "Не вдалося вибрати нову прошивку: %s", esp_err_to_name(e));
        storage_erase(kKeyPause);
        clear_schedule();
        s_busy = false;
        return;
    }
    storage_set_i64(kKeyPend, 1);
    clear_schedule();
    ESP_LOGW(TAG, "Оновлення %s -> %s: перезапуск після сповіщення", from, to);
    // Даємо Telegram надіслати «Оновлення прошивки…»
    int64_t deadline = esp_timer_get_time() / 1000 + cfg::kOtaNotifyWaitMs;
    vTaskDelay(pdMS_TO_TICKS(500));
    while (!telegram_idle() && esp_timer_get_time() / 1000 < deadline) {
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

void ota_poll()
{
    verify_poll();
    bool due = false;
    {
        Lock l;
        due = s_sched_ts > 0 && time_is_synced() && static_cast<int64_t>(time(nullptr)) >= s_sched_ts;
    }
    if (due) {
        if (s_busy.exchange(true)) {
            return;   // саме йде завантаження нової прошивки
        }
        ESP_LOGW(TAG, "Настав час запланованого оновлення");
        apply();
        return;
    }
    if (s_apply_req.exchange(false)) {
        apply();
    }
}

void ota_versions(char *from, char *to, size_t size)
{
    Lock l;
    snprintf(from, size, "%s", s_from);
    snprintf(to, size, "%s", s_to);
}
