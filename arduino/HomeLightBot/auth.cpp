#include "auth.h"

#include <atomic>
#include <cstdio>
#include <cstring>

#include "hlb_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
// Ядро esp32 3.x (mbedTLS 3.6) має mbedtls/sha256.h; ядро 4.x (mbedTLS 4) — лише PSA API.
#if __has_include("mbedtls/sha256.h")
#include "mbedtls/sha256.h"
#define HLB_SHA256_LEGACY 1
#else
#include "psa/crypto.h"
#define HLB_SHA256_LEGACY 0
#endif

#include "config.h"
#include "storage.h"

static const char *TAG = "auth";

struct Session {
    uint8_t token[16];
    int64_t expires_us;   // 0 — вільний слот
};

static SemaphoreHandle_t s_mtx;
static bool s_has_pw = false;
static uint8_t s_hash[kPwHashLen];
static uint8_t s_salt[kPwSaltLen];
static int s_fails = 0;
static int64_t s_lock_until_us = 0;
static Session s_sessions[cfg::kMaxSessions];
static bool s_has_pin = false;
static std::atomic<uint32_t> s_pin_gen{1};
static uint8_t s_pin_hash[kPwHashLen];
static uint8_t s_pin_salt[kPwSaltLen];
static int s_pin_fails = 0;
static int64_t s_pin_lock_until_us = 0;

namespace {
class Guard {
public:
    Guard() { xSemaphoreTake(s_mtx, portMAX_DELAY); }
    ~Guard() { xSemaphoreGive(s_mtx); }
    Guard(const Guard &) = delete;
    Guard &operator=(const Guard &) = delete;
};
} // namespace

static bool hash_password(const char *pw, const uint8_t salt[kPwSaltLen], uint8_t out[kPwHashLen])
{
    uint8_t buf[kPwSaltLen + cfg::kPwMaxLen];
    size_t len = strnlen(pw, cfg::kPwMaxLen);
    memcpy(buf, salt, kPwSaltLen);
    memcpy(buf + kPwSaltLen, pw, len);
#if HLB_SHA256_LEGACY
    int rc = mbedtls_sha256(buf, kPwSaltLen + len, out, 0);
#else
    int rc = (int)psa_crypto_init();   // повторний виклик безпечний
    if (rc == PSA_SUCCESS) {
        size_t out_len = 0;
        rc = (int)psa_hash_compute(PSA_ALG_SHA_256, buf, kPwSaltLen + len, out, kPwHashLen, &out_len);
        if (rc == PSA_SUCCESS && out_len != kPwHashLen) rc = -1;
    }
#endif
    memset(buf, 0, sizeof(buf));
    if (rc != 0) {
        ESP_LOGE(TAG, "SHA-256: помилка %d", rc);
        return false;
    }
    return true;
}

static bool const_time_eq(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++) {
        d |= a[i] ^ b[i];
    }
    return d == 0;
}

static bool hex_to_token(const char *hex, uint8_t out[16])
{
    if (!hex || strlen(hex) != kSessionHexLen) {
        return false;
    }
    for (size_t i = 0; i < 16; i++) {
        unsigned v;
        if (sscanf(hex + 2 * i, "%2x", &v) != 1) {
            return false;
        }
        out[i] = static_cast<uint8_t>(v);
    }
    return true;
}

void auth_init()
{
    s_mtx = xSemaphoreCreateMutex();
    Guard g;
    s_has_pw = storage_load_password(s_hash, s_salt) == ESP_OK;
    memset(s_sessions, 0, sizeof(s_sessions));
    s_has_pin = storage_load_pin(s_pin_hash, s_pin_salt) == ESP_OK;
    ESP_LOGI(TAG, "PIN-код команд Telegram %s", s_has_pin ? "задано" : "не задано");
    ESP_LOGI(TAG, "Пароль веб-інтерфейсу %s", s_has_pw ? "задано" : "ще не задано — створіть його при першому вході");
}

bool auth_has_password()
{
    Guard g;
    return s_has_pw;
}

esp_err_t auth_set_password(const char *password)
{
    size_t len = strlen(password);
    if (len < cfg::kPwMinLen || len > cfg::kPwMaxLen) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t salt[kPwSaltLen];
    uint8_t hash[kPwHashLen];
    esp_fill_random(salt, sizeof(salt));
    if (!hash_password(password, salt, hash)) {
        return ESP_FAIL;
    }
    esp_err_t err = storage_save_password(hash, salt);
    if (err != ESP_OK) {
        return err;
    }
    Guard g;
    memcpy(s_hash, hash, sizeof(s_hash));
    memcpy(s_salt, salt, sizeof(s_salt));
    s_has_pw = true;
    s_fails = 0;
    ESP_LOGI(TAG, "Пароль веб-інтерфейсу збережено");
    return ESP_OK;
}

