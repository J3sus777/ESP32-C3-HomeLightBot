#include "storage.h"

#include <cstring>

#include "hlb_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "storage";

// Ключі NVS (не довші за 15 символів)
static constexpr const char *kKeyToken = "token";
static constexpr const char *kKeyChat = "chat_id";
static constexpr const char *kKeyGroup = "group_id";
static constexpr const char *kKeyPwHash = "pw_hash";
static constexpr const char *kKeyPwSalt = "pw_salt";
static constexpr const char *kKeyPinHash = "pin_hash";
static constexpr const char *kKeyPinSalt = "pin_salt";
static constexpr const char *kKeyOutCnt = "outage_cnt";
static constexpr const char *kKeyOffTs = "off_ts";
static constexpr const char *kKeyOnTs = "on_ts";
static constexpr const char *kKeyUnsent = "unsent";
static constexpr const char *kKeyLog = "power_log";
static constexpr const char *kKeyAlive = "alive_ts";
static constexpr const char *kKeyOutFlag = "outage_flag";
static constexpr const char *kKeyLastOut = "last_out_s";
static constexpr const char *kKeySchedGrp = "sched_grp";
static constexpr const char *kKeySchedReg = "sched_reg";
static constexpr const char *kKeySchedData = "sched_data";
static constexpr const char *kKeySchedDaily = "sched_daily";
static constexpr const char *kKeyWifiSsid = "wifi_ssid";
static constexpr const char *kKeyWifiPass = "wifi_pass";
static constexpr const char *kKeyApPass = "ap_pass";
static constexpr const char *kKeyDst = "dst";
static constexpr const char *kKeyNtpOk = "ntp_ok";
static constexpr const char *kKeySchedOk = "sched_ok";
static constexpr const char *kKeyEmerg = "emerg";
static constexpr const char *kKeyEmergPost = "emerg_post";
static constexpr const char *kKeySchedDist = "sched_dist";
static constexpr const char *kKeyPause = "pause_until";
static constexpr const char *kKeyPingUrl = "ping_url";
static constexpr const char *kKeyPingKey = "ping_key";
static constexpr const char *kKeyPingInt = "ping_int";

static SemaphoreHandle_t s_mtx;

namespace {
// RAII-обгортка: м'ютекс + відкритий дескриптор NVS
class NvsSession {
public:
    explicit NvsSession(nvs_open_mode_t mode)
    {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        err_ = nvs_open(cfg::kNvsNamespace, mode, &h_);
    }
    ~NvsSession()
    {
        if (err_ == ESP_OK) {
            nvs_close(h_);
        }
        xSemaphoreGive(s_mtx);
    }
    esp_err_t err() const { return err_; }
    nvs_handle_t h() const { return h_; }
    NvsSession(const NvsSession &) = delete;
    NvsSession &operator=(const NvsSession &) = delete;

private:
    nvs_handle_t h_ = 0;
    esp_err_t err_;
};

void read_str(nvs_handle_t h, const char *key, char *buf, size_t size)
{
    size_t len = size;
    if (nvs_get_str(h, key, buf, &len) != ESP_OK) {
        buf[0] = '\0';
    }
}
} // namespace

esp_err_t storage_init()
{
    s_mtx = xSemaphoreCreateMutex();
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS пошкоджено або нова версія — очищення розділу");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    return err;
}

esp_err_t storage_load_telegram(TelegramSettings *out)
{
    memset(out, 0, sizeof(*out));
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    read_str(s.h(), kKeyToken, out->token, sizeof(out->token));
    read_str(s.h(), kKeyChat, out->chat_id, sizeof(out->chat_id));
    read_str(s.h(), kKeyGroup, out->group_id, sizeof(out->group_id));
    return ESP_OK;
}

esp_err_t storage_save_telegram(const TelegramSettings &in)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_str(s.h(), kKeyToken, in.token);
    if (err == ESP_OK) {
        err = nvs_set_str(s.h(), kKeyChat, in.chat_id);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(s.h(), kKeyGroup, in.group_id);
    }
    if (err == ESP_OK) {
        err = nvs_commit(s.h());
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Не вдалося зберегти налаштування Telegram: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t storage_clear_telegram()
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    nvs_erase_key(s.h(), kKeyToken);
    nvs_erase_key(s.h(), kKeyChat);
    nvs_erase_key(s.h(), kKeyGroup);
    return nvs_commit(s.h());
}

