// Сценарії на справжньому коді прошивки в симуляторі плати (sim/)
#include "sim/sim.h"

#include "check.h"

static const char *const kSched29 = "+++++-------------------++------------------+++-";   // 02:30–12:00, 13:00–22:00, 23:30–24:00
static const char *const kSched30 = "-------+++++++++++++++++++++++++++????++++++++++";   // 00:00–03:30, можливо 17:00–19:00
static const char *const kWifi = "\n📵 Мережа WiFi була відсутня";

static int64_t d29(int h, int m, int s = 0) { return at(2026, 12, 29, h, m, s); }
static int64_t d30(int h, int m, int s = 0) { return at(2026, 12, 30, h, m, s); }

static void wifi(bool on) { W->wifi = on; W->net_since_us = W->now_us; }
static void mains(bool on) { W->power = on; wifi(on); }   // роутер без акумулятора
static void power_at(int64_t t, bool on) { sim_at(t, [on] { W->power = on; }); }
static void mains_at(int64_t t, bool on) { sim_at(t, [on] { mains(on); }); }
static void wifi_at(int64_t t, bool on) { sim_at(t, [on] { wifi(on); }); }
static void say_at(int64_t t, const char *chat, const char *s) { sim_at(t, [=] { sim_say(chat, s); }); }
static void press_at(int64_t t, const char *chat, const char *d) { sim_at(t, [=] { sim_press(chat, d); }); }

static void world(int64_t start, const char *pin = "4321")
{
    sim_reset(start, pin);
    strcpy(W->sched[0], kSched29);
}

static std::string plain(std::string s)
{
    for (const char *tag : {"<b>", "</b>"}) {
        for (size_t p; (p = s.find(tag)) != std::string::npos;) {
            s.erase(p, strlen(tag));
        }
    }
    return s;
}

// Повідомлення в чат від from до to, розділені «|»; службове «Я на зв'язку» пропускаємо
static std::string sent(const char *chat, int64_t from = 0, int64_t to = INT64_MAX)
{
    std::string s;
    for (size_t i = 0; i < W->out_n; i++) {
        const SimOut &o = W->out[i];
        if (strcmp(o.method, "sendMessage") || strcmp(o.chat, chat) || o.t < from || o.t > to || strstr(o.text, "Я на зв'язку")) {
            continue;
        }
        s += (s.empty() ? "" : "|") + plain(o.text);
    }
    return s;
}

static int64_t sent_at(const char *chat, const char *what)
{
    for (size_t i = 0; i < W->out_n; i++) {
        if (!strcmp(W->out[i].method, "sendMessage") && !strcmp(W->out[i].chat, chat) && strstr(W->out[i].text, what)) {
            return W->out[i].t;
        }
    }
    return 0;
}

static size_t count(const char *method, const char *what = "")
{
    size_t n = 0;
    for (size_t i = 0; i < W->out_n; i++) {
        n += !strcmp(W->out[i].method, method) && strstr(W->out[i].body, what);
    }
    return n;
}

static bool has(const std::string &s, const char *what) { return s.find(what) != std::string::npos; }

static size_t g_max_text, g_max_body;
static void run(const char *name, int64_t until)
{
    sim_run(until);
    if (W->errors) {
        check((std::string(name) + ": помилки в журналі, остання: " + W->last_error).c_str(), false);
    }
    g_max_text = W->max_text > g_max_text ? W->max_text : g_max_text;
    g_max_body = W->max_body > g_max_body ? W->max_body : g_max_body;
}

static const char *const kOff1330 = "🔴 13:30 — Світло відсутнє\n💡 Світло було 1 год 30 хв (з 12:00)";
static const char *const kFor1330 = "\n🗓 Вимкнули за графіком\n⏳ Орієнтовний час відключення: 13:00–22:00 (за графіком)";
static const char *const kOn2202 = "🟢 22:02 — Світло присутнє!\n💡 Світла не було 8 год 32 хв (з 13:30)";
static const char *const kFor2202 = "\n🗓 Увімкнули за графіком\n⏳ Наступне вимкнення: 23:30–24:00 (за графіком)";
static std::string S(const char *a, const char *b = "", const char *c = "") { return std::string(a) + b + c; }

