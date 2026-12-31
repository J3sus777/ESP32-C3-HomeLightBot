// HomeLightBot (Arduino) — усі константи проєкту
#pragma once

#include <cstddef>
#include <cstdint>

#include "driver/gpio.h"

// Версія — макросом, щоб вбудувати її в мітку прошивки для оновлення через веб-інтерфейс
#define HLB_FW_VERSION "2.1.0"

namespace cfg {

// ---------------- Версія ----------------
constexpr const char *kFwVersion = HLB_FW_VERSION;

// ---------------- Оновлення прошивки (OTA) ----------------
constexpr uint32_t kOtaPauseSec = 15 * 60;        // пауза бота на час оновлення (знімається після запуску)
constexpr uint32_t kOtaNotifyWaitMs = 20000;      // скільки чекати, поки Telegram надішле «Оновлення…»
constexpr uint32_t kOtaMaxScheduleSec = 30 * 24 * 3600;
constexpr uint32_t kOtaVerifySec = 60;           // нова прошивка має пропрацювати стільки без збою, інакше — відкат

// ---------------- Піни ----------------
constexpr int kPowerSensePin = 3;             // АЦП1, дільник 10k/20k від USB-блока
constexpr gpio_num_t kBootButtonPin = GPIO_NUM_9;
constexpr gpio_num_t kLedPin = GPIO_NUM_8;    // синій світлодіод SuperMini, активний низький рівень
constexpr bool kLedActiveLow = true;

// ---------------- Детекція живлення ----------------
constexpr int kPowerThresholdRaw = 3000;      // АЦП >= 3000 — світло є
constexpr uint32_t kPowerSampleMs = 200;      // період зчитування АЦП
constexpr uint8_t kDebounceSamples = 3;       // однакових зчитувань поспіль для зміни стану
constexpr uint32_t kConfirmMs = 10000;        // зміна протрималася стільки — сповіщаємо; менше — блимання
constexpr int kMinValidYear = 2024;           // рік, з якого час вважається синхронізованим
constexpr uint32_t kAliveSaveMs = 10 * 60 * 1000;   // як часто запам'ятовувати, що плата працює (для журналу)

// ---------------- Кнопка BOOT ----------------
constexpr uint32_t kApHoldMs = 1000;              // 1–4 с — увімкнути точку доступу для налаштування
constexpr uint32_t kResetSettingsHoldMs = 5000;   // 5–9 с — скидання Telegram і паролів
constexpr uint32_t kResetWifiHoldMs = 10000;      // 10 с і довше — забути мережу Wi-Fi

// ---------------- Telegram ----------------
constexpr const char *kTgHost = "https://api.telegram.org";
constexpr uint32_t kTgPollMs = 5000;              // опитування команд
constexpr uint32_t kTgPollLowHeapMs = 30000;      // опитування команд при нестачі пам'яті
constexpr uint32_t kTgRetryMs = 30000;            // повтор невдалого надсилання
constexpr int64_t kTgLinkTestMs = 60000;          // «Cloudflare тест», «ДТЕК тест»: скільки чекати на результат
constexpr int kTgHttpTimeoutMs = 15000;           // коротший дає дублі на слабкому інтернеті
// Натискання кнопки приносить усе повідомлення під нею, літера кирилиці — 6 байтів (\uXXXX): /status — до ~7 КБ
constexpr size_t kTgRxBufSize = 8192;             // буфер відповіді getUpdates
constexpr size_t kTgTxBufSize = 3072;             // буфер тіла JSON sendMessage (текст + екранування)
constexpr size_t kTgMsgSize = 2048;               // текст повідомлення (кирилиця — 2 байти на літеру)
constexpr int kTgUpdatesLimit = 5;
constexpr size_t kTgQueueLen = 20;
constexpr uint32_t kTgTaskStack = 7168;
constexpr uint32_t kTgWaitSntpMs = 15000;         // чекати SNTP; далі час беремо із заголовка Date від Telegram
constexpr int64_t kTgCmdMaxAgeSec = 5 * 60;       // старіші команди (чекали, поки не було зв'язку) пропускаємо
constexpr int64_t kTgLateSec = 60;                // сповіщення про світло чекало довше — пишемо причину
constexpr uint32_t kTgQuestionGapMs = 10000;      // «Світло?» і «Звіт» у групі: одна відповідь на всіх
constexpr int kQuietFromHour = 23;                // графік і службові — без звуку вночі
constexpr int kQuietToHour = 7;

// ---------------- Пам'ять ----------------
constexpr size_t kLowHeapBytes = 25 * 1024;       // поріг «мало пам'яті»
constexpr uint32_t kHeapLogPeriodMs = 60000;

// ---------------- Задачі ----------------
constexpr uint32_t kPowerTaskStack = 4096;
constexpr int kPowerTaskPrio = 6;
constexpr int kTgTaskPrio = 3;

// ---------------- Веб-інтерфейс ----------------
constexpr const char *kMdnsHost = "homelightbot";
constexpr uint16_t kHttpPort = 80;
constexpr uint16_t kHttpMaxSockets = 3;
constexpr uint32_t kHttpStack = 6144;
constexpr size_t kHttpMaxBody = 512;
constexpr size_t kHttpChunk = 1024;
constexpr size_t kPwMinLen = 8;
constexpr size_t kPwMaxLen = 64;
constexpr int kMaxLoginFails = 3;                    // невірних паролів до блокування і сповіщення
constexpr uint32_t kLoginLockSec = 5 * 60;
constexpr uint32_t kLoginAlertRepeatSec = 15 * 60;   // сповіщення про спроби входу — не частіше
// PIN-код для /status у Telegram
constexpr size_t kTgPinMinLen = 4;
constexpr size_t kTgPinMaxLen = 8;
constexpr uint32_t kTgPinTtlSec = 120;          // скільки чекати на введення PIN
constexpr int64_t kTgAccessSec = 10 * 60;       // після правильного PIN-коду кнопки працюють без нового
constexpr int kTgPinMaxFails = 3;               // невірних спроб до блокування
constexpr uint32_t kTgPinLockSec = 30 * 60;     // блокування /status і його кнопок після kTgPinMaxFails
// Захист від спаму: забагато команд за хвилину — блокування на 30 хв
constexpr int kTgSpamLimit = 10;
constexpr uint32_t kTgSpamWindowSec = 60;
constexpr uint32_t kTgSpamBlockSec = 5 * 60;
constexpr uint32_t kSessionTtlSec = 24 * 3600;
constexpr size_t kMaxSessions = 3;
constexpr const char *kSessionCookie = "lw_sid";

// ---------------- Графік відключень ДТЕК ----------------
// Графік — з дзеркала github.com/uapowerguardkit/outage-data-ua (сайт ДТЕК блокує ботів)
constexpr const char *kSchedHost = "raw.githubusercontent.com";   // для діагностики DNS
// Адреса: kSchedUrlBase + регіон + ".json" (kyiv: черги 1.1…60.1, kyiv-region: 1.1…6.2)
constexpr const char *kSchedUrlBase = "https://raw.githubusercontent.com/uapowerguardkit/outage-data-ua/main/data/";
constexpr const char *kSchedDefaultRegion = "kyiv-region";   // якщо розташування ще не вибрано
constexpr const char *kSchedDefaultGroup = "";         // чергу не вибрано — про графік мовчимо, а не вгадуємо
constexpr uint32_t kSchedRefreshMs = 30 * 60 * 1000;   // оновлення графіка
constexpr uint32_t kSchedRetryMs = 5 * 60 * 1000;      // повтор після помилки
// Telegram-канал ДТЕК — друге джерело про аварійні / екстрені відключення
constexpr const char *kDtekUrl = "https://t.me/s/dtek_ua";
constexpr const char *kDtekPostUrl = "https://t.me/dtek_ua/";
constexpr uint32_t kDtekRefreshMs = 10 * 60 * 1000;
constexpr int64_t kDtekTtlSec = 36 * 3600;   // скасування публікують не завжди: без нових постів — не діє
constexpr int kDtekFailMax = 6;              // після стількох помилок поспіль не чекаємо на канал
constexpr int kSchedHttpTimeoutMs = 15000;
constexpr size_t kSchedMaxBytes = 512 * 1024;          // захист від нескінченної відповіді
constexpr size_t kSchedMinFreeBlock = 24 * 1024;       // мінімум суцільної пам'яті для TLS
constexpr int64_t kSchedRemindSec = 30 * 60;           // попередження до відключення
constexpr int kSchedDailyHour = 8;                     // щоденний графік на сьогодні о 08:00
constexpr int kSchedDailyLastHour = 12;                // пропущений о 08:00 — надіслати до 12:00
// Сповіщення, якщо графік не завантажується стільки часу (і повтор з тим самим інтервалом)
constexpr int64_t kSchedAlertSec = 7LL * 24 * 3600;
constexpr uint32_t kSchedTaskStack = 6144;             // TLS-рукостискання потребує стеку
constexpr int kSchedTaskPrio = 2;

// ---------------- Wi-Fi ----------------
// SuperMini має погану антену: на повній потужності роутер часто не приймає кадри.
// 8,5 дБм — відоме виправлення; false — повна потужність.
constexpr bool kWifiLimitTxPower = true;
constexpr size_t kSsidMaxLen = 32;
constexpr size_t kWifiPassMaxLen = 64;
constexpr size_t kWifiPassMinLen = 8;
constexpr uint32_t kWifiRetryMs = 15000;               // повтор підключення до роутера
constexpr uint32_t kWifiRetryApMs = 30000;             // те саме, поки працює точка доступу
constexpr uint32_t kWifiFallbackMs = 3 * 60 * 1000;    // після запуску не підключилися — точка доступу
constexpr int kScanMaxNetworks = 15;
constexpr size_t kScanJsonSize = 2048;

// ---------------- Точка доступу для налаштування ----------------
// Назва: HomeLightBot-XXXX (останні цифри MAC). Захищена паролем WPA2, вимикається сама.
constexpr const char *kApSsidPrefix = "HomeLightBot";
// Пароль точки доступу за замовчуванням (8–63 символи). Змінений у веб-інтерфейсі має пріоритет;
// settings_reset повертає цей. Порожньо — випадковий (буде в Serial Monitor).
constexpr const char *kApPassword = "light123!";
constexpr size_t kApGeneratedLen = 10;
constexpr uint32_t kApTimeoutMs = 10 * 60 * 1000;      // вимкнути через 10 хв, якщо ніхто не під'єднаний
constexpr uint32_t kApMaxMs = 30 * 60 * 1000;          // і в будь-якому разі через 30 хв
constexpr int kApMaxClients = 2;

// ---------------- Час ----------------
constexpr const char *kTimezone = "EET-2EEST,M3.5.0/3,M10.5.0/4";
// Ядро Arduino має 3 слоти NTP (CONFIG_LWIP_SNTP_MAX_SERVERS), слот 0 — від DHCP: тут не більше двох
constexpr const char *kNtpServers[] = {"pool.ntp.org", "time.google.com"};
constexpr size_t kNtpServerCount = sizeof(kNtpServers) / sizeof(kNtpServers[0]);
// Сповіщення, якщо час не вдається отримати з NTP стільки часу (і далі з тим самим інтервалом)
constexpr int64_t kNtpAlertSec = 7LL * 24 * 3600;
constexpr int64_t kNtpPersistSec = 24 * 3600;          // як часто писати в NVS час синхронізації

// ---------------- Контроль пам'яті ----------------
// «Проблеми з пам'яттю»: kHeapWarnChecks перевірок поспіль вільно < kHeapWarnPct % або
// суцільний блок < kHeapWarnBlock (TLS потребує ~16 КБ).
constexpr unsigned kHeapWarnPct = 15;
constexpr size_t kHeapWarnBlock = 16 * 1024;
constexpr int kHeapWarnChecks = 3;
constexpr int64_t kHeapAlertRepeatSec = 24 * 3600;     // не частіше раз на добу

// ---------------- NVS ----------------
constexpr const char *kNvsNamespace = "lw";
// Бот Cloudflare (cloudflare_algoritm.md). Ліміт KV — 1000 записів/добу, тож пінг не частіше 2 хв
constexpr uint32_t kPingIntervalDefaultMs = 5 * 60 * 1000;   // пінг за замовчуванням (змінюється у веб-інтерфейсі)
constexpr uint32_t kPingIntervalMinMs = 2 * 60 * 1000;       // ліміт KV: 1000 записів на добу
constexpr uint32_t kPingIntervalMaxMs = 5 * 60 * 1000;       // Worker сповіщає після 15 хв без пінгу
constexpr uint32_t kPingRetrySec = 60;          // повтор після помилки (у KV пише лише успішний пінг)
constexpr int kPingHttpTimeoutMs = 10000;
constexpr size_t kPingUrlMaxLen = 120;
constexpr size_t kPingKeyMaxLen = 64;
constexpr size_t kPingKeyMinLen = 8;
// Пінг Cloudflare не проходить стільки часу — сповіщення в Telegram; повтор раз на добу
constexpr int64_t kPingAlertSec = 15 * 60;
constexpr int64_t kPingAlertRepeatSec = 24 * 3600;

constexpr size_t kTokenMaxLen = 64;
constexpr size_t kChatIdMaxLen = 24;

} // namespace cfg