AuthResult auth_check_password(const char *password, uint32_t *lock_left_s, bool *just_locked)
{
    if (just_locked) {
        *just_locked = false;
    }
    int64_t now = esp_timer_get_time();
    {
        Guard g;
        if (now < s_lock_until_us) {
            if (lock_left_s) {
                *lock_left_s = static_cast<uint32_t>((s_lock_until_us - now) / 1000000 + 1);
            }
            return AuthResult::Locked;
        }
    }
    uint8_t hash[kPwHashLen];
    uint8_t salt[kPwSaltLen];
    bool has;
    {
        Guard g;
        has = s_has_pw;
        memcpy(salt, s_salt, sizeof(salt));
    }
    bool ok = has && strlen(password) <= cfg::kPwMaxLen && hash_password(password, salt, hash);
    Guard g;
    if (ok && const_time_eq(hash, s_hash, kPwHashLen)) {
        s_fails = 0;
        return AuthResult::Ok;
    }
    if (++s_fails >= cfg::kMaxLoginFails) {
        s_fails = 0;
        s_lock_until_us = now + static_cast<int64_t>(cfg::kLoginLockSec) * 1000000;
        ESP_LOGW(TAG, "%d невдалих спроб входу — блокування на %u с", cfg::kMaxLoginFails, (unsigned)cfg::kLoginLockSec);
        if (lock_left_s) {
            *lock_left_s = cfg::kLoginLockSec;
        }
        if (just_locked) {
            *just_locked = true;
        }
        return AuthResult::Locked;
    }
    ESP_LOGW(TAG, "Невірний пароль (%d/%d)", s_fails, cfg::kMaxLoginFails);
    return AuthResult::Wrong;
}

bool auth_session_create(char out_hex[kSessionHexLen + 1])
{
    int64_t now = esp_timer_get_time();
    Guard g;
    // Вільний або прострочений слот; якщо немає — витісняємо той, що спливає найраніше
    size_t idx = 0;
    for (size_t i = 0; i < cfg::kMaxSessions; i++) {
        if (s_sessions[i].expires_us <= now) {
            idx = i;
            break;
        }
        if (s_sessions[i].expires_us < s_sessions[idx].expires_us) {
            idx = i;
        }
    }
    Session &s = s_sessions[idx];
    esp_fill_random(s.token, sizeof(s.token));
    s.expires_us = now + static_cast<int64_t>(cfg::kSessionTtlSec) * 1000000;
    for (size_t i = 0; i < 16; i++) {
        snprintf(out_hex + 2 * i, 3, "%02x", s.token[i]);
    }
    return true;
}

bool auth_session_valid(const char *hex)
{
    uint8_t tok[16];
    if (!hex_to_token(hex, tok)) {
        return false;
    }
    int64_t now = esp_timer_get_time();
    Guard g;
    if (!s_has_pw) {
        return false;
    }
    for (auto &s : s_sessions) {
        if (s.expires_us > now && const_time_eq(s.token, tok, sizeof(tok))) {
            return true;
        }
    }
    return false;
}

void auth_session_remove(const char *hex)
{
    uint8_t tok[16];
    if (!hex_to_token(hex, tok)) {
        return;
    }
    Guard g;
    for (auto &s : s_sessions) {
        if (const_time_eq(s.token, tok, sizeof(tok))) {
            memset(&s, 0, sizeof(s));
        }
    }
}

void auth_sessions_clear()
{
    Guard g;
    memset(s_sessions, 0, sizeof(s_sessions));
}

void auth_reset()
{
    Guard g;
    s_has_pw = false;
    memset(s_hash, 0, sizeof(s_hash));
    memset(s_salt, 0, sizeof(s_salt));
    memset(s_sessions, 0, sizeof(s_sessions));
    s_fails = 0;
    s_lock_until_us = 0;
    s_has_pin = false;
    memset(s_pin_hash, 0, sizeof(s_pin_hash));
    memset(s_pin_salt, 0, sizeof(s_pin_salt));
    s_pin_fails = 0;
    s_pin_lock_until_us = 0;
    s_pin_gen++;
}