static void test_alerts()
{
    world(d29(12, 0));
    power_at(d29(13, 30), false);
    say_at(d29(18, 33), kGroup, "/powerinfo");
    say_at(d29(18, 40), kGroup, "Світло?");
    say_at(d29(18, 40, 3), kGroup, "світло є?");
    power_at(d29(22, 2), true);
    say_at(d29(22, 42), kOwner, "/powerinfo");
    run("за графіком", d29(22, 50));
    check_eq("нагадування", sent(kGroup, d29(12, 25), d29(12, 45)), "⏰ За 30 хв вимкнуть світло\n⏳ Орієнтовний час відключення: 13:00–22:00 (за графіком)");
    check_eq("вимкнули за графіком", sent(kGroup, d29(13, 30), d29(13, 32)), S(kOff1330, kFor1330));
    check_eq("дали за графіком", sent(kGroup, d29(22, 0), d29(22, 4)), S(kOn2202, kFor2202));
    check_eq("/powerinfo без попереднього", sent(kGroup, d29(18, 33), d29(18, 35)),
             "🔴 Світло відсутнє\n🕐 Час вимкнення: 13:30 (5 год 3 хв)\n⏳ Орієнтовний час відключення: 13:00–22:00 (за графіком)\n"
             "📊 К-сть відключень за сьогодні: 1\n\n🗓 Черга 6.1\nГрафік відключень: 02:30–12:00, 13:00–22:00, 23:30–24:00\n"
             "На завтра графік відключень відсутній");
    check_eq("«Світло?» — одна відповідь", sent(kGroup, d29(18, 39), d29(18, 45)),
             "🔴 Світло відсутнє\n🕐 Час вимкнення: 13:30 (5 год 10 хв)\n⏳ Орієнтовний час відключення: 13:00–22:00 (за графіком)");
    check_eq("/powerinfo, світло є", sent(kOwner, d29(22, 42), d29(22, 45)),
             "🟢 Світло присутнє\n🕐 Час увімкнення: 22:02 (40 хв тому)\n⏳ Наступне вимкнення: 23:30–24:00 (за графіком)\n"
             "📊 К-сть відключень за сьогодні: 1\n⏱️ Останнє відключення: 13:30 (9 год 12 хв тому)\n\n🗓 Черга 6.1\n"
             "Графік відключень: 02:30–12:00, 13:00–22:00, 23:30–24:00\nНа завтра графік відключень відсутній");

    // Другий зразок: до цього було відключення о 02:30
    world(d29(0, 0));
    power_at(d29(2, 30), false);
    power_at(d29(12, 0), true);
    power_at(d29(13, 30), false);
    say_at(d29(18, 33), kOwner, "/powerinfo");
    power_at(d29(23, 0), true);
    say_at(d30(0, 1), kOwner, "/powerinfo");
    run("попереднє", d30(0, 5));
    check("попереднє відключення", has(sent(kOwner, d29(18, 33), d29(18, 35)),
          "🕐 Час вимкнення: 13:30 (5 год 3 хв)\n⏳ Орієнтовний час відключення: 13:00–22:00 (за графіком)\n📊 К-сть відключень за сьогодні: 2\n⏱️ Попереднє відключення: 02:30 (16 год 3 хв тому)"));
    check("опівночі з нуля", has(sent(kOwner, d30(0, 1)), "🕐 Час увімкнення: 23:00 учора (1 год 1 хв тому)\n📊 Сьогодні не вимикали\n⏱️ Останнє відключення: 13:30 учора"));
    check("дали пізніше", has(sent(kOwner, d29(23, 0), d29(23, 2)), "🗓 Дали на 1 год пізніше, ніж за графіком"));

    world(d29(12, 0));
    power_at(d29(12, 20), false);
    power_at(d29(12, 40), true);
    power_at(d29(22, 10), false);
    power_at(d29(22, 12), true);
    run("поза графіком", d29(22, 20));
    check_eq("поза графіком", sent(kOwner, d29(12, 20), d29(12, 22)),
             "🔴 12:20 — Світло відсутнє\n💡 Світло було 20 хв (з 12:00)\n⏳ Не за графіком, коли дадуть — невідомо");
    check_eq("після кінця графіка", sent(kOwner, d29(22, 10), d29(22, 11)),
             "🔴 22:10 — Світло відсутнє\n💡 Світло було 9 год 30 хв (з 12:40)\n⏳ Не за графіком, коли дадуть — невідомо");

    world(d29(12, 0));
    W->emergency = true;
    power_at(d29(13, 30), false);
    power_at(d29(15, 0), true);
    run("екстрені", d29(15, 5));
    check_eq("екстрені, немає", sent(kOwner, d29(13, 30), d29(13, 32)), S(kOff1330, "\n⏳ Екстрені відключення, графік не діє"));
    check_eq("екстрені, є", sent(kOwner, d29(15, 0)),
             "🟢 15:00 — Світло присутнє!\n💡 Світла не було 1 год 30 хв (з 13:30)\n⏳ Екстрені відключення, графік не діє");

    for (int tomorrow = 0; tomorrow < 2; tomorrow++) {
        world(d29(22, 30));
        if (tomorrow) {
            strcpy(W->sched[1], kSched30);
        }
        power_at(d29(23, 30), false);
        say_at(d30(0, 0, 30), kOwner, "/powerinfo");
        power_at(d30(3, 30), true);
        run("північ", d30(3, 40));
        check("через північ", has(sent(kOwner, d29(23, 30), d29(23, 32)), tomorrow
              ? "🗓 Вимкнули за графіком\n⏳ Орієнтовний час відключення: 23:30–03:30 (за графіком)"
              : "🗓 Вимкнули за графіком\n⏳ Орієнтовний час відключення: з 23:30, до котрої — ще невідомо"));
        const std::string p = sent(kOwner, d30(0, 0, 30), d30(0, 2));
        check("00:00, немає з учора", has(p, tomorrow
              ? "🕐 Час вимкнення: 23:30 учора (30 хв)\n⏳ Орієнтовний час відключення: 23:30–03:30 (за графіком)\n📊 Сьогодні нових вимкнень не було"
              : "🕐 Час вимкнення: 23:30 учора (30 хв)\n📊 Сьогодні нових вимкнень не було"));
        check("графік після півночі", has(p, tomorrow ? "Графік відключень: 00:00–03:30, 17:00–19:00 (можливо)" : "На сьогодні графік відключень відсутній"));
        check("дали о 03:30", has(sent(kOwner, d30(3, 30)), tomorrow ? "🗓 Увімкнули за графіком\n⏳ Можливе вимкнення: 17:00–19:00 (за графіком)"
                                                                 : "🟢 03:30 — Світло присутнє!\n💡 Світла не було 4 год (з 23:30 учора)"));
    }

    world(d29(12, 0));   // графік змінили: 13:00–22:00 → 14:00–21:30, 23:30–24:00 прибрали
    strcpy(W->sched[1], kSched30);
    sim_at(d29(12, 10), [] {
        strcpy(W->sched[0], "+++++-------------------++++---------------+++++");
        strcpy(W->sched[1], "-------++++++++++++++++++++++++++++++++++++++++-");
    });
    run("графік змінили", d29(12, 50));
    check("графік змінили", has(sent(kOwner) + "|",
             "|🔄 Графік на сьогодні змінили, черга 6.1\n02:30–12:00, 14:00–21:30\nРазом 17 год.\nПрибрали 23:30–24:00\n\n"
             "📅 Графік на завтра змінили, черга 6.1\n00:00–03:30, 23:30–24:00\nРазом 4 год.\nПрибрали 17:00–19:00 (можливо)|"));
    check("жирним — лише змінене", count("sendMessage", "\\n02:30–12:00, <b>14:00–21:30</b>\\n") == 2 &&
          count("sendMessage", "\\n00:00–03:30, <b>23:30–24:00</b>\\n") == 2);

    world(d29(12, 0));   // блимання до 10 с
    power_at(d29(14, 0), false);
    power_at(d29(14, 0, 6), true);
    say_at(d29(14, 1), kOwner, "/powerinfo");
    run("блимання", d29(14, 5));
    check("блимання не сповіщаємо", !has(sent(kOwner), "🔴"));
    check("блимання не рахуємо", has(sent(kOwner), "🕐 Час увімкнення: 12:00 (2 год 1 хв тому)\n⏳ За графіком 13:00–22:00 без світла, тож можуть вимкнути\n📊 Сьогодні не вимикали\n\n"));
}

