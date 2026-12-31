#pragma once
#include <cstddef>
// Не SHA-256: для перевірки PIN-коду в симуляторі досить будь-якої детермінованої функції
static inline int mbedtls_sha256(const unsigned char *in, size_t n, unsigned char *out, int)
{
    unsigned long long h = 1469598103934665603ULL;
    for (int k = 0; k < 32; k++) {
        for (size_t i = 0; i < n; i++) h = (h ^ in[i]) * 1099511628211ULL;
        out[k] = static_cast<unsigned char>(h >> 32);
    }
    return 0;
}
