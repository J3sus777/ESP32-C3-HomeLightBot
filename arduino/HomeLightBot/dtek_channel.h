// Розбір публічної сторінки Telegram-каналу ДТЕК (t.me/s/dtek_ua): де діють аварійні / екстрені
// відключення. Без залежностей від ESP — можна перевіряти на ПК.
#pragma once

#include <cstddef>
#include <cstdint>

// Місця: біти 0…6 — райони Київської області, біт 7 — Київ
constexpr int kDtekDistricts = 7;
constexpr uint8_t kDtekOblast = 0x7F;
constexpr uint8_t kDtekKyiv = 0x80;
constexpr size_t kDtekPostLen = 600;   // уривок поста для сповіщення (UTF-8)

const char *dtek_district_name(int n);   // 1…7; "" — невідомий

// Українські літери UTF-8 -> малі; dst — не коротший за src
void dtek_lower(const char *src, char *dst);
// Текст без назви місця (банер): 1 — відключення виду stem діють, -1 — скасовано, 0 — не згадано
int dtek_text_signal(const char *text, const char *stem);

struct DtekState {
    uint32_t on_ts[2][8];   // [0 — аварійні, 1 — екстрені][місце]: час останнього поста (0 — не діють)
};

class DtekParser {
public:
    // st — попередній стан (оновлюється на місці); target — місця користувача
    void begin(DtekState *st, uint8_t target);
    void feed(const char *p, size_t n);

    int posts;              // скільки постів розібрано (0 — сторінка не та)
    uint32_t hit_id;        // останній пост про відключення в target (0 — немає)
    uint32_t named_id;      // останній такий пост, де район названо прямо
    char hit_text[kDtekPostLen];

    // Один пост; відкрито для перевірок
    void apply_post(uint32_t id, uint32_t ts, const char *text);

private:
    struct Match {
        size_t i;
        bool step(const char *pat, char c);
    };
    enum class Mode : uint8_t { Seek, PostId, TextOpen, Text, Tag, Entity, Date };

    void add(char c);
    void sentence(uint32_t id, uint32_t ts, const char *s);

    DtekState *st_;
    uint8_t target_;
    Mode mode_;
    Match m_post_, m_text_, m_date_;
    uint32_t id_;
    bool cleaned_;
    size_t len_;
    char tmp_[32];
    size_t tmp_len_;
    uint8_t scope_;    // місця, про які йдеться в поточному реченні
    bool named_;       // район названо прямо
    bool hit_;
    char text_[3000];
    char low_[3000];
};