esp_err_t storage_load_stats(OutageStats *out)
{
    memset(out, 0, sizeof(*out));
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    nvs_get_u32(s.h(), kKeyOutCnt, &out->outage_cnt);
    nvs_get_i64(s.h(), kKeyOffTs, &out->off_ts);
    nvs_get_i64(s.h(), kKeyOnTs, &out->on_ts);
    nvs_get_u8(s.h(), kKeyOutFlag, &out->outage_flag);
    nvs_get_u32(s.h(), kKeyLastOut, &out->last_out_s);
    return ESP_OK;
}

esp_err_t storage_save_stats(const OutageStats &in)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_u32(s.h(), kKeyOutCnt, in.outage_cnt);
    if (err == ESP_OK) {
        err = nvs_set_i64(s.h(), kKeyOffTs, in.off_ts);
    }
    if (err == ESP_OK) {
        err = nvs_set_i64(s.h(), kKeyOnTs, in.on_ts);
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(s.h(), kKeyOutFlag, in.outage_flag);
    }
    if (err == ESP_OK) {
        err = nvs_set_u32(s.h(), kKeyLastOut, in.last_out_s);
    }
    if (err == ESP_OK) {
        err = nvs_commit(s.h());
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Не вдалося зберегти статистику: %s", esp_err_to_name(err));
    }
    return err;
}

size_t storage_load_unsent(OutageRec out[kUnsentMax])
{
    NvsSession s(NVS_READONLY);
    size_t len = kUnsentMax * sizeof(OutageRec);
    if (s.err() != ESP_OK || nvs_get_blob(s.h(), kKeyUnsent, out, &len) != ESP_OK) {
        return 0;
    }
    return len / sizeof(OutageRec);
}

esp_err_t storage_save_unsent(const OutageRec *in, size_t n)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = n ? nvs_set_blob(s.h(), kKeyUnsent, in, n * sizeof(OutageRec)) : nvs_erase_key(s.h(), kKeyUnsent);
    if (err == ESP_OK) {
        err = nvs_commit(s.h());
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Не вдалося зберегти список відключень: %s", esp_err_to_name(err));
    }
    return err;
}

size_t storage_load_log(uint32_t *out, size_t max)
{
    NvsSession s(NVS_READONLY);
    size_t len = max * sizeof(uint32_t);
    if (s.err() != ESP_OK) {
        return 0;
    }
    const esp_err_t err = nvs_get_blob(s.h(), kKeyLog, out, &len);
    if (err != ESP_OK) {
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGE(TAG, "Не вдалося прочитати журнал: %s", esp_err_to_name(err));
        }
        return 0;
    }
    return len / sizeof(uint32_t);
}

esp_err_t storage_save_log(const uint32_t *in, size_t n)
{
    NvsSession s(NVS_READWRITE);
    esp_err_t err = s.err();
    if (err == ESP_OK) {
        err = nvs_set_blob(s.h(), kKeyLog, in, n * sizeof(uint32_t));
    }
    if (err == ESP_OK) {
        err = nvs_commit(s.h());
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Не вдалося зберегти журнал: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t storage_load_alive(int64_t *ts) { return storage_get_i64(kKeyAlive, ts); }

esp_err_t storage_save_alive(int64_t ts) { return storage_set_i64(kKeyAlive, ts); }

static esp_err_t load_hash(const char *kh, const char *ks, uint8_t hash[kPwHashLen], uint8_t salt[kPwSaltLen])
{
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    size_t hl = kPwHashLen;
    size_t sl = kPwSaltLen;
    esp_err_t err = nvs_get_blob(s.h(), kh, hash, &hl);
    if (err == ESP_OK) {
        err = nvs_get_blob(s.h(), ks, salt, &sl);
    }
    if (err == ESP_OK && (hl != kPwHashLen || sl != kPwSaltLen)) {
        err = ESP_ERR_NVS_NOT_FOUND;
    }
    return err;
}

esp_err_t storage_load_pin(uint8_t hash[kPwHashLen], uint8_t salt[kPwSaltLen])
{
    return load_hash(kKeyPinHash, kKeyPinSalt, hash, salt);
}

esp_err_t storage_save_pin(const uint8_t hash[kPwHashLen], const uint8_t salt[kPwSaltLen])
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_blob(s.h(), kKeyPinSalt, salt, kPwSaltLen);
    if (err == ESP_OK) {
        err = nvs_set_blob(s.h(), kKeyPinHash, hash, kPwHashLen);
    }
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_clear_pin()
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    nvs_erase_key(s.h(), kKeyPinHash);
    nvs_erase_key(s.h(), kKeyPinSalt);
    return nvs_commit(s.h());
}

esp_err_t storage_load_password(uint8_t hash[kPwHashLen], uint8_t salt[kPwSaltLen])
{
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    size_t hl = kPwHashLen;
    size_t sl = kPwSaltLen;
    esp_err_t err = nvs_get_blob(s.h(), kKeyPwHash, hash, &hl);
    if (err == ESP_OK) {
        err = nvs_get_blob(s.h(), kKeyPwSalt, salt, &sl);
    }
    if (err == ESP_OK && (hl != kPwHashLen || sl != kPwSaltLen)) {
        err = ESP_ERR_NVS_NOT_FOUND;
    }
    return err;
}

esp_err_t storage_save_password(const uint8_t hash[kPwHashLen], const uint8_t salt[kPwSaltLen])
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_blob(s.h(), kKeyPwSalt, salt, kPwSaltLen);
    if (err == ESP_OK) {
        err = nvs_set_blob(s.h(), kKeyPwHash, hash, kPwHashLen);
    }
    if (err == ESP_OK) {
        err = nvs_commit(s.h());
    }
    return err;
}

