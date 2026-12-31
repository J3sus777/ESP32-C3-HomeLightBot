// Пароль веб-інтерфейсу (SHA-256 + сіль) і сесії
#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

enum class AuthResult { Ok, Wrong, Locked };

constexpr size_t kSessionHexLen = 32;   // 128 біт

void auth_init();
bool auth_has_password();
esp_err_t auth_set_password(const char *password);
// just_locked — саме ця спроба увімкнула блокування (для сповіщення)
AuthResult auth_check_password(const char *password, uint32_t *lock_left_s, bool *just_locked = nullptr);

bool auth_session_create(char out_hex[kSessionHexLen + 1]);
bool auth_session_valid(const char *hex);
void auth_session_remove(const char *hex);
void auth_sessions_clear();

void auth_reset();
// Скинути лише пароль веб-інтерфейсу (і всі сесії); PIN-код Telegram лишається
esp_err_t auth_clear_password();

// PIN-код для /status у Telegram: 4–8 цифр, окремо від пароля веб-інтерфейсу
bool auth_pin_valid_format(const char *pin);
bool auth_has_pin();
esp_err_t auth_set_pin(const char *pin);
esp_err_t auth_clear_pin();   // скидання з веб-інтерфейсу
uint32_t auth_pin_gen();      // змінюється щоразу, коли PIN-код задають або скидають
// left_tries — скільки спроб лишилось (при Wrong); lock_left_s — скільки триватиме блокування
AuthResult auth_check_pin(const char *pin, int *left_tries, uint32_t *lock_left_s, bool *just_locked = nullptr);
bool auth_pin_locked(uint32_t *lock_left_s);   // після скидання кнопкою BOOT: пароля немає, сесії видалено
