#pragma once
#include "esp_err.h"
#include <sys/time.h>
enum { IP_EVENT_STA_GOT_IP };
struct esp_sntp_config_t { bool server_from_dhcp, renew_servers_after_new_IP; int index_of_first_server, ip_event_to_renew;
                           bool wait_for_sync, start; void (*sync_cb)(struct timeval *); };
#define ESP_SNTP_SERVER_LIST(...) 0
#define ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(n, l) {}
extern void (*g_sntp_cb)(struct timeval *);
static inline esp_err_t esp_netif_sntp_init(const esp_sntp_config_t *c) { g_sntp_cb = c->sync_cb; return ESP_OK; }
static inline esp_err_t esp_netif_tcpip_exec(esp_err_t (*f)(void *), void *c) { return f(c); }
