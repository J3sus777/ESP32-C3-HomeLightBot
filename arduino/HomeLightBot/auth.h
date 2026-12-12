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
AuthResult auth_check_password(const char *password, uint32_t *lock_left_s);

bool auth_session_create(char out_hex[kSessionHexLen + 1]);
bool auth_session_valid(const char *hex);
void auth_session_remove(const char *hex);
void auth_sessions_clear();

void auth_reset();   // після скидання кнопкою BOOT: пароля немає, сесії видалено
