#include "sched_calc.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <initializer_list>

static struct tm local(int64_t ts)
{
    const time_t t = static_cast<time_t>(ts);
    struct tm tm;
    localtime_r(&t, &tm);
    return tm;
}

int64_t sched_midnight(int64_t ts, int day_offset)
{
    struct tm tm = local(ts);
    tm.tm_mday += day_offset;
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return static_cast<int64_t>(mktime(&tm));
}

// Кінець проміжку, що починається з i («можливо» — окремим проміжком)
static int run_end(const uint8_t *half, int i)
{
    int j = i;
    while (j < kSchedHalves && half[j] == half[i]) {
        j++;
    }
    return j;
}

// false — не вмістилося: рядок лишається без обрізаного хвоста й незакритих тегів
static bool add_run(char *buf, size_t size, size_t *n, int i, int j, bool maybe, bool bold)
{
    const int w = snprintf(buf + *n, size - *n, "%s%s%02d:%02d–%02d:%02d%s%s", *n ? ", " : "", bold ? "<b>" : "", i / 2,
                           (i % 2) * 30, j / 2, (j % 2) * 30, maybe ? " (можливо)" : "", bold ? "</b>" : "");
    if (w < 0 || static_cast<size_t>(w) >= size - *n) {
        buf[*n] = '\0';
        return false;
    }
    *n += static_cast<size_t>(w);
    return true;
}

void sched_day_text(const uint8_t *half, const uint8_t *old, char *buf, size_t size, int *off_min)
{
    buf[0] = '\0';
    size_t n = 0;
    int mins = 0;
    bool fits = true;
    for (int i = 0, j; i < kSchedHalves; i = j) {
        j = run_end(half, i);
        if (!sched_is_off(half[i])) {
            continue;
        }
        mins += (j - i) * 30;
        const bool same = old && old[i] == half[i] && (i == 0 || old[i - 1] != old[i]) && run_end(old, i) == j;
        fits = fits && add_run(buf, size, &n, i, j, half[i] == kSlotMaybe, old && !same);
    }
    if (off_min) {
        *off_min = mins;
    }
}

void sched_removed_text(const uint8_t *half, const uint8_t *old, char *buf, size_t size)
{
    buf[0] = '\0';
    size_t n = 0;
    for (int i = 0, j; i < kSchedHalves; i = j) {
        j = run_end(old, i);
        bool left = !sched_is_off(old[i]);
        for (int k = i; k < j && !left; k++) {
            left = sched_is_off(half[k]);
        }
        if (!left && !add_run(buf, size, &n, i, j, old[i] == kSlotMaybe, false)) {
            break;
        }
    }
}

uint8_t sched_slot_at(const SchedDay *days, int64_t ts)
{
    const struct tm tm = local(ts);
    const int idx = tm.tm_hour * 2 + (tm.tm_min >= 30 ? 1 : 0);
    const int64_t mid = sched_midnight(ts, 0);
    for (int i = 0; i < kSchedDays; i++) {
        if (days[i].midnight != 0 && days[i].midnight == mid) {
            return days[i].half[idx];
        }
    }
    return kSlotNone;
}

int64_t sched_slot_start(int64_t ts)
{
    struct tm tm = local(ts);
    tm.tm_min = tm.tm_min >= 30 ? 30 : 0;
    tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return static_cast<int64_t>(mktime(&tm));
}

int64_t sched_block_end(const SchedDay *days, int64_t ts, int64_t *known)
{
    int64_t t = sched_slot_start(ts);
    const uint8_t kind = sched_slot_at(days, t);   // «вимкнуть» і «можливо вимкнуть» — різні проміжки
    for (int i = 0; i < kSchedHalves * kSchedDays; i++, t += kSchedHalfSec) {
        const uint8_t s = sched_slot_at(days, t);
        if (s != kind && s != kSlotNone) {
            return t;
        }
        if (s == kSlotNone) {
            if (known) {
                *known = i > 0 ? t : 0;
            }
            return 0;
        }
    }
    return 0;
}

// Перша півгодина без світла поспіль; 0 — невідомо
int64_t sched_block_start(const SchedDay *days, int64_t ts)
{
    int64_t t = sched_slot_start(ts);
    for (int i = 0; i < kSchedHalves * kSchedDays; i++) {
        if (sched_slot_at(days, t - kSchedHalfSec) != sched_slot_at(days, t)) {
            return t;   // до відомого графіка — рахуємо від його початку
        }
        t -= kSchedHalfSec;
    }
    return 0;
}

SchedVerdict sched_classify(const SchedDay *days, int64_t ts)
{
    SchedVerdict v = {};
    if (ts <= 0 || sched_slot_at(days, ts) == kSlotNone) {
        v.kind = SchedKind::Unknown;
        return v;
    }
    // Фактично вимикають не секунда в секунду: раніше за графік — так; після його кінця світло вже мало бути
    const int64_t probes[] = {ts, ts + kSchedTolSec};
    for (const uint8_t want : {kSlotOff, kSlotMaybe}) {
        for (int64_t p : probes) {
            if (sched_slot_at(days, p) == want) {
                v.kind = want == kSlotOff ? SchedKind::Planned : SchedKind::Possible;
                v.until_ts = sched_block_end(days, p, &v.known_ts);
                v.from_ts = sched_block_start(days, p);
                return v;
            }
        }
    }
    v.kind = SchedKind::Unplanned;
    return v;
}