esp_err_t storage_clear_password()
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    nvs_erase_key(s.h(), kKeyPwHash);
    nvs_erase_key(s.h(), kKeyPwSalt);
    return nvs_commit(s.h());
}

esp_err_t storage_load_sched_region(char *buf, size_t size)
{
    buf[0] = '\0';
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    size_t len = size;
    esp_err_t err = nvs_get_str(s.h(), kKeySchedReg, buf, &len);
    if (err != ESP_OK) {
        buf[0] = '\0';
    }
    return err;
}

esp_err_t storage_save_sched_region(const char *region)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_str(s.h(), kKeySchedReg, region);
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_load_sched_group(char *buf, size_t size)
{
    buf[0] = '\0';
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    read_str(s.h(), kKeySchedGrp, buf, size);
    return ESP_OK;
}

esp_err_t storage_save_sched_group(const char *group)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_str(s.h(), kKeySchedGrp, group);
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_load_sched_cache(void *buf, size_t size)
{
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    size_t len = 0;
    esp_err_t err = nvs_get_blob(s.h(), kKeySchedData, nullptr, &len);
    if (err != ESP_OK) {
        return err;
    }
    if (len != size) {
        return ESP_ERR_INVALID_SIZE;   // стара версія структури — ігноруємо
    }
    return nvs_get_blob(s.h(), kKeySchedData, buf, &len);
}

esp_err_t storage_save_sched_cache(const void *buf, size_t size)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_blob(s.h(), kKeySchedData, buf, size);
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_clear_sched_cache()
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    nvs_erase_key(s.h(), kKeySchedData);
    return nvs_commit(s.h());
}

esp_err_t storage_load_sched_daily(int64_t *day)
{
    *day = 0;
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    return nvs_get_i64(s.h(), kKeySchedDaily, day);
}

esp_err_t storage_save_sched_daily(int64_t day)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_i64(s.h(), kKeySchedDaily, day);
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_load_dst(uint8_t *dst)
{
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    return nvs_get_u8(s.h(), kKeyDst, dst);
}

esp_err_t storage_save_dst(uint8_t dst)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_u8(s.h(), kKeyDst, dst);
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_load_ntp_ok(int64_t *ts)
{
    *ts = 0;
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    return nvs_get_i64(s.h(), kKeyNtpOk, ts);
}

esp_err_t storage_save_ntp_ok(int64_t ts)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_i64(s.h(), kKeyNtpOk, ts);
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_load_ping(char *url, size_t url_size, char *key, size_t key_size)
{
    url[0] = key[0] = '\0';
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    read_str(s.h(), kKeyPingUrl, url, url_size);
    read_str(s.h(), kKeyPingKey, key, key_size);
    return ESP_OK;
}

esp_err_t storage_save_ping(const char *url, const char *key)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_str(s.h(), kKeyPingUrl, url);
    if (err == ESP_OK) {
        err = nvs_set_str(s.h(), kKeyPingKey, key);
    }
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_load_ping_interval(uint32_t *ms)
{
    *ms = 0;
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    return nvs_get_u32(s.h(), kKeyPingInt, ms);
}

esp_err_t storage_save_ping_interval(uint32_t ms)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_u32(s.h(), kKeyPingInt, ms);
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_load_sched_ok(int64_t *ts)
{
    *ts = 0;
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    return nvs_get_i64(s.h(), kKeySchedOk, ts);
}