static void test_offline()
{
    for (int delay : {5, 20, 120}) {   // роутер вимкнувся разом зі світлом
        world(d29(12, 0));
        mains_at(d29(13, 30), false);
        power_at(d29(22, 2), true);
        wifi_at(d29(22, 2) + delay, true);
        run("роутер", d29(22, 10));
        check_eq(("роутер, Wi-Fi через " + std::to_string(delay) + " с").c_str(), sent(kGroup, d29(13, 30)), S(kOn2202, kWifi, kFor2202));
    }
    world(d29(7, 0));   // те саме, а між вимкненням і появою світла в чергу потрапив щоденний графік
    mains_at(d29(7, 30), false);
    mains_at(d29(10, 0), true);
    run("роутер і графік о 08:00", d29(10, 5));
    check("окремо про вимкнення не пишемо", !has(sent(kGroup), "🔴") && has(sent(kGroup), "🟢 10:00"));

    world(d29(12, 0));
    wifi_at(d29(13, 29), false);
    power_at(d29(13, 30), false);
    wifi_at(d29(15, 0), true);
    run("Wi-Fi о 15:00", d29(15, 5));
    check_eq("Wi-Fi о 15:00", sent(kGroup, d29(13, 28)), S(kOff1330, kWifi, kFor1330));
    check("одразу", sent_at(kGroup, "🔴") < d29(15, 1));

    world(d29(12, 0));
    sim_at(d29(13, 29), [] { W->inet = false; });
    power_at(d29(13, 30), false);
    sim_at(d29(14, 10), [] { W->inet = true; });
    run("без інтернету", d29(14, 15));
    check_eq("без інтернету 40 хв", sent(kGroup, d29(13, 28)), S(kOff1330, "\n📵 Інтернет був відсутній", kFor1330));

    world(d29(12, 0));
    wifi_at(d29(13, 30), false);
    power_at(d29(13, 30), false);
    wifi_at(d29(13, 30, 30), true);
    run("Wi-Fi 30 с", d29(13, 35));
    check_eq("Wi-Fi зникав на 30 с", sent(kGroup, d29(13, 28)), S(kOff1330, kFor1330));

    for (int router_off = 0; router_off < 2; router_off++) {   // сів акумулятор
        world(d29(12, 0));
        if (router_off) {
            mains_at(d29(13, 30), false);
        } else {
            power_at(d29(13, 30), false);
        }
        sim_at(d29(20, 0), [] { mains(false); sim_die(); });
        sim_at(d29(22, 2), [] { W->power = true; sim_boot(); });
        wifi_at(d29(22, 3), true);
        say_at(d29(23, 0), kOwner, "/powerinfo");
        run("акумулятор", d29(23, 5));
        check_eq("акумулятор", sent(kGroup, d29(20, 0), d29(22, 30)), S(kOn2202, "\n🔋 Акумулятор розрядився", kFor2202));
        check("вимкнення повідомили лише зі зв'язком", has(sent(kGroup, 0, d29(20, 0)), "🔴") == !router_off);
        check("лічильник після акумулятора", has(sent(kOwner, d29(23, 0)), "📊 К-сть відключень за сьогодні: 1\n⏱️ Останнє відключення: 13:30"));
    }

    world(d29(12, 0));   // два відключення без Wi-Fi
    wifi_at(d29(13, 29), false);
    power_at(d29(13, 30), false);
    power_at(d29(15, 0), true);
    power_at(d29(16, 0), false);
    power_at(d29(22, 2), true);
    wifi_at(d29(22, 30), true);
    run("два без Wi-Fi", d29(22, 35));
    check_eq("два відключення", sent(kGroup, d29(13, 28)),
             S("🟢 15:00 — Світло присутнє!\n💡 Світла не було 1 год 30 хв (з 13:30)", kWifi) +
             "|🟢 22:02 — Світло присутнє!\n💡 Світла не було 6 год 2 хв (з 16:00)" + kWifi + kFor2202);

    world(d29(12, 0));   // перезапуск, поки сповіщення чекало на зв'язок
    wifi_at(d29(13, 29), false);
    power_at(d29(13, 30), false);
    power_at(d29(15, 0), true);
    sim_at(d29(16, 0), sim_crash);
    wifi_at(d29(17, 0), true);
    run("перезапуск без зв'язку", d29(17, 5));
    check("перезапуск без зв'язку", has(sent(kGroup, d29(13, 28)), "🟢 15:00 — Світло присутнє!\n💡 Світла не було 1 год 30 хв (з 13:30)\n📵 Зв'язку не було"));
}

