#include "power_log.h"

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
