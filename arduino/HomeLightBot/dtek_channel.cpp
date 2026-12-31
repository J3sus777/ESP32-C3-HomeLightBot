#include "dtek_channel.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

const char *const kNames[kDtekDistricts] = {"Білоцерківський", "Бориспільський", "Броварський", "Бучанський",
                                            "Вишгородський",   "Обухівський",    "Фастівський"};
const char *const kStems[kDtekDistricts] = {"білоцерківськ", "бориспільськ", "броварськ", "бучанськ",
                                            "вишгородськ",   "обухівськ",    "фастівськ"};

// Українські літери UTF-8 -> малі; довжина не змінюється
void lower(const char *src, char *dst)
{
    const uint8_t *s = reinterpret_cast<const uint8_t *>(src);
    uint8_t *d = reinterpret_cast<uint8_t *>(dst);
    while (*s) {
        uint8_t a = s[0];
        uint8_t b = s[1];
        if (a == 0xD0 && b >= 0x90 && b <= 0x9F) {
            b += 0x20;
        } else if (a == 0xD0 && b >= 0xA0 && b <= 0xAF) {
            a = 0xD1;
            b -= 0x20;
        } else if (a == 0xD0 && (b == 0x84 || b == 0x86 || b == 0x87)) {   // Є І Ї
            a = 0xD1;
            b += 0x10;
        } else if (a == 0xD2 && b == 0x90) {   // Ґ
            b = 0x91;
        } else if (a < 0xC0) {
            *d++ = (a >= 'A' && a <= 'Z') ? a + 32 : a;
            s++;
            continue;
        }
        if (!b) {
            break;
        }
        *d++ = a;
        *d++ = b;
        s += 2;
    }
    *d = '\0';
}

bool letter(char c) { return static_cast<uint8_t>(c) >= 0x80; }

bool has(const char *s, const char *w) { return strstr(s, w) != nullptr; }

bool has_any(const char *s, const char *const *w)
{
    for (; *w; w++) {
        if (has(s, *w)) {
            return true;
        }
    }
    return false;
}

// Чи є будь-яке зі слів у [from, to)
bool near_any(const char *from, const char *to, const char *const *w)
{
    for (; *w; w++) {
        const char *p = strstr(from, *w);
        if (p && p < to) {
            return true;
        }
    }
    return false;
}

const char *back(const char *s, const char *p, size_t n) { return static_cast<size_t>(p - s) > n ? p - n : s; }

bool kyiv_city(const char *s)
{
    static const char kW[] = "київ";
    for (const char *p = s; (p = strstr(p, kW)); p += sizeof(kW) - 1) {
        const char *e = p + sizeof(kW) - 1;
        if (!letter(*e) && strncmp(e, " цифров", strlen(" цифров")) != 0) {
            return true;
        }
    }
    return has(s, "києв") || has(s, "столиц");
}

// Слово перед " обл": 0 — області немає, 1 — просто «область», 2 — Київська, 3 — інша
int oblast_word(const char *s)
{
    int res = has(s, "київщин") ? 2 : 0;
    for (const char *p = s; (p = strstr(p, "обл")); p += 6) {
        if (p > s && letter(p[-1])) {
            continue;   // усередині іншого слова
        }
        if (!strncmp(p, "області", strlen("області")) || !strncmp(p, "область", strlen("область")) ||
            !strncmp(p, "обл.", strlen("обл."))) {
            const char *e = p;
            while (e > s && e[-1] == ' ') {
                e--;
            }
            const char *b = e;
            while (b > s && letter(b[-1])) {
                b--;
            }
            int k = 1;
            if (near_any(b, e, (const char *const[]){"київськ", nullptr})) {
                k = 2;
            } else if (near_any(b, e, (const char *const[]){"ськ", "цьк", nullptr})) {
                k = 3;
            }
            if (k == 2 || res == 0 || (k == 3 && res == 1)) {
                res = k;
            }
        }
    }
    return res;
}