static void test_restart()
{
    world(d29(12, 0));   // посеред відключення
    power_at(d29(13, 30), false);
    sim_at(d29(15, 0), sim_crash);
    power_at(d29(22, 2), true);
    say_at(d29(22, 42), kOwner, "/powerinfo");
    press_at(d29(22, 43), kOwner, "rep");
    run("перезапуск посеред відключення", d29(22, 50));
    check("одне 🔴", sent(kGroup).find("🔴") == sent(kGroup).rfind("🔴"));
    check("світло дали після перезапуску", has(sent(kGroup, d29(22, 0)), kOn2202));
    check("лічильник", has(sent(kOwner, d29(22, 42)), "К-сть відключень за сьогодні: 1\n⏱️ Останнє відключення: 13:30"));
    check("звіт", has(sent(kOwner, d29(22, 43)), "Дані з 12:00\n\n🟢 Було 2 год 11 хв (20 %)\n🔴 Не було 8 год 32 хв (80 %)\nВимикали 1 раз"));

    world(d29(12, 0));   // у ті 10 с після вимкнення
    power_at(d29(13, 30), false);
    sim_at(d29(13, 30, 5), sim_crash);
    say_at(d29(14, 0), kOwner, "/powerinfo");
    power_at(d29(22, 2), true);
    say_at(d29(22, 42), kOwner, "/powerinfo");
    run("перезапуск у 10 с", d29(22, 50));
    check_eq("вимкнення не загубилося", sent(kGroup, d29(13, 28), d29(13, 35)), S(kOff1330, kFor1330));
    check("лічильник 1", has(sent(kOwner, d29(14, 0), d29(14, 2)), "🕐 Час вимкнення: 13:30 (30 хв)\n⏳ Орієнтовний час відключення: 13:00–22:00 (за графіком)\n📊 К-сть відключень за сьогодні: 1"));
    check("і потім 1", has(sent(kOwner, d29(22, 42)), "К-сть відключень за сьогодні: 1\n⏱️ Останнє відключення: 13:30"));

    world(d29(12, 0));   // у ті 10 с після появи світла
    power_at(d29(13, 30), false);
    power_at(d29(22, 2), true);
    sim_at(d29(22, 2, 5), sim_crash);
    say_at(d29(22, 42), kOwner, "/powerinfo");
    run("перезапуск у 10 с, поява", d29(22, 50));
    check_eq("поява світла не загубилася", sent(kGroup, d29(22, 0)), S(kOn2202, kFor2202));
    check("час появи", has(sent(kOwner, d29(22, 42)), "🕐 Час увімкнення: 22:02 (40 хв тому)\n⏳ Наступне вимкнення: 23:30–24:00 (за графіком)\n📊 К-сть відключень за сьогодні: 1"));

    world(d29(12, 0));   // запис журналу в NVS не вдався — повторимо
    sim_at(d29(13, 29), [] { W->nvs_fail = 2; });
    power_at(d29(13, 30), false);
    sim_at(d29(13, 40), sim_crash);
    power_at(d29(15, 0), true);
    say_at(d29(15, 5), kOwner, "/powerinfo");
    sim_run(d29(15, 10));
    check("журнал зберігся з другої спроби", has(sent(kOwner, d29(15, 5)), "сьогодні: 1\n⏱️ Останнє відключення: 13:30"));

    world(d29(12, 0));   // годинник невідомий: Wi-Fi немає від запуску
    wifi(false);
    power_at(d29(13, 30), false);
    power_at(d29(15, 0), true);
    wifi_at(d29(16, 0), true);
    press_at(d29(16, 5), kOwner, "rep");
    run("до синхронізації", d29(16, 10));
    check("зміни до синхронізації", has(sent(kOwner, d29(16, 5)), "Дані з 12:00\n\n🟢 Було 2 год 35 хв (63 %)\n🔴 Не було 1 год 30 хв (37 %)\nВимикали 1 раз"));

    world(d29(8, 0));   // плату вимикали зі світлом
    sim_at(d29(10, 0), sim_die);
    sim_at(d29(12, 0), sim_boot);
    press_at(d29(12, 5), kOwner, "rep");
    run("плату вимикали", d29(12, 10));
    check("немає даних", has(sent(kOwner, d29(12, 5)), "⚪ Немає даних 2 год") && has(sent(kOwner, d29(12, 5)), "\nНе вимикали"));

    // Оновлення з 2.0.1 посеред відключення: журналу ще немає
    world(d29(15, 0));
    const int64_t on = d29(12, 0), off = d29(13, 30);
    const uint32_t cnt = 35;
    const uint8_t flag = 1;
    sim_nvs_put("on_ts", &on, 8);
    sim_nvs_put("off_ts", &off, 8);
    sim_nvs_put("outage_cnt", &cnt, 4);
    sim_nvs_put("outage_flag", &flag, 1);
    W->power = false;
    say_at(d29(15, 5), kOwner, "/powerinfo");
    run("оновлення з 2.0.1", d29(15, 10));
    check("поточне відключення з відомим початком", has(sent(kOwner), "🕐 Час вимкнення: 13:30 (1 год 35 хв)\n⏳ Орієнтовний час відключення: 13:00–22:00 (за графіком)\n📊 К-сть відключень за сьогодні: 1\n\n"));
}

static void test_pause()
{
    world(d29(9, 0));
    say_at(d29(9, 58), kOwner, "/status");
    say_at(d29(9, 58, 20), kOwner, "4321");
    press_at(d29(10, 0), kOwner, "p:60");
    power_at(d29(10, 20), false);
    say_at(d29(10, 30), kOwner, "/powerinfo");
    power_at(d29(10, 40), true);
    press_at(d29(18, 0), kOwner, "rep");
    run("пауза", d29(18, 5));
    check("пауза: повідомлення", has(sent(kGroup), "⏸ Мовчу до 11:00\nПро світло поки не писатиму, але на запитання відповім. Зняти паузу раніше власник може в /status."));
    check("пауза: примітка", has(sent(kOwner, d29(10, 30), d29(10, 32)), "\nНа паузі відключення не рахую\n"));
    check("пауза: кінець", has(sent(kGroup, d29(11, 0), d29(11, 2)), "▶️ Пауза закінчилася, знову пишу про світло.\n\n🟢 Світло присутнє"));
    check("пауза: без 🔴 у групі", !has(sent(kGroup, 0, d29(10, 59)), "🔴"));
    check("пауза: звіт", has(sent(kOwner, d29(18, 0)), "⚪ Немає даних 40 хв\nНе вимикали"));

    world(d29(9, 0));   // світло зникло на паузі й не з'явилося до її кінця
    say_at(d29(9, 58), kOwner, "/status");
    say_at(d29(9, 58, 20), kOwner, "4321");
    press_at(d29(10, 0), kOwner, "p:0");
    power_at(d29(10, 20), false);
    press_at(d29(11, 0), kOwner, "m:u");
    say_at(d29(11, 1), kOwner, "4321");
    say_at(d29(11, 2), kOwner, "/status");
    power_at(d29(12, 0), true);
    run("пауза без строку", d29(12, 5));
    check("пауза без строку", has(sent(kGroup), "⏸ Мовчу, поки власник не зніме паузу\nПро світло"));
    check("після паузи", has(sent(kGroup, d29(11, 0), d29(11, 3)), "▶️ Пауза закінчилася, знову пишу про світло.\n\n🔴 Світло відсутнє"));
    check("після паузи рахуємо", has(sent(kOwner, d29(11, 2), d29(11, 4)), "📊 Відключень: 1 за місяць, 1 всього"));
    check("після паузи пишемо", has(sent(kGroup, d29(12, 0)), "🟢 12:00 — Світло присутнє!\n💡 Світла не було 1 год 40 хв (з 10:20)"));
}