esp_err_t storage_save_sched_ok(int64_t ts)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_i64(s.h(), kKeySchedOk, ts);
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_load_pause(int64_t *until)
{
    *until = 0;
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    return nvs_get_i64(s.h(), kKeyPause, until);
}

esp_err_t storage_save_pause(int64_t until)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_i64(s.h(), kKeyPause, until);
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

// Загальні значення (модуль оновлення прошивки)
esp_err_t storage_get_i64(const char *key, int64_t *v)
{
    *v = 0;
    NvsSession s(NVS_READONLY);
    return s.err() != ESP_OK ? s.err() : nvs_get_i64(s.h(), key, v);
}

esp_err_t storage_set_i64(const char *key, int64_t v)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_i64(s.h(), key, v);
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_get_str(const char *key, char *buf, size_t size)
{
    buf[0] = '\0';
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    size_t len = size;
    esp_err_t err = nvs_get_str(s.h(), key, buf, &len);
    if (err != ESP_OK) {
        buf[0] = '\0';
    }
    return err;
}

esp_err_t storage_set_str(const char *key, const char *v)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_str(s.h(), key, v);
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_erase(const char *key)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    nvs_erase_key(s.h(), key);
    return nvs_commit(s.h());
}

esp_err_t storage_clear_settings()
{
    static const char *const kKeys[] = {
        kKeyToken, kKeyChat, kKeyGroup, kKeyPwHash, kKeyPwSalt, kKeyPinHash, kKeyPinSalt,
        kKeyWifiSsid, kKeyWifiPass, kKeyApPass, kKeyPingUrl, kKeyPingKey, kKeyPingInt,
        kKeySchedReg, kKeySchedGrp, kKeySchedDist, kKeySchedData, kKeySchedDaily, kKeySchedOk,
        kKeyEmerg, kKeyEmergPost, kKeyPause, "sched_remind", "ota_sched", "ota_pause"};
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    for (const char *k : kKeys) {
        nvs_erase_key(s.h(), k);
    }
    return nvs_commit(s.h());
}

esp_err_t storage_load_emerg(uint8_t *flags)
{
    *flags = 0;
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    return nvs_get_u8(s.h(), kKeyEmerg, flags);
}

esp_err_t storage_save_emerg(uint8_t flags)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_u8(s.h(), kKeyEmerg, flags);
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_load_emerg_post(uint32_t *id)
{
    *id = 0;
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    return nvs_get_u32(s.h(), kKeyEmergPost, id);
}

esp_err_t storage_save_emerg_post(uint32_t id)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_u32(s.h(), kKeyEmergPost, id);
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_load_sched_district(uint8_t *n)
{
    *n = 0;
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    return nvs_get_u8(s.h(), kKeySchedDist, n);
}

esp_err_t storage_save_sched_district(uint8_t n)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_u8(s.h(), kKeySchedDist, n);
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_load_wifi(char *ssid, size_t ssid_size, char *pass, size_t pass_size)
{
    ssid[0] = '\0';
    pass[0] = '\0';
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    read_str(s.h(), kKeyWifiSsid, ssid, ssid_size);
    read_str(s.h(), kKeyWifiPass, pass, pass_size);
    return ESP_OK;
}

esp_err_t storage_save_wifi(const char *ssid, const char *pass)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_str(s.h(), kKeyWifiSsid, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(s.h(), kKeyWifiPass, pass);
    }
    if (err == ESP_OK) {
        err = nvs_commit(s.h());
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Не вдалося зберегти мережу Wi-Fi: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t storage_clear_wifi()
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    nvs_erase_key(s.h(), kKeyWifiSsid);
    nvs_erase_key(s.h(), kKeyWifiPass);
    return nvs_commit(s.h());
}

esp_err_t storage_load_ap_pass(char *buf, size_t size)
{
    buf[0] = '\0';
    NvsSession s(NVS_READONLY);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    size_t len = size;
    return nvs_get_str(s.h(), kKeyApPass, buf, &len);
}

esp_err_t storage_save_ap_pass(const char *pass)
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    esp_err_t err = nvs_set_str(s.h(), kKeyApPass, pass);
    return err == ESP_OK ? nvs_commit(s.h()) : err;
}

esp_err_t storage_clear_ap_pass()
{
    NvsSession s(NVS_READWRITE);
    if (s.err() != ESP_OK) {
        return s.err();
    }
    nvs_erase_key(s.h(), kKeyApPass);
    return nvs_commit(s.h());
}
