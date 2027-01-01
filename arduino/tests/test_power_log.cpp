// Журнал і звіт: g++ -I../HomeLightBot test_power_log.cpp ../HomeLightBot/power_log.cpp
#include "../HomeLightBot/power_log.h"
#include "check.h"

static PowerLog g;

static int64_t d29(int h, int m) { return at(2026, 12, 29, h, m); }
static void add(LogState s, int64_t ts) { plog_add(g, s, ts); }
static void outage(int64_t from, int64_t to) { add(LogState::Off, from); add(LogState::On, to); }

static std::string report(int64_t now, LogReport kind = LogReport::Today)
{
    char buf[2048];
    plog_report(g, now, kind, buf, sizeof(buf));
    std::string s = buf;
    for (const char *tag : {"<b>", "</b>"}) {
        for (size_t p; (p = s.find(tag)) != std::string::npos;) {
            s.erase(p, strlen(tag));
        }
    }
    return s;
}

// Блок «Сьогодні» без заголовка
static std::string today(int64_t now)
{
    const std::string s = report(now);
    return s.substr(s.find("\n\n") + 2);
}

static std::string dump()
{
    std::string s;
    for (size_t i = 0; i < g.n; i++) {
        const time_t t = static_cast<time_t>(plog_ts(g.rec[i]));
        struct tm tm;
        localtime_r(&t, &tm);
        char b[32];
        strftime(b, sizeof(b), "%d %H:%M", &tm);
        static const char *const kS[] = {"-", "+", "?"};
        s += std::string(s.empty() ? "" : ", ") + b + kS[static_cast<int>(plog_state(g.rec[i]))];
    }
    return s;
}

static void sample()
{
    g.n = 0;
    add(LogState::On, at(2026, 12, 19, 0, 0));
    static const int k[][5] = {{19, 8, 0, 15, 50}, {20, 10, 0, 17, 30}, {21, 9, 0, 16, 30}, {23, 6, 0, 20, 0}, {24, 8, 0, 14, 30},
                               {25, 10, 0, 16, 30}, {26, 12, 0, 18, 30}, {27, 9, 0, 15, 30}, {28, 17, 0, 23, 30}, {29, 2, 30, 12, 0}};
    for (const auto &o : k) {
        outage(at(2026, 12, o[0], o[1], o[2]), at(2026, 12, o[0], o[3], o[4]));
    }
    add(LogState::Off, d29(13, 30));
}

static PlogBoot boot(bool on, uint8_t flag, int64_t boot_ts, int64_t off_ts, int64_t on_ts, int64_t alive)
{
    PlogBoot b = {};
    b.on = on;
    b.flag = flag;
    b.boot_ts = boot_ts;
    b.off_ts = off_ts;
    b.on_ts = on_ts;
    b.alive_ts = alive;
    return b;
}