static void test_status()
{
    world(d29(12, 0));
    power_at(d29(13, 30), false);
    say_at(d29(18, 33), kOwner, "/status");
    say_at(d29(18, 33, 20), kOwner, "4321");
    press_at(d29(18, 35), kOwner, "m:q");
    press_at(d29(18, 36), kOwner, "q:5.2");
    press_at(d29(18, 37), kOwner, "m:u");
    press_at(d29(18, 38), kOwner, "m:p");
    press_at(d29(18, 50), kOwner, "m:g");      // минуло 10 хв, старе повідомлення
    say_at(d29(18, 51), kOwner, "4321");
    press_at(d29(18, 52), kOwner, "g:kyiv");
    press_at(d29(18, 52, 20), kOwner, "q:12.1");
    press_at(d29(18, 52, 40), kOwner, "g:kyiv-region");
    press_at(d29(18, 53), kOwner, "q:12.1");   // черга Києва, а регіон уже область
    press_at(d29(18, 54), kOwner, "q:x");
    run("/status", d29(18, 58));
    check_eq("питаємо PIN-код", sent(kOwner, d29(18, 33), d29(18, 33, 15)), "🔐 Стан плати\nНадішліть PIN-код, є 2 хв. Передумали — /cancel");
    check_eq("/status", sent(kOwner, d29(18, 33, 20), d29(18, 34)),
             "📟 Стан системи\n📍 Регіон: Київська область\n🏘 Район: не вибрано (вся область)\n\n⚡ Світло та графік\n🔴 Світло відсутнє\n🕐 Час вимкнення: 13:30 (5 год 3 хв)\n"
             "⏳ Орієнтовний час відключення: 13:00–22:00 (за графіком)\n🔢 Черга: 6.1\n📊 Відключень: 1 за місяць, 1 всього\n"
             "Графік відключень: 02:30–12:00, 13:00–22:00, 23:30–24:00\nНа завтра графік відключень відсутній\n\n"
             "🌐 Зв'язок\n📶 Wi-Fi: -73 dBm (в межах норми)\n" +
             sent(kOwner, d29(18, 33, 20), d29(18, 34)).substr(sent(kOwner, d29(18, 33, 20), d29(18, 34)).find("🛡"),
                 sent(kOwner, d29(18, 33, 20), d29(18, 34)).find("💬") - sent(kOwner, d29(18, 33, 20), d29(18, 34)).find("🛡")) +
             "💬 Telegram: працює, у групі бот — адміністратор\n\n⚙️ Плата\n🧠 RAM: зайнято 176 з 279 КБ (63 %)\n"
             "💾 Flash: прошивка займає 1,4 з 1,9 МБ (74 %)\n🕐 Час: 29.12.2026 18:33\n❄️ Зимовий час, на літній перейдемо 28.03.2027\n"
             "⏱️ Працює: 6 год 33 хв");
    check("Cloudflare", has(sent(kOwner, d29(18, 33, 20), d29(18, 34)), "🛡 Cloudflare: остання відповідь 18:"));
    check("джерела ДТЕК", has(sent(kOwner, d29(18, 33, 20), d29(18, 34)), "тому)\n🗓 Дзеркало ДТЕК: остання відповідь 18:") &&
          has(sent(kOwner, d29(18, 33, 20), d29(18, 34)), "тому)\n📢 Канал ДТЕК: не відповідає: HTTP 503\n💬"));
    check("PIN-код видалено", count("deleteMessage") == 2);
    check("кнопки під /status", count("sendMessage", "\"text\":\"📊 Звіт\",\"callback_data\":\"rep:?\"") == 1 && count("sendMessage", "\"⏸ Пауза\",\"callback_data\":\"m:p\"") == 1);
    check("вибір черги без PIN-коду", has(sent(kOwner, d29(18, 35), d29(18, 36, 30)), "черга зараз: 6.1\nВиберіть свою:|✅ Ваша черга тепер 5.2"));
    check("зняти паузу без паузи", count("answerCallbackQuery", "Я й так не на паузі") == 1);
    check("пауза", has(sent(kOwner, d29(18, 38), d29(18, 39)), "⏸ На скільки замовкнути?"));
    check_eq("минуло 10 хв", sent(kOwner, d29(18, 50), d29(18, 51, 30)),
             "🔐 Зміна регіону\nНадішліть PIN-код, є 2 хв. Передумали — /cancel|Зараз: Київська область\nДе ви?");
    check_eq("регіон і черга", sent(kOwner, d29(18, 52), d29(18, 52, 59)),
             "✅ Київ, черга 5.2\nЯкщо черга інша, відкрийте /status|✅ Ваша черга тепер 12.1\nГрафік буде за кілька секунд: /powerinfo|"
             "✅ Київська область\nТепер виберіть свою чергу:");
    check("черга не з цього регіону", count("answerCallbackQuery", "У вашому регіоні такої черги немає") == 1);
    check("скасування", count("answerCallbackQuery", "Скасовано") == 1);
    check("на кожне натискання — відповідь", count("answerCallbackQuery") == 10);

    world(d29(12, 0));   // три неправильні PIN-коди
    press_at(d29(12, 10), kOwner, "m:b");
    for (int i = 0; i < 3; i++) {
        say_at(d29(12, 10, 10 + i * 10), kOwner, "0000");
    }
    say_at(d29(12, 20), kOwner, "/status");
    press_at(d29(12, 21), kOwner, "m:b");
    press_at(d29(12, 21, 30), kOwner, "rep");
    say_at(d29(12, 22), kOwner, "/powerinfo");
    say_at(d29(12, 41), kOwner, "/status");
    run("три PIN-коди", d29(12, 45));
    check("спроби", has(sent(kOwner), "❌ PIN-код не підходить, залишилося спроб: 2.") && has(sent(kOwner), "🔒 3 неправильні PIN-коди поспіль\nКерування з Telegram закрито на 30 хв (до 12:40)"));
    const std::string locked = sent(kOwner, d29(12, 20), d29(12, 40));
    check("заблоковано", !has(locked, "📟") && !has(locked, "🔐") && has(locked, "📊 Звіт відключень за сьогодні") && has(locked, "🟢 Світло присутнє"));
    check("через 30 хв", has(sent(kOwner, d29(12, 41)), "🔐 Стан плати"));
    check("не перезапустилася", W->boots == 1);

    world(d29(12, 0), nullptr);   // PIN-код не задано
    say_at(d29(12, 10), kOwner, "/status");
    press_at(d29(12, 11), kOwner, "m:b");
    run("без PIN-коду", d29(12, 15));
    check("без PIN-коду — стан і підказка", has(sent(kOwner, d29(12, 10), d29(12, 11)), "📟 Стан системи") &&
          has(sent(kOwner, d29(12, 10), d29(12, 11)), "🔐 PIN-код не задано. Задайте його: веб-інтерфейс → «Безпека» → «PIN-код для Telegram»"));
    check("без кнопок", count("sendMessage", "m:q") == 0);
    check("кнопка без PIN-коду", has(sent(kOwner, d29(12, 11)), "PIN-код не задано"));

    world(d29(12, 0));   // PIN-код запізнився; /cancel
    say_at(d29(12, 10), kOwner, "/status");
    say_at(d29(12, 13), kOwner, "4321");
    say_at(d29(12, 14), kOwner, "/status");
    say_at(d29(12, 14, 10), kOwner, "/cancel");
    say_at(d29(12, 14, 20), kOwner, "4321");
    run("запізнілий PIN-код", d29(12, 20));
    check_eq("запізнілий", sent(kOwner, d29(12, 13), d29(12, 13, 30)), "⌛ Не дочекався PIN-коду. Спробуйте ще раз: /status");
    check("скасували", has(sent(kOwner, d29(12, 14, 10)), "Гаразд, скасовано|PIN-код зараз не потрібен"));

    world(d29(12, 0));   // PIN-код змінили — доступ закрито
    say_at(d29(12, 10), kOwner, "/status");
    say_at(d29(12, 10, 10), kOwner, "4321");
    sim_at(d29(12, 11), [] { extern int auth_set_pin(const char *); auth_set_pin("9999"); });
    press_at(d29(12, 12), kOwner, "m:b");
    run("PIN-код змінили", d29(12, 13));
    check("питаємо новий PIN-код", has(sent(kOwner, d29(12, 12)), "🔐 Перезавантаження плати"));

    world(d29(12, 0));   // перезавантаження й очищення
    say_at(d29(12, 10), kOwner, "/status");
    say_at(d29(12, 10, 10), kOwner, "4321");
    press_at(d29(12, 11), kOwner, "m:b");
    press_at(d29(12, 11, 10), kOwner, "b:n");
    press_at(d29(12, 11, 20), kOwner, "b:y");
    press_at(d29(12, 15), kOwner, "b:y");
    run("перезавантаження", d29(12, 20));
    check("питаємо", has(sent(kOwner), "Перезавантажити плату?") && count("sendMessage", "\"text\":\"Так\",\"callback_data\":\"b:y\"") == 1);
    check("перезапуск один раз", W->boots == 2);
    check("після перезапуску — знову PIN-код", has(sent(kOwner, d29(12, 15)), "🔐 Перезавантаження плати"));

    world(d29(12, 0));
    power_at(d29(12, 30), false);
    power_at(d29(12, 40), true);
    power_at(d29(13, 30), false);
    say_at(d29(14, 0), kOwner, "/status");
    say_at(d29(14, 0, 10), kOwner, "4321");
    press_at(d29(14, 1), kOwner, "m:c");
    press_at(d29(14, 2), kOwner, "c:y");
    say_at(d29(14, 3), kOwner, "/status");
    press_at(d29(14, 4), kOwner, "rep");
    sim_at(d29(14, 5), sim_crash);
    say_at(d29(14, 6), kOwner, "/powerinfo");
    run("очищення", d29(14, 10));
    check("очищення питає", has(sent(kOwner), "Очистити статистику й журнал? Повернути їх не вийде"));
    check("до очищення 2", has(sent(kOwner, d29(14, 0), d29(14, 1)), "2 за місяць, 2 всього"));
    check("після очищення 1", has(sent(kOwner, d29(14, 3), d29(14, 4)), "1 за місяць, 1 всього"));
    check("журнал заново", has(sent(kOwner, d29(14, 4), d29(14, 5)), "Дані з 13:30\n\n🔴 Не було 34 хв (100 %)\nВимикали 1 раз"));
    check("після перезапуску", has(sent(kOwner, d29(14, 6)), "🕐 Час вимкнення: 13:30 (36 хв)\n⏳ Орієнтовний час відключення: 13:00–22:00 (за графіком)\n📊 К-сть відключень за сьогодні: 1\n\n"));

    world(d29(12, 0));   // Київ: спершу десяток, потім черга; найдовший /status — на паузі й без Cloudflare
    sim_nvs_put("sched_reg", "kyiv", 5);
    sim_nvs_put("sched_grp", "60.1", 5);
    sim_nvs_put("ping_url", "https://down.example.com", 25);
    say_at(d29(12, 10), kOwner, "/status");
    say_at(d29(12, 10, 10), kOwner, "4321");
    press_at(d29(12, 11), kOwner, "m:q");
    press_at(d29(12, 12), kOwner, "r:51");
    press_at(d29(12, 13), kOwner, "q:51.1");
    press_at(d29(12, 14), kOwner, "p:0");
    say_at(d29(12, 15), kOwner, "/status");
    run("Київ", d29(12, 20));
    check("Київ: черги", has(sent(kOwner, d29(12, 11), d29(12, 12)), "60.1") && has(sent(kOwner, d29(12, 13), d29(12, 14)), "✅ Ваша черга тепер 51.1"));
    check("на паузі", has(sent(kOwner, d29(12, 15)), "⏸ На паузі, поки не знімете\n📟 Стан системи") &&
          has(sent(kOwner, d29(12, 15)), "Регіон: Київ\n\n⚡ Світло та графік\n🟢 Світло присутнє\n🕐 Час увімкнення: 12:00 (15 хв тому)\n🔢 Черга: 51.1") && count("sendMessage", "▶️ Зняти паузу") == 1);

    const uint8_t bucha = 4;
    for (int bad = 0; bad < 2; bad++) {   // район і кнопки перевірки зв'язку
        world(d29(12, 0));
        sim_nvs_put("sched_dist", &bucha, 1);
        if (bad) {
            sim_nvs_put("ping_url", "https://down.example.com", 25);
        }
        press_at(d29(12, 10), kOwner, "m:t");
        say_at(d29(12, 10, 10), kOwner, "4321");
        press_at(d29(12, 12), kOwner, "m:d");
        say_at(d29(12, 13), kOwner, "/status");
        run("перевірка зв'язку", d29(12, 15));
        check("тест питає PIN-код", has(sent(kOwner, d29(12, 10), d29(12, 10, 9)), "🔐 Cloudflare тест"));
        check_eq("Cloudflare тест", sent(kOwner, d29(12, 10, 10), d29(12, 11)),
                 bad ? "Перевіряю зв'язок…|🛡 Cloudflare тест\n❌ Немає зв'язку: Worker відповів HTTP 503"
                     : "Перевіряю зв'язок…|🛡 Cloudflare тест\n✅ Зв'язок є");
        check_eq("ДТЕК тест", sent(kOwner, d29(12, 12), d29(12, 12, 50)),
                 "🗓 ДТЕК тест\n✅ Дзеркало ДТЕК: графік черги 6.1 завантажено (ДТЕК оновив: 29.12.2026 00:01)\n❌ Канал ДТЕК: HTTP 503");
        check("район", has(sent(kOwner, d29(12, 13)), "📟 Стан системи\n📍 Регіон: Київська область\n🏘 Район: Бучанський\n\n⚡"));
        check("кнопки тестів", count("sendMessage", "\"callback_data\":\"m:t\"") == 1 && count("sendMessage", "\"callback_data\":\"m:d\"") == 1);
    }
    world(d29(12, 0));   // «Звіт» під найдовшим /status: Telegram повертає все повідомлення
    sim_nvs_put("sched_dist", &bucha, 1);
    power_at(d29(13, 30), false);
    say_at(d29(18, 33), kOwner, "/status");
    say_at(d29(18, 33, 20), kOwner, "4321");
    press_at(d29(18, 34), kOwner, "p:0");
    say_at(d29(18, 34, 30), kOwner, "/status");
    press_at(d29(18, 35), kOwner, "rep:?");
    press_at(d29(18, 35, 20), kOwner, "rep:d");
    press_at(d29(18, 35, 40), kOwner, "rep:w");
    press_at(d29(18, 36), kOwner, "rep:m");
    press_at(d29(18, 37), kOwner, "m:a");
    press_at(d29(18, 37, 20), kOwner, "a:4");
    press_at(d29(18, 37, 40), kOwner, "a:5");
    press_at(d29(18, 38), kOwner, "a:0");
    run("звіт під /status", d29(18, 40));
    printf("натискання: %zu Б\n", W->max_upd);
    check("звіт під /status", has(sent(kOwner, d29(18, 35)), "📊 Який звіт показати?|📊 Щоденний звіт\nСьогодні, 29.12, дані з 12:00\n\n🟢 Було 1 год 30 хв") &&
          has(sent(kOwner, d29(18, 35)), "|📊 Тижневий звіт\n7 днів: 22.12–29.12, дані з 29.12") && has(sent(kOwner, d29(18, 35)), "|📊 Місячний звіт\nГрудень, дані з 29.12"));
    check("натискання вміщується в kTgRxBufSize", W->max_upd < 7500);
    check("райони", has(sent(kOwner, d29(18, 37)), "Виберіть свій район. Стежитиму") && count("sendMessage", "\"✅ Бучанський\",\"callback_data\":\"a:4\"") == 1 &&
          has(sent(kOwner, d29(18, 37)), "✅ Ваш район тепер Вишгородський|") && has(sent(kOwner, d29(18, 37)), "✅ Район не вибрано, стежу за всією областю") &&
          count("answerCallbackQuery", "Уже вибрано") == 1);

    world(d29(12, 0));   // нема чого перевіряти
    sim_nvs_put("ping_url", "", 1);
    sim_nvs_put("sched_grp", "", 1);
    say_at(d29(12, 10), kOwner, "/status");
    say_at(d29(12, 10, 10), kOwner, "4321");
    press_at(d29(12, 11), kOwner, "m:t");
    press_at(d29(12, 12), kOwner, "m:d");
    run("тести без налаштувань", d29(12, 15));
    check("без черги", has(sent(kOwner), "🛡 Cloudflare: не налаштовано\n🗓 Дзеркало ДТЕК: чергу не вибрано\n📢 Канал ДТЕК: чергу не вибрано\n💬"));
    check("підказки", count("answerCallbackQuery", "Cloudflare не налаштовано") == 1 && count("answerCallbackQuery", "Спочатку виберіть чергу") == 1);

    static const char *const kGroupStates[][3] = {
        {"member", "1", "працює, у групі бот — звичайний учасник"}, {"member", "", "працює, у групі не бачить запитання „Світло?“"},
        {"left", "1", "працює, але бота немає в групі"}, {"", "1", "працює, але бота немає в групі"},
        {"unknown", "1", "працює, права в групі перевірити не вдалося"}};
    for (const auto &g : kGroupStates) {
        world(d29(12, 0), nullptr);
        strcpy(W->group_status, g[0]);
        W->read_all = g[1][0] != '\0';
        say_at(d29(12, 1), kOwner, "/status");
        run("права бота", d29(12, 2));
        check(g[2], has(sent(kOwner), g[2]));
    }
}

