#pragma once
#include "esp_sntp.h"
#define IPADDR_STRLEN_MAX 46
static inline bool ip_addr_isany(const ip_addr_t *) { return true; }
static inline char *ipaddr_ntoa_r(const ip_addr_t *, char *b, int) { b[0] = 0; return b; }
