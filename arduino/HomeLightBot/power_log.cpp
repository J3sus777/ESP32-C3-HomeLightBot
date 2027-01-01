#include "power_log.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>

bool plog_add(PowerLog &l, LogState st, int64_t ts)
{
    if (ts < kLogEpoch || ts - kLogEpoch >= (1LL << 30)) {
        return false;
    }
    if (l.n > 0) {
        const uint32_t last = l.rec[l.n - 1];
        if (plog_state(last) == st) {
            return false;
        }
        if (ts < plog_ts(last)) {
            ts = plog_ts(last);   // годинник підвели назад — порядок не ламаємо
        }
    }
    if (l.n == kLogMax) {
        memmove(l.rec, l.rec + 1, (kLogMax - 1) * sizeof(l.rec[0]));
        l.n--;
    }
    l.rec[l.n++] = static_cast<uint32_t>(ts - kLogEpoch) << 2 | static_cast<uint32_t>(st);
    return true;
}

static LogState last_state(const PowerLog &l) { return plog_state(l.rec[l.n - 1]); }
static int64_t last_ts(const PowerLog &l) { return plog_ts(l.rec[l.n - 1]); }

void plog_boot(PowerLog &l, const PlogBoot &b)
{
    const LogState cur = b.on ? LogState::On : LogState::Off;
    if (l.n == 0) {   // журналу ще немає: поточний стан із відомим початком
        if (b.flag && b.off_ts > 0) {
            plog_add(l, LogState::Off, b.off_ts);
        }
        const bool came_back = b.on && b.flag;   // світло дали, поки плата не працювала
        plog_add(l, cur, came_back || b.since_ts <= 0 ? b.boot_ts : b.since_ts);
        return;
    }
    const bool in_pause = last_state(l) == LogState::NoData;   // світло змінилося під час паузи
    if (in_pause && b.frozen) {
        return;   // поточний стан допише кінець паузи
    }
    if (!in_pause) {
        // Плата перезапустилася, поки зміна підтверджувалася: журнал відстав від NVS
        if (last_state(l) == LogState::On && b.off_ts > last_ts(l) && (b.flag || b.on_ts >= b.off_ts)) {
            plog_add(l, b.frozen ? LogState::NoData : LogState::Off, b.off_ts);
        }
        if (last_state(l) == LogState::Off && !b.flag && b.on_ts > last_ts(l)) {
            plog_add(l, b.frozen ? LogState::NoData : LogState::On, b.on_ts);
        }
        if (last_state(l) == LogState::NoData) {
            return;
        }
        if (last_state(l) == LogState::On && b.alive_ts > 0 && b.boot_ts - b.alive_ts > kLogGapSec) {
            plog_add(l, LogState::NoData, b.alive_ts);
            if (b.frozen && !b.on) {
                return;
            }
            plog_add(l, cur, b.boot_ts);
            return;
        }
    }
    if (last_state(l) != cur) {   // світла не було — отже, не було й поки плата не працювала
        plog_add(l, b.frozen ? LogState::NoData : cur, b.boot_ts);
    }
}

unsigned plog_count(const PowerLog &l, int64_t from, int64_t to)
{
    unsigned n = 0;
    for (size_t i = 0; i < l.n; i++) {
        const int64_t ts = plog_ts(l.rec[i]);
        n += plog_state(l.rec[i]) == LogState::Off && ts >= from && ts <= to;
    }
    return n;
}

int64_t plog_last_outage(const PowerLog &l, bool power_on)
{
    size_t i = l.n;
    if (!power_on && i > 0 && last_state(l) == LogState::Off) {
        i--;   // поточне
    }
    while (i > 0) {
        i--;
        if (plog_state(l.rec[i]) == LogState::Off) {
            return plog_ts(l.rec[i]);
        }
    }
    return 0;
}

static int64_t day_start(int64_t ts, bool month)
{
    const time_t t = static_cast<time_t>(ts);
    struct tm tm;
    localtime_r(&t, &tm);
    if (month) {
        tm.tm_mday = 1;
    }
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return static_cast<int64_t>(mktime(&tm));
}

int64_t plog_day_start(int64_t ts) { return day_start(ts, false); }
int64_t plog_month_start(int64_t ts) { return day_start(ts, true); }

// ---------------------------------------------------------------------------
// Звіт
// ---------------------------------------------------------------------------
static void append(char *buf, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void append(char *buf, size_t size, const char *fmt, ...)
{
    const size_t n = strlen(buf);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + n, size - n, fmt, ap);
    va_end(ap);
}

static void append_time(char *buf, size_t size, const char *fmt, int64_t ts)
{
    const time_t t = static_cast<time_t>(ts);
    struct tm tm;
    localtime_r(&t, &tm);
    const size_t n = strlen(buf);
    if (strftime(buf + n, size - n, fmt, &tm) == 0) {
        buf[n] = '\0';   // не вмістилося
    }
}

// Рахуємо за годинником: з 13:30 до 18:33 — рівно 5 год 3 хв, хоч би які були секунди
static int64_t minute(int64_t ts) { return ts / 60; }