int main()
{
    kyiv_tz();
    sample();
    check_eq("зразок", report(d29(18, 33)),
             "📊 Звіт відключень за сьогодні\n\n🟢 Було 4 год (22 %)\n🔴 Не було 14 год 33 хв (78 %)\nВимикали 2 рази");
    check_eq("щоденний", report(d29(18, 33), LogReport::Daily),
             "📊 Щоденний звіт\nСьогодні, 29.12\n\n🟢 Було 4 год (22 %)\n🔴 Не було 14 год 33 хв (78 %)\nВимикали 2 рази");
    check_eq("тижневий", report(d29(18, 33), LogReport::Weekly),
             "📊 Тижневий звіт\n7 днів: 22.12–29.12\n\n🟢 Було 107 год (64 %)\n🔴 Не було 61 год (36 %)\nВимикали 8 разів, найдовше — 14 год (23.12)");
    check_eq("місячний", report(d29(18, 33), LogReport::Monthly),
             "📊 Місячний звіт\nГрудень, дані з 19.12\n\n🟢 Було 175 год (68 %)\n🔴 Не було 84 год (32 %)\nВимикали 11 разів, найдовше — 14 год (23.12)");
    check("сьогодні 2", plog_count(g, plog_day_start(d29(18, 33)), d29(18, 33)) == 2);
    check("місяць 11", plog_count(g, plog_month_start(d29(18, 33)), d29(18, 33)) == 11);
    check("попереднє 02:30", plog_last_outage(g, false) == d29(2, 30));
    add(LogState::On, d29(22, 2));
    check("останнє 13:30", plog_last_outage(g, true) == d29(13, 30));

    const int64_t d28 = at(2026, 12, 28, 0, 0);
    g.n = 0; add(LogState::On, d28); add(LogState::Off, at(2026, 12, 28, 23, 30));
    check_eq("немає з учора", today(d29(2, 0)), "🔴 Не було 2 год (100 %)\nВимкнули ще 28.12 о 23:30");
    check("північ: лічильник з нуля", plog_count(g, plog_day_start(d29(0, 0)), d29(0, 0)) == 0);
    add(LogState::On, d29(3, 30));
    check_eq("через північ", today(d29(4, 0)), "🟢 Було 30 хв (12 %)\n🔴 Не було 3 год 30 хв (88 %)\nВимкнули ще 28.12 о 23:30");
    check("30 хв учора", today(at(2026, 12, 28, 23, 59)).find("Не було 29 хв") != std::string::npos);
    g.n = 0; add(LogState::On, at(2026, 10, 1, 0, 0));
    check_eq("зимовий час", today(at(2026, 10, 25, 12, 0)), "🟢 Було 13 год (100 %)\nНе вимикали");
    g.n = 0; add(LogState::On, at(2027, 3, 1, 0, 0));
    check_eq("літній час", today(at(2027, 3, 28, 12, 0)), "🟢 Було 11 год (100 %)\nНе вимикали");
    g.n = 0; add(LogState::On, d28); outage(d29(10, 0), d29(10, 3));
    check_eq("3 хв", today(d29(18, 0)), "🟢 Було 17 год 57 хв (100 %)\n🔴 Не було 3 хв (менше 1 %)\nВимикали 1 раз");
    g.n = 0; add(LogState::On, d28); plog_boot(g, boot(true, 0, d29(12, 0), 0, d28, d29(9, 55)));
    check_eq("плата не працювала", today(d29(18, 0)), "🟢 Було 15 год 55 хв (100 %)\n⚪ Немає даних 2 год 5 хв\nНе вимикали");
    g.n = 0; add(LogState::On, d28); add(LogState::Off, d29(13, 30));
    plog_boot(g, boot(true, 1, d29(22, 2), d29(13, 30), d28, d29(19, 55)));
    check_eq("сів акумулятор", today(d29(23, 0)), "🟢 Було 14 год 28 хв (63 %)\n🔴 Не було 8 год 32 хв (37 %)\nВимикали 1 раз");
    g.n = 0; add(LogState::On, d28); add(LogState::NoData, d29(10, 20)); add(LogState::On, d29(11, 0));
    check_eq("пауза", today(d29(18, 0)), "🟢 Було 17 год 20 хв (100 %)\n⚪ Немає даних 40 хв\nНе вимикали");
    g.n = 0;
    check_eq("порожній", report(d29(18, 0)), "📊 Звіт відключень за сьогодні\n\nДаних ще немає");
    add(LogState::On, d29(12, 0));
    check("дані з 12:00", report(d29(18, 0)) == "📊 Звіт відключень за сьогодні\nДані з 12:00\n\n🟢 Було 6 год (100 %)\nНе вимикали" &&
          report(d29(18, 0), LogReport::Weekly).find("7 днів: 22.12–29.12, дані з 29.12\n\n🟢 Було 6 год") != std::string::npos);

    // Запуск плати: що дописати
    const int64_t noon = d29(12, 0);
    g.n = 0; { PlogBoot b = boot(true, 0, noon, 0, d28, 0); b.since_ts = d28; plog_boot(g, b); }
    check_eq("перший запуск, є", dump(), "28 00:00+");
    g.n = 0; { PlogBoot b = boot(false, 1, noon, d29(9, 0), d28, 0); b.since_ts = d29(9, 0); plog_boot(g, b); }
    check_eq("перший запуск, немає", dump(), "29 09:00-");
    g.n = 0; plog_boot(g, boot(true, 1, noon, d29(9, 0), d28, 0));
    check_eq("перший запуск, дали без нас", dump(), "29 09:00-, 29 12:00+");
    g.n = 0; plog_boot(g, boot(false, 1, noon, 0, 0, 0));
    check_eq("перший запуск, початок невідомий", dump(), "29 12:00-");
    g.n = 0; add(LogState::On, d28); plog_boot(g, boot(false, 2, noon, d29(11, 59), d28, d29(11, 55)));
    check_eq("перезапуск, вимкнення не підтверджене", dump(), "28 00:00+, 29 11:59-");
    g.n = 0; add(LogState::On, d28); plog_boot(g, boot(true, 2, noon, d29(11, 59), d28, d29(11, 55)));
    check_eq("те саме, світло вже є", dump(), "28 00:00+, 29 11:59-, 29 12:00+");
    g.n = 0; add(LogState::Off, d29(9, 0)); plog_boot(g, boot(true, 0, noon, d29(9, 0), d29(11, 59), d29(11, 55)));
    check_eq("перезапуск, поява не підтверджена", dump(), "29 09:00-, 29 11:59+");
    g.n = 0; add(LogState::Off, d29(9, 0)); plog_boot(g, boot(false, 1, noon, d29(9, 0), d28, d29(11, 55)));
    check_eq("перезапуск посеред відключення", dump(), "29 09:00-");
    g.n = 0; add(LogState::On, d28); plog_boot(g, boot(true, 0, noon, 0, d28, d29(11, 46)));
    check_eq("перерва до 15 хв", dump(), "28 00:00+");
    g.n = 0; add(LogState::On, d28); plog_boot(g, boot(false, 0, noon, 0, d28, d29(9, 0)));
    check_eq("не працювала, тепер немає", dump(), "28 00:00+, 29 09:00?, 29 12:00-");
    g.n = 0; add(LogState::On, d28); add(LogState::NoData, d29(10, 0));
    { PlogBoot b = boot(false, 2, noon, d29(10, 0), d28, d29(11, 0)); b.frozen = true; plog_boot(g, b); }
    check_eq("пауза триває", dump(), "28 00:00+, 29 10:00?");

    // Межі журналу
    g.n = 0;
    for (int i = 0; i < 1000; i++) {
        add(i % 2 ? LogState::On : LogState::Off, d28 + i * 60);
    }
    check("не більше 400", g.n == kLogMax && plog_ts(g.rec[kLogMax - 1]) == d28 + 999 * 60);
    check("той самий стан не дублюємо", !plog_add(g, LogState::On, d29(20, 0)));
    check("годинник назад", plog_add(g, LogState::Off, d28) && plog_ts(g.rec[kLogMax - 1]) == d28 + 999 * 60);
    check("час невідомий", !plog_add(g, LogState::On, 0));
    return finish("power_log");
}