bool other_city(const char *s)
{
    static const char *const kW[] = {"дніпро ", "дніпро:", "дніпро,", "дніпрі", "дніпропетров", "одес", "одещ",
                                     "донеч",   "донецьк", "харків",  "львів",  nullptr};
    return has_any(s, kW);
}

// Чи каже речення про відключення виду stem: 1 — діють, -1 — скасовано, 0 — нічого
int signal(const char *s, const char *stem)
{
    static const char *const kSkip[] = {"під час", "можлив", "уникн",  "запобіг", "без ",  "ризик",
                                        "діяли",   "у разі", "якщо",   "чому",    nullptr};
    // «скасовано» і «скасували», «припинено» і «припинили», «завершено» і «завершилися»
    static const char *const kEnd[] = {"скасов",   "скасув",   "відмін",   "припинен",
                                       "припинил", "завершен", "завершил", nullptr};
    static const char *const kNot[] = {" не застосов", " не діють", " більше не", " вже не", " немає", nullptr};
    static const char kOff[] = "відключен";
    for (const char *p = s; (p = strstr(p, stem)); p += strlen(stem)) {
        const char *w = strstr(p, kOff);
        if (!w || w - p > 60) {   // «аварійні бригади …» — не те
            continue;
        }
        // Між ними лише закінчення слова та «та / і екстрені»
        bool gap_ok = true;
        const char *g = p;
        while (g < w && letter(*g)) {
            g++;
        }
        while (g < w && *g == ' ') {
            g++;
        }
        if (g < w) {
            gap_ok = near_any(g, w, (const char *const[]){"екстрен", "аварійн", nullptr});
        }
        if (!gap_ok || near_any(back(s, p, 40), p, kSkip)) {
            continue;
        }
        const char *e = w + sizeof(kOff) - 1;
        while (letter(*e)) {
            e++;
        }
        for (const char *const *n = kNot; *n; n++) {
            if (!strncmp(e, *n, strlen(*n))) {
                return -1;
            }
        }
        for (const char *const *k = kEnd; *k; k++) {
            const char *c = strstr(s, *k);
            // «графіки скасовано, діють екстрені» — це не скасування екстрених
            if (c && !near_any(back(s, c, 40), c, (const char *const[]){"графік", nullptr})) {
                return -1;
            }
        }
        return 1;
    }
    return 0;
}

// «повертаємось до графіків» (але не «зможемо повернутись»)
bool back_to_schedule(const char *s)
{
    static const char *const kW[] = {"повертаємо",  "повертають",     "повернулис", "повернулися", "повернено",
                                     "переходимо",  "знову діють",    "діють графіки", "графіки діють",
                                     "графіки знову", nullptr};
    if (!has(s, "графік") || has(s, "графіки не діють") || has(s, "графіки відключень не діють")) {
        return false;
    }
    for (const char *const *w = kW; *w; w++) {
        const char *p = strstr(s, *w);
        if (!p) {
            continue;
        }
        if (near_any(back(s, p, 12), p, (const char *const[]){"не ", "коли ", nullptr})) {
            continue;
        }
        // «повертаємо світло …» — не про графіки: «графік» має бути поруч
        const char *g = strstr(back(s, p, 40), "графік");
        if (g && g - p < 60) {
            return true;
        }
    }
    return false;
}

uint32_t parse_iso(const char *t)
{
    int y, mo, d, h, mi, s;
    if (sscanf(t, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6) {
        return 0;
    }
    y -= mo <= 2;
    int era = y / 400;
    int yoe = y - era * 400;
    int doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t days = static_cast<int64_t>(era) * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
    return static_cast<uint32_t>(days * 86400 + h * 3600 + mi * 60 + s);   // Telegram віддає UTC
}

} // namespace

void dtek_lower(const char *src, char *dst) { lower(src, dst); }

int dtek_text_signal(const char *text, const char *stem)
{
    static char low[1024];   // лише задача sched
    if (strlen(text) >= sizeof(low)) {
        return 0;
    }
    lower(text, low);
    return signal(low, stem);
}