int64_t sched_ended_block(const SchedDay *days, int64_t after, int64_t now)
{
    for (int64_t t = sched_slot_start(now); t > after; t -= kSchedHalfSec) {
        const uint8_t s = sched_slot_at(days, t);
        if (s == kSlotNone) {
            break;
        }
        if (s == kSlotOn && sched_is_off(sched_slot_at(days, t - kSchedHalfSec))) {
            return t;
        }
    }
    return 0;
}

int sched_day_diff(int64_t a, int64_t b)
{
    return static_cast<int>(lround(static_cast<double>(sched_midnight(b, 0) - sched_midnight(a, 0)) / 86400.0));
}

static void hhmm(int64_t ts, bool end, char *buf, size_t size)
{
    const struct tm tm = local(ts);
    strftime(buf, size, "%H:%M", &tm);
    if (end && !strcmp(buf, "00:00")) {
        snprintf(buf, size, "24:00");   // кінець доби — як у графіку ДТЕК
    }
}

void sched_clock_text(int64_t ts, int64_t now, char *buf, size_t size)
{
    buf[0] = '\0';
    if (ts <= 0) {
        return;
    }
    const struct tm tm = local(ts);
    const int days = sched_day_diff(ts, now);
    strftime(buf, size, days == 1 ? "%H:%M учора" : days > 1 ? "%H:%M %d.%m" : "%H:%M", &tm);
}

// «13:00–22:00»
static void range(int64_t from, int64_t to, char *buf, size_t size)
{
    char a[8];
    char b[8];
    hhmm(from, false, a, sizeof(a));
    hhmm(to, true, b, sizeof(b));
    snprintf(buf, size, "%s–%s", a, b);
}

void sched_window_text(int64_t from, int64_t until, bool possible, char *buf, size_t size)
{
    const char *what = possible ? "Можливо, без світла" : "Орієнтовний час відключення";
    char r[24];
    if (until > 0) {
        range(from, until, r, sizeof(r));
        snprintf(buf, size, "⏳ %s: %s (за графіком)", what, r);
    } else {
        hhmm(from, false, r, sizeof(r));
        snprintf(buf, size, "⏳ %s: з %s, до котрої — ще невідомо", what, r);
    }
}

static bool hint_off(const SchedHintIn &in, char *buf, size_t size)
{
    const SchedVerdict v = sched_classify(in.days, in.now);
    if (v.kind == SchedKind::Planned || v.kind == SchedKind::Possible) {
        sched_window_text(v.from_ts, v.until_ts, v.kind == SchedKind::Possible, buf, size);
        return true;
    }
    const int64_t end = in.off_ts > 0 ? sched_ended_block(in.days, in.off_ts, in.now) : 0;
    if (end > 0) {
        char t[32];
        sched_clock_text(end, in.now, t, sizeof(t));
        snprintf(buf, size, "⏳ За графіком мали дати о %s", t);
    } else {
        snprintf(buf, size, "⏳ Не за графіком, коли дадуть — невідомо");
    }
    return true;
}

static bool hint_on(const SchedHintIn &in, char *buf, size_t size)
{
    char r[24];
    int64_t t = sched_slot_start(in.now);
    const uint8_t cur = sched_slot_at(in.days, t);
    if (sched_is_off(cur)) {   // за графіком світла зараз не мало бути
        int64_t known = 0;
        int64_t end = sched_block_end(in.days, t, &known);
        end = end > 0 ? end : known;
        if (end - in.now > kSchedTolSec) {
            range(sched_block_start(in.days, t), end, r, sizeof(r));
            snprintf(buf, size, cur == kSlotOff ? "⏳ За графіком %s без світла, тож можуть вимкнути"
                                                : "⏳ За графіком %s можуть вимкнути", r);
            return true;
        }
        t = end;
    }
    for (int i = 0; t > 0 && i < kSchedHalves * kSchedDays; i++, t += kSchedHalfSec) {
        const uint8_t s = sched_slot_at(in.days, t);
        if (s == kSlotNone) {
            return false;
        }
        if (!sched_is_off(s)) {
            continue;
        }
        int64_t known = 0;
        const int64_t end = sched_block_end(in.days, t, &known);
        range(t, end > 0 ? end : known, r, sizeof(r));
        char day[24] = "";
        const int diff = sched_day_diff(in.now, t);
        if (diff == 1) {
            snprintf(day, sizeof(day), "завтра ");
        } else if (diff > 1) {
            const struct tm tm = local(t);
            strftime(day, sizeof(day), "%d.%m ", &tm);
        }
        snprintf(buf, size, "⏳ %s вимкнення: %s%s (за графіком)", s == kSlotOff ? "Наступне" : "Можливе", day, r);
        return true;
    }
    return false;
}

bool sched_hint(const SchedHintIn &in, char *buf, size_t size)
{
    buf[0] = '\0';
    if (in.emerg & (kSchedEmergAvar | kSchedEmergExtra)) {
        snprintf(buf, size, "⏳ %s відключення, графік не діє",
                 !(in.emerg & kSchedEmergAvar) ? "Екстрені" : (in.emerg & kSchedEmergExtra) ? "Аварійні та екстрені"
                                                                                            : "Аварійні");
        return true;
    }
    if (!in.has_group || in.now <= 0 || sched_slot_at(in.days, in.now) == kSlotNone) {
        return false;
    }
    return in.power_on ? hint_on(in, buf, size) : hint_off(in, buf, size);
}