esp_err_t auth_clear_password()
{
    esp_err_t err = storage_clear_password();
    Guard g;
    s_has_pw = false;
    memset(s_hash, 0, sizeof(s_hash));
    memset(s_salt, 0, sizeof(s_salt));
    memset(s_sessions, 0, sizeof(s_sessions));
    s_fails = 0;
    s_lock_until_us = 0;
    ESP_LOGW(TAG, "Пароль веб-інтерфейсу скинуто");
    return err;
}

bool auth_pin_valid_format(const char *pin)
{
    size_t n = strlen(pin);
    if (n < cfg::kTgPinMinLen || n > cfg::kTgPinMaxLen) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (pin[i] < '0' || pin[i] > '9') {
            return false;
        }
    }
    return true;
}

bool auth_has_pin()
{
    Guard g;
    return s_has_pin;
}

uint32_t auth_pin_gen() { return s_pin_gen; }

esp_err_t auth_set_pin(const char *pin)
{
    if (!auth_pin_valid_format(pin)) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t salt[kPwSaltLen];
    uint8_t hash[kPwHashLen];
    esp_fill_random(salt, sizeof(salt));
    if (!hash_password(pin, salt, hash)) {
        return ESP_FAIL;
    }
    esp_err_t err = storage_save_pin(hash, salt);
    if (err != ESP_OK) {
        return err;
    }
    Guard g;
    memcpy(s_pin_hash, hash, sizeof(s_pin_hash));
    memcpy(s_pin_salt, salt, sizeof(s_pin_salt));
    s_has_pin = true;
    s_pin_fails = 0;
    s_pin_lock_until_us = 0;
    s_pin_gen++;
    ESP_LOGI(TAG, "PIN-код команд Telegram збережено");
    return ESP_OK;
}

esp_err_t auth_clear_pin()
{
    esp_err_t err = storage_clear_pin();
    Guard g;
    s_has_pin = false;
    memset(s_pin_hash, 0, sizeof(s_pin_hash));
    memset(s_pin_salt, 0, sizeof(s_pin_salt));
    s_pin_fails = 0;
    s_pin_lock_until_us = 0;
    s_pin_gen++;
    ESP_LOGW(TAG, "PIN-код команд Telegram скинуто");
    return err;
}

bool auth_pin_locked(uint32_t *lock_left_s)
{
    int64_t now = esp_timer_get_time();
    Guard g;
    if (now >= s_pin_lock_until_us) {
        return false;
    }
    if (lock_left_s) {
        *lock_left_s = static_cast<uint32_t>((s_pin_lock_until_us - now) / 1000000 + 1);
    }
    return true;
}

AuthResult auth_check_pin(const char *pin, int *left_tries, uint32_t *lock_left_s, bool *just_locked)
{
    if (just_locked) {
        *just_locked = false;
    }
    if (auth_pin_locked(lock_left_s)) {
        return AuthResult::Locked;
    }
    uint8_t hash[kPwHashLen];
    uint8_t salt[kPwSaltLen];
    bool has;
    {
        Guard g;
        has = s_has_pin;
        memcpy(salt, s_pin_salt, sizeof(salt));
    }
    bool ok = has && strlen(pin) <= cfg::kTgPinMaxLen && hash_password(pin, salt, hash);
    Guard g;
    if (ok && const_time_eq(hash, s_pin_hash, kPwHashLen)) {
        s_pin_fails = 0;
        return AuthResult::Ok;
    }
    if (++s_pin_fails >= cfg::kTgPinMaxFails) {
        s_pin_fails = 0;
        s_pin_lock_until_us = esp_timer_get_time() + static_cast<int64_t>(cfg::kTgPinLockSec) * 1000000;
        ESP_LOGW(TAG, "%d невірних PIN-кодів у Telegram — блокування на %u хв", cfg::kTgPinMaxFails,
                 (unsigned)(cfg::kTgPinLockSec / 60));
        if (lock_left_s) {
            *lock_left_s = cfg::kTgPinLockSec;
        }
        if (just_locked) {
            *just_locked = true;
        }
        return AuthResult::Locked;
    }
    ESP_LOGW(TAG, "Невірний PIN-код у Telegram (%d/%d)", s_pin_fails, cfg::kTgPinMaxFails);
    if (left_tries) {
        *left_tries = cfg::kTgPinMaxFails - s_pin_fails;
    }
    return AuthResult::Wrong;
}