const char *dtek_district_name(int n) { return n >= 1 && n <= kDtekDistricts ? kNames[n - 1] : ""; }

bool DtekParser::Match::step(const char *pat, char c)
{
    i = c == pat[i] ? i + 1 : (c == pat[0] ? 1 : 0);
    if (pat[i]) {
        return false;
    }
    i = 0;
    return true;
}

void DtekParser::begin(DtekState *st, uint8_t target)
{
    st_ = st;
    target_ = target;
    posts = 0;
    hit_id = named_id = 0;
    hit_text[0] = '\0';
    mode_ = Mode::Seek;
    m_post_.i = m_text_.i = m_date_.i = 0;
    id_ = 0;
    cleaned_ = false;
    len_ = tmp_len_ = 0;
}

void DtekParser::add(char c)
{
    if (len_ + 1 < sizeof(text_)) {
        text_[len_++] = c;
    }
}

void DtekParser::feed(const char *p, size_t n)
{
    for (const char *end = p + n; p < end; p++) {
        char c = *p;
        switch (mode_) {
        case Mode::Seek:
            if (m_post_.step("data-post=\"", c)) {
                mode_ = Mode::PostId;
                id_ = 0;
                len_ = 0;
            } else if (m_text_.step("js-message_text\"", c)) {
                mode_ = Mode::TextOpen;
                len_ = 0;
            } else if (m_date_.step("datetime=\"", c)) {
                mode_ = Mode::Date;
                tmp_len_ = 0;
            }
            break;
        case Mode::PostId:   // dtek_ua/4989
            if (c == '"') {
                mode_ = Mode::Seek;
            } else if (c == '/') {
                id_ = 0;
            } else if (c >= '0' && c <= '9') {
                id_ = id_ * 10 + static_cast<uint32_t>(c - '0');
            }
            break;
        case Mode::TextOpen:
            if (c == '>') {
                mode_ = Mode::Text;
            }
            break;
        case Mode::Text:
            if (c == '<' || c == '&') {
                mode_ = c == '<' ? Mode::Tag : Mode::Entity;
                tmp_len_ = 0;
            } else {
                add(c);
            }
            break;
        case Mode::Tag:
            if (c == '>') {
                tmp_[tmp_len_] = '\0';
                mode_ = Mode::Text;
                if (!strncmp(tmp_, "br", 2)) {
                    add('\n');
                } else if (!strcmp(tmp_, "/div")) {
                    mode_ = Mode::Seek;
                }
            } else if (tmp_len_ + 1 < sizeof(tmp_)) {
                tmp_[tmp_len_++] = c;
            }
            break;
        case Mode::Entity:
            if (c == ';' || tmp_len_ + 1 >= sizeof(tmp_)) {
                tmp_[tmp_len_] = '\0';
                mode_ = Mode::Text;
                int v = tmp_[0] == '#' ? atoi(tmp_ + 1) : 0;
                add(!strcmp(tmp_, "amp")    ? '&'
                    : !strcmp(tmp_, "lt")   ? '<'
                    : !strcmp(tmp_, "gt")   ? '>'
                    : !strcmp(tmp_, "quot") ? '"'
                    : v > 32 && v < 127     ? static_cast<char>(v)
                                            : ' ');
            } else {
                tmp_[tmp_len_++] = c;
            }
            break;
        case Mode::Date:
            if (c == '"') {
                tmp_[tmp_len_] = '\0';
                mode_ = Mode::Seek;
                uint32_t ts = parse_iso(tmp_);
                if (id_ && ts) {
                    text_[len_] = '\0';
                    apply_post(id_, ts, text_);
                    id_ = 0;
                    len_ = 0;
                }
            } else if (tmp_len_ + 1 < sizeof(tmp_)) {
                tmp_[tmp_len_++] = c;
            }
            break;
        }
    }
}

