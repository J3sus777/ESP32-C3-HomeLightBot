#pragma once
#include <cstdint>
#define SNTP_MAX_SERVERS 3
struct ip_addr_t { int x; };
static inline const char *esp_sntp_getservername(int) { return "pool.ntp.org"; }
static inline const ip_addr_t *esp_sntp_getserver(int) { return nullptr; }
static inline bool esp_sntp_enabled() { return true; }
static inline int esp_sntp_getreachability(int) { return 1; }