// "14 год 33 хв"; від доби — лише години: "107 год"
static void append_span(char *buf, size_t size, int64_t min)
{
    if (min >= 24 * 60) {
        append(buf, size, "%ld год", static_cast<long>((min + 30) / 60));
    } else if (min >= 60 && min % 60) {
        append(buf, size, "%d год %d хв", static_cast<int>(min / 60), static_cast<int>(min % 60));
    } else if (min >= 60) {
        append(buf, size, "%d год", static_cast<int>(min / 60));
    } else if (min > 0) {
        append(buf, size, "%d хв", static_cast<int>(min));
    } else {
        append(buf, size, "менше хвилини");
    }
}

static void append_share(char *buf, size_t size, const char *what, int64_t min, int pct)
{
    if (min <= 0) {
        return;
    }
    append(buf, size, "\n%s ", what);
    append_span(buf, size, min);
    if (pct > 0) {
        append(buf, size, " (%d %%)", pct);
    } else {
        append(buf, size, " (менше 1 %%)");
    }
}

static void append_period(char *buf, size_t size, const PowerLog &l, int64_t from, int64_t now, bool today)
{

    int64_t sum[4] = {};          // хвилини за станом
    unsigned cnt = 0;
    int64_t longest = -1;
    int64_t longest_ts = 0;
    int64_t earlier = 0;          // відключення, що почалося до періоду
    for (size_t i = 0; i < l.n; i++) {
        const int64_t a = plog_ts(l.rec[i]);
        int64_t b = i + 1 < l.n ? plog_ts(l.rec[i + 1]) : now;
        b = b > now ? now : b;
        if (a > now || b < from) {
            continue;
        }
        const LogState st = plog_state(l.rec[i]);
        const int64_t span = minute(b) - minute(a > from ? a : from);
        sum[static_cast<int>(st) & 3] += span;
        if (st != LogState::Off) {
            continue;
        }
        if (a >= from) {
            cnt++;
            if (minute(b) - minute(a) > longest) {
                longest = minute(b) - minute(a);
                longest_ts = a;
            }
        } else if (span > 0) {
            earlier = a;
        }
    }
    const int64_t on = sum[static_cast<int>(LogState::On)];
    const int64_t off = sum[static_cast<int>(LogState::Off)];
    const int64_t none = sum[static_cast<int>(LogState::NoData)];
    const int64_t known = on + off;   // відсоток — лише від часу, за який є дані
    const int off_pct = known > 0 ? static_cast<int>((off * 200 + known) / (known * 2)) : 0;
    append_share(buf, size, "🟢 Було", on, 100 - off_pct);
    append_share(buf, size, "🔴 Не було", off, off_pct);
    if (none > 0) {
        append(buf, size, "\n⚪ Немає даних ");
        append_span(buf, size, none);
    }
    if (cnt > 0) {
        const unsigned d = cnt % 10;
        const unsigned h = cnt % 100;
        append(buf, size, "\nВимикали %u %s", cnt, d >= 2 && d <= 4 && (h < 12 || h > 14) ? "рази" : d == 1 && h != 11 ? "раз" : "разів");
        if (!today) {
            append(buf, size, ", найдовше — ");
            append_span(buf, size, longest);
            append_time(buf, size, " (%d.%m)", longest_ts);
        }
    } else if (earlier) {
        append_time(buf, size, "\nВимкнули ще %d.%m о %H:%M", earlier);
    } else if (known > 0) {
        append(buf, size, "\nНе вимикали");
    }
}

void plog_report(const PowerLog &l, int64_t now, LogReport kind, char *buf, size_t size)
{
    static const char *const kTitles[] = {"Звіт відключень за сьогодні", "Щоденний звіт", "Тижневий звіт", "Місячний звіт"};
    static const char *const kMonths[] = {"Січень", "Лютий", "Березень", "Квітень", "Травень", "Червень",
                                          "Липень", "Серпень", "Вересень", "Жовтень", "Листопад", "Грудень"};
    snprintf(buf, size, "📊 <b>%s</b>\n", kTitles[static_cast<int>(kind)]);
    if (l.n == 0) {
        append(buf, size, "\nДаних ще немає");
        return;
    }
    const bool today = kind == LogReport::Today || kind == LogReport::Daily;
    const time_t t = static_cast<time_t>(now);
    struct tm tm;
    localtime_r(&t, &tm);
    int64_t from = plog_day_start(now);
    if (kind == LogReport::Daily) {
        append_time(buf, size, "Сьогодні, %d.%m", now);
    } else if (kind == LogReport::Weekly) {
        tm.tm_mday -= 7;   // та сама година тиждень тому
        tm.tm_isdst = -1;
        from = static_cast<int64_t>(mktime(&tm));
        append_time(buf, size, "7 днів: %d.%m", from);
        append_time(buf, size, "–%d.%m", now);
    } else if (kind == LogReport::Monthly) {
        from = plog_month_start(now);
        append(buf, size, "%s", kMonths[tm.tm_mon]);
    }
    const int64_t first = plog_ts(l.rec[0]);
    if (minute(first) > minute(from)) {   // журнал коротший за період
        append(buf, size, kind == LogReport::Today ? "Дані з " : ", дані з ");
        append_time(buf, size, today ? "%H:%M" : "%d.%m", first);
        append(buf, size, "\n");
    } else if (kind != LogReport::Today) {
        append(buf, size, "\n");
    }
    append_period(buf, size, l, from, now, today);
}