void DtekParser::apply_post(uint32_t id, uint32_t ts, const char *text)
{
    if (!cleaned_) {
        // Сторінка перечитується повністю: з минулого разу лишаємо тільки старіше за неї
        cleaned_ = true;
        for (auto &kind : st_->on_ts) {
            for (uint32_t &t : kind) {
                if (t >= ts) {
                    t = 0;
                }
            }
        }
    }
    posts++;
    scope_ = 0;
    named_ = false;
    hit_ = false;
    if (strlen(text) >= sizeof(low_)) {
        return;
    }
    lower(text, low_);
    // Речення: рядок або до «. », «! », «? »
    char *b = low_;
    for (char *p = low_;; p++) {
        bool stop = *p == '\n' || *p == '\0' ||
                    ((*p == '.' || *p == '!' || *p == '?') && (p[1] == ' ' || p[1] == '\n' || p[1] == '\0') &&
                     !(p - low_ >= 6 && !strncmp(p - 6, "обл", 6)));   // «Київська обл. …»
        if (!stop) {
            continue;
        }
        bool last = *p == '\0';
        *p = '\0';
        sentence(id, ts, b);
        if (last) {
            break;
        }
        b = p + 1;
    }
    if (!hit_) {
        return;
    }
    hit_id = id;
    size_t n = 0;
    bool space = true;   // пробіли на початку і поспіль — пропустити
    bool cut = false;
    for (const char *p = text; *p; p++) {
        char c = *p == '\n' || *p == '\t' ? ' ' : *p;
        if (c == ' ' && space) {
            continue;
        }
        if (n + 5 > sizeof(hit_text)) {
            cut = true;
            break;
        }
        space = c == ' ';
        hit_text[n++] = c;
    }
    if (cut) {   // до межі слова, щоб не розрізати символ UTF-8
        while (n > 0 && hit_text[n - 1] != ' ') {
            n--;
        }
        memcpy(hit_text + n, "…", 3);
        n += 3;
    }
    hit_text[n] = '\0';
}

void DtekParser::sentence(uint32_t id, uint32_t ts, const char *s)
{
    // Про яке місце мова; якщо не названо — те саме, що в попередньому реченні
    uint8_t districts = 0;
    for (int i = 0; i < kDtekDistricts; i++) {
        if (has(s, kStems[i])) {
            districts |= static_cast<uint8_t>(1u << i);
        }
    }
    bool city = kyiv_city(s);
    int obl = oblast_word(s);
    bool except = has(s, "крім") || has(s, "окрім") || has(s, "винятк");
    uint8_t mask = city ? kDtekKyiv : 0;
    bool named = false;
    if (districts && except && obl) {
        mask |= kDtekOblast & ~districts;
    } else if (districts) {
        bool whole = has(s, "всій області") || has(s, "всієї області") || has(s, "усій області");
        mask |= whole ? kDtekOblast : districts;
        named = true;
    } else if (obl == 2 || (obl == 1 && (city || scope_ == kDtekKyiv))) {
        mask |= kDtekOblast;
    }
    if (mask) {
        scope_ = mask;
        named_ = named;
    } else if (obl == 3 || other_city(s)) {
        scope_ = 0;
        named_ = false;
    }
    if (!scope_) {
        return;
    }

    int sig[2] = {signal(s, "аварійн"), signal(s, "екстрен")};
    bool all_off = sig[0] <= 0 && sig[1] <= 0 && back_to_schedule(s);
    for (int k = 0; k < 2; k++) {
        if (!all_off && sig[k] == 0) {
            continue;
        }
        bool on = !all_off && sig[k] > 0;
        for (int i = 0; i < 8; i++) {
            if (scope_ & (1u << i)) {
                st_->on_ts[k][i] = on ? ts : 0;
            }
        }
        if (on && (scope_ & target_)) {
            hit_ = true;
            if (named_ && (scope_ & target_ & kDtekOblast)) {
                named_id = id;
            }
        }
    }
}
