// Мінімальні перевірки для тестів на комп'ютері
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

static int g_fail = 0;
static int g_total = 0;

static inline void check_eq(const char *name, const std::string &got, const std::string &want)
{
    g_total++;
    if (got != want) {
        g_fail++;
        printf("ПОМИЛКА %s\n--- вийшло\n%s\n--- має бути\n%s\n\n", name, got.c_str(), want.c_str());
    }
}

static inline void check(const char *name, bool ok)
{
    g_total++;
    if (!ok) {
        g_fail++;
        printf("ПОМИЛКА %s\n", name);
    }
}

static inline int finish(const char *what)
{
    printf("%s: %d перевірок, помилок %d\n", what, g_total, g_fail);
    return g_fail ? 1 : 0;
}

static inline void kyiv_tz()
{
    setenv("TZ", "EET-2EEST,M3.5.0/3,M10.5.0/4", 1);
    tzset();
}

// Unix-час за київським годинником
static inline int64_t at(int y, int mo, int d, int h, int mi, int s = 0)
{
    struct tm tm = {};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = s;
    tm.tm_isdst = -1;
    return static_cast<int64_t>(mktime(&tm));
}
