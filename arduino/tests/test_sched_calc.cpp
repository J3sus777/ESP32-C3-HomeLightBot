// Рядок ⏳: g++ -I../HomeLightBot test_sched_calc.cpp ../HomeLightBot/sched_calc.cpp
#include "../HomeLightBot/sched_calc.h"
#include "check.h"

static void fill(SchedDay &d, int y, int mo, int day)
{
    d.midnight = at(y, mo, day, 0, 0);
    memset(d.half, kSlotOn, sizeof(d.half));
}

static void off(SchedDay &d, int from_half, int to_half, uint8_t kind = kSlotOff)
{
    for (int i = from_half; i < to_half; i++) {
        d.half[i] = kind;
    }
}

static std::string hint(const SchedDay *days, bool on, int64_t off_ts, int64_t now, uint8_t emerg = 0, bool group = true)
{
    char buf[200];
    const bool ok = sched_hint({on, off_ts, now, emerg, group, days}, buf, sizeof(buf));
    return ok ? buf : "(немає)";
}

int main()
{
    kyiv_tz();
    SchedDay a[kSchedDays] = {};   // лише 29.12
    fill(a[0], 2026, 12, 29);
    off(a[0], 5, 24);
    off(a[0], 26, 44);
    off(a[0], 47, 48);
    SchedDay b[kSchedDays] = {};   // і 30.12
    b[0] = a[0];
    fill(b[1], 2026, 12, 30);
    off(b[1], 0, 7);
    off(b[1], 34, 38, kSlotMaybe);
    const auto t = [](int h, int m) { return at(2026, 12, 29, h, m); };
    const auto t30 = [](int h, int m) { return at(2026, 12, 30, h, m); };

    check_eq("12:50", hint(a, false, t(12, 50), t(12, 50)), "⏳ Орієнтовний час відключення: 13:00–22:00 (за графіком)");
    check_eq("12:20", hint(a, false, t(12, 20), t(12, 20)), "⏳ Не за графіком, коли дадуть — невідомо");
    check_eq("13:05", hint(a, false, t(12, 20), t(13, 5)), "⏳ Орієнтовний час відключення: 13:00–22:00 (за графіком)");
    check_eq("22:05", hint(a, false, t(13, 30), t(22, 5)), "⏳ За графіком мали дати о 22:00");
    check_eq("22:10", hint(a, false, t(22, 10), t(22, 10)), "⏳ Не за графіком, коли дадуть — невідомо");
    check_eq("23:30", hint(a, false, t(23, 30), t(23, 30)), "⏳ Орієнтовний час відключення: з 23:30, до котрої — ще невідомо");
    check_eq("20:00", hint(a, true, 0, t(20, 0)), "⏳ За графіком 13:00–22:00 без світла, тож можуть вимкнути");
    check_eq("21:50", hint(a, true, 0, t(21, 50)), "⏳ Наступне вимкнення: 23:30–24:00 (за графіком)");
    check_eq("23:30 обидва дні", hint(b, false, t(23, 30), t(23, 30)), "⏳ Орієнтовний час відключення: 23:30–03:30 (за графіком)");
    check_eq("30.12 03:40", hint(b, false, t(23, 30), t30(3, 40)), "⏳ За графіком мали дати о 03:30");
    check_eq("30.12 17:10", hint(b, false, t30(17, 10), t30(17, 10)), "⏳ Можливо, без світла: 17:00–19:00 (за графіком)");

    // Решта умов розділу 4
    check_eq("екстрені, немає", hint(a, false, t(13, 30), t(13, 30), kSchedEmergExtra), "⏳ Екстрені відключення, графік не діє");
    check_eq("аварійні, є", hint(a, true, 0, t(13, 30), kSchedEmergAvar), "⏳ Аварійні відключення, графік не діє");
    check_eq("обидва", hint(a, true, 0, t(13, 30), kSchedEmergAvar | kSchedEmergExtra), "⏳ Аварійні та екстрені відключення, графік не діє");
    check_eq("екстрені без черги", hint(a, false, 0, t(13, 30), kSchedEmergExtra, false), "⏳ Екстрені відключення, графік не діє");
    check_eq("без черги", hint(a, false, t(13, 30), t(13, 30), 0, false), "(немає)");
    check_eq("без графіка", hint(a, false, t(23, 30), t30(0, 10)), "(немає)");
    check_eq("можливе, є світло", hint(b, true, 0, t30(17, 10)), "⏳ За графіком 17:00–19:00 можуть вимкнути");
    check_eq("наступне можливе", hint(b, true, 0, t30(12, 0)), "⏳ Можливе вимкнення: 17:00–19:00 (за графіком)");
    check_eq("більше немає", hint(b, true, 0, t30(20, 0)), "(немає)");
    check_eq("наступне через північ", hint(b, true, 0, t(22, 2)), "⏳ Наступне вимкнення: 23:30–03:30 (за графіком)");
    check_eq("23:35 без графіка на завтра", hint(a, true, 0, t(23, 35)), "⏳ За графіком 23:30–24:00 без світла, тож можуть вимкнути");
    check_eq("вчорашній кінець", hint(b, false, t(20, 0), t30(5, 0)), "⏳ За графіком мали дати о 03:30");

    SchedDay c[kSchedDays] = {};
    fill(c[0], 2026, 12, 29);
    fill(c[1], 2026, 12, 30);
    off(c[0], 20, 24);
    off(c[1], 12, 19);
    check_eq("завтрашнє", hint(c, true, 0, t(18, 0)), "⏳ Наступне вимкнення: завтра 06:00–09:30 (за графіком)");
    check_eq("кінець був учора", hint(c, false, t(11, 0), t30(1, 0)), "⏳ За графіком мали дати о 12:00 учора");

    // Перехід на зимовий час: доба 25 год
    SchedDay w[kSchedDays] = {};
    fill(w[0], 2026, 10, 25);
    fill(w[1], 2026, 10, 26);
    off(w[0], 40, 48);
    off(w[1], 0, 4);
    check_eq("зимовий час", hint(w, true, 0, at(2026, 10, 25, 1, 0)), "⏳ Наступне вимкнення: 20:00–02:00 (за графіком)");

    char buf[160];
    sched_window_text(t(13, 0), t(22, 0), false, buf, sizeof(buf));
    check_eq("нагадування", buf, "⏳ Орієнтовний час відключення: 13:00–22:00 (за графіком)");
    sched_window_text(t(23, 30), 0, true, buf, sizeof(buf));
    check_eq("нагадування без кінця", buf, "⏳ Можливо, без світла: з 23:30, до котрої — ще невідомо");

    // Зміни в графіку: зразок із повідомлення
    SchedDay o[2] = {}, n[2] = {};
    fill(o[0], 2026, 12, 29);
    n[0] = o[0];
    off(o[0], 0, 1); off(o[0], 8, 16); off(o[0], 21, 23); off(o[0], 29, 44);
    off(n[0], 0, 1); off(n[0], 7, 16); off(n[0], 21, 22); off(n[0], 29, 43);
    char big[640];
    int mins = 0;
    const auto text = [&](const SchedDay &a, const SchedDay *b) {
        sched_day_text(a.half, b ? b->half : nullptr, big, sizeof(big), &mins);
        return std::string(big);
    };
    const auto gone = [&](const SchedDay &a, const SchedDay &b) {
        sched_removed_text(a.half, b.half, big, sizeof(big));
        return std::string(big);
    };
    check_eq("змінені — жирним", text(n[0], &o[0]), "00:00–00:30, <b>03:30–08:00</b>, <b>10:30–11:00</b>, <b>14:30–21:30</b>");
    check("разом", mins == 12 * 60 + 30);
    check_eq("скорочений — не прибраний", gone(n[0], o[0]), "");
    check_eq("без порівняння", text(n[0], nullptr), "00:00–00:30, 03:30–08:00, 10:30–11:00, 14:30–21:30");
    n[1] = o[0];
    off(n[1], 21, 23, kSlotOn);
    check_eq("прибрали", gone(n[1], o[0]), "10:30–11:30");
    check_eq("решта без змін", text(n[1], &o[0]), "00:00–00:30, 04:00–08:00, 14:30–22:00");
    check_eq("повернули", text(o[0], &n[1]), "00:00–00:30, 04:00–08:00, <b>10:30–11:30</b>, 14:30–22:00");
    n[1] = o[0];
    off(n[1], 30, 32, kSlotOn);
    check_eq("розділили", text(n[1], &o[0]), "00:00–00:30, 04:00–08:00, 10:30–11:30, <b>14:30–15:00</b>, <b>16:00–22:00</b>");
    n[1] = o[0];
    off(n[1], 21, 23, kSlotMaybe);
    check_eq("стало можливим", text(n[1], &o[0]), "00:00–00:30, 04:00–08:00, <b>10:30–11:30 (можливо)</b>, 14:30–22:00");
    off(n[1], 0, 48, kSlotOn);
    check_eq("прибрали все", text(n[1], &o[0]) + gone(n[1], o[0]), "00:00–00:30, 04:00–08:00, 10:30–11:30, 14:30–22:00");
    char tiny[30];
    sched_day_text(n[0].half, o[0].half, tiny, sizeof(tiny));
    check_eq("не вмістилося — без обірваних тегів", tiny, "00:00–00:30");
    return finish("sched_calc");
}
