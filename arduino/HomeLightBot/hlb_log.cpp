#include <Arduino.h>

#include <cstdio>

#include "esp_timer.h"

#include "hlb_log.h"

static void write_line(char *buf, int n, size_t size)
{
    if (n < 0) {
        return;
    }
    size_t len = static_cast<size_t>(n) < size - 2 ? static_cast<size_t>(n) : size - 3;
    if (len > 0 && buf[len - 1] == '\n') {
        len--;
    }
    buf[len++] = '\r';
    buf[len++] = '\n';
    Serial.write(reinterpret_cast<const uint8_t *>(buf), len);
}

void hlb_log(char level, const char *tag, const char *fmt, ...)
{
    char buf[320];
    int n = snprintf(buf, sizeof(buf), "%c (%lu) %s: ", level,
                     static_cast<unsigned long>(esp_timer_get_time() / 1000), tag);
    if (n < 0 || static_cast<size_t>(n) >= sizeof(buf)) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
    va_end(ap);
    write_line(buf, m < 0 ? n : n + m, sizeof(buf));
}

static int idf_vprintf(const char *fmt, va_list ap)
{
    char buf[256];
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    write_line(buf, n, sizeof(buf));
    return n;
}

void hlb_log_init()
{
    esp_log_set_vprintf(idf_vprintf);
}
