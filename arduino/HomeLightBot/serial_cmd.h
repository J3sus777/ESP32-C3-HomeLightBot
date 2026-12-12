// Команди в Serial Monitor (115200): ті самі дії, що й кнопкою BOOT, без доступу до плати
#pragma once

void serial_cmd_poll();       // з loop(): читає рядок і виконує команду
// Скинути Telegram, Cloudflare, пароль веб-інтерфейсу і точки доступу (BOOT 5 с, settings_reset)
void app_reset_settings();

const char *reset_reason_str();   // причина останнього перезапуску, по-людськи