static void test_group()
{
    world(d29(12, 0));
    say_at(d29(12, 10), kGroup, "/status");
    say_at(d29(12, 11), kGroup, "/powerinfo@HlbBot");
    press_at(d29(12, 12), kGroup, "rep");
    press_at(d29(12, 12, 5), kGroup, "rep");
    press_at(d29(12, 13), kGroup, "q:5.2");
    for (const char *c : {"/queue", "/pause", "/reboot", "/clear_data", "/region", "/resume"}) {
        say_at(d29(12, 14), kGroup, c);
        say_at(d29(12, 15), kOwner, c);
    }
    say_at(d29(12, 16), kOwner, "/help");
    run("група", d29(12, 20));
    check_eq("/status у групі", sent(kGroup, d29(12, 10), d29(12, 11)), "🔒 Стан плати показую лише власнику в особистому чаті");
    check("кнопка «Звіт»", count("sendMessage", "\"callback_data\":\"rep\"") == 1);
    const std::string r = sent(kGroup, d29(12, 12), d29(12, 13));
    check("звіт для всіх, один за 10 с", r.find("📊 Звіт") == 0 && r.find("📊 Звіт") == r.rfind("📊 Звіт"));
    check("старі кнопки в групі", count("answerCallbackQuery", "Відкрийте /status в особистому чаті зі мною") == 1);
    check("натискання в групі", count("answerCallbackQuery") == 3);
    check_eq("старі команди в групі", sent(kGroup, d29(12, 14), d29(12, 15)), "");
    check("старі команди власника", !has(sent(kOwner, d29(12, 15), d29(12, 16)), "🔐") && has(sent(kOwner, d29(12, 15), d29(12, 16)), "Не зрозумів. Що я вмію: /help"));
    check_eq("/help", sent(kOwner, d29(12, 16)),
             "👋 Вітаю, Оля! Я пишу, коли вимикають і вмикають світло.\n\nСпитайте «Світло?» — скажу, чи є воно зараз.\n\n"
             "/powerinfo — світло, графік та звіт\n/info — що я вмію\n\nЛише для власника, в особистому чаті:\n"
             "/status — стан плати, черга, регіон, пауза");

    world(d29(12, 0));   // чергу не вибрано
    sim_nvs_put("sched_grp", "", 1);
    say_at(d29(12, 10), kGroup, "/powerinfo");
    run("без черги", d29(12, 15));
    check_eq("без черги", sent(kGroup, d29(12, 10)), "🟢 Світло присутнє\n🕐 Час увімкнення: 12:00 (10 хв тому)\n📊 Сьогодні не вимикали\n\nОберіть чергу. Відкрийте /status");
}

