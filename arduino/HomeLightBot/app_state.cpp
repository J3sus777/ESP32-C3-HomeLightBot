#include "app_state.h"

#include <cstring>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

std::atomic<bool> g_have_ip{false};
SemaphoreHandle_t g_tls_mutex;

static SemaphoreHandle_t s_mtx;
static PowerState s_power;
static TelegramSettings s_tg;

void state_init()
{
    s_mtx = xSemaphoreCreateMutex();
    g_tls_mutex = xSemaphoreCreateMutex();
    configASSERT(s_mtx && g_tls_mutex);
    memset(&s_power, 0, sizeof(s_power));
    s_power.power_on = true;
    s_power.on_mono_us = -1;
    s_power.off_mono_us = -1;
    memset(&s_tg, 0, sizeof(s_tg));
}

void state_get_power(PowerState *out)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    *out = s_power;
    xSemaphoreGive(s_mtx);
}

void state_set_power(const PowerState &in)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_power = in;
    xSemaphoreGive(s_mtx);
}

void state_get_telegram(TelegramSettings *out)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    *out = s_tg;
    xSemaphoreGive(s_mtx);
}

void state_set_telegram(const TelegramSettings &in)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_tg = in;
    xSemaphoreGive(s_mtx);
}

bool state_telegram_configured()
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool ok = s_tg.token[0] != '\0' && s_tg.chat_id[0] != '\0';
    xSemaphoreGive(s_mtx);
    return ok;
}