static uint32_t nvs_len(const char *key)
{
    for (size_t i = 0; i < W->nvs_n; i++) {
        if (!strcmp(W->nvs[i].key, key)) return W->nvs[i].len;
    }
    return 0;
}

static void hold_boot(int64_t from, int seconds)
{
    sim_at(from, [] { W->led_flips = 0; W->btn = true; });
    sim_at(from + seconds, [] { W->btn = false; });
}

static void test_button()
{
    world(d29(12, 0));
    power_at(d29(12, 5), false);
    power_at(d29(12, 8), true);
    hold_boot(d29(12, 10), 2);
    hold_boot(d29(12, 11), 7);
    hold_boot(d29(12, 12), 9);
    run("BOOT до 10 с", d29(12, 14));
    check("не перезапустилася", W->boots == 1);
    check("налаштування на місці", nvs_len("token") && nvs_len("chat_id") && nvs_len("pin_hash"));
    check("світлодіод не блимає", W->led_flips == 0);

    world(d29(12, 0));
    power_at(d29(12, 5), false);
    power_at(d29(12, 8), true);
    sim_at(d29(12, 10), [] { W->led_flips = 0; W->btn = true; });
    sim_at(d29(12, 10, 9), [] { W->note[0] = nvs_len("token") && nvs_len("pin_hash") && W->led_flips == 0; });
    sim_at(d29(12, 10, 13), [] {
        W->note[1] = !nvs_len("token") && !nvs_len("pin_hash") && !nvs_len("pin_salt") && W->boots == 1;
        W->note[2] = W->led_flips;
    });
    sim_at(d29(12, 10, 14), [] { W->btn = false; });
    sim_run(d29(12, 14));
    check("на 9-й секунді ще нічого", W->note[0]);
    check("на 13-й секунді скинуто, перезапуску ще немає", W->note[1]);
    check("світлодіод блимає", W->note[2] >= 8);
    check("перезапуск після відпускання", W->boots == 2);
    for (const char *k : {"token", "chat_id", "group_id", "ping_url", "ping_key", "sched_grp"}) {
        check(k, nvs_len(k) == 0);
    }
    check("статистика лишилася", nvs_len("outage_cnt") && nvs_len("power_log"));
}

int main(int argc, char **argv)
{
    kyiv_tz();
    static const struct { const char *name; void (*fn)(); } kTests[] = {
        {"alerts", test_alerts}, {"offline", test_offline}, {"restart", test_restart},
        {"pause", test_pause}, {"status", test_status}, {"group", test_group},
        {"button", test_button}};
    for (const auto &t : kTests) {
        if (argc < 2 || !strcmp(argv[1], t.name)) {
            t.fn();
        }
    }
    check("текст вміщується в kTgMsgSize", g_max_text < 2047);
    check("JSON вміщується в kTgTxBufSize", g_max_body < 2559);
    printf("найдовший текст %zu Б, JSON %zu Б\n", g_max_text, g_max_body);
    return finish(argc < 2 ? "сценарії" : argv[1]);
}
