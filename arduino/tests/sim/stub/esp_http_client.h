#pragma once
#include "esp_err.h"
typedef struct SimHttp *esp_http_client_handle_t;
typedef enum { HTTP_EVENT_ON_HEADER, HTTP_EVENT_ON_DATA } esp_http_client_event_id_t;
typedef enum { HTTP_METHOD_GET, HTTP_METHOD_POST } esp_http_client_method_t;
enum { HTTP_ADDR_TYPE_INET };
struct esp_http_client_event_t { esp_http_client_event_id_t event_id; const char *header_key, *header_value; const void *data; int data_len; };
struct esp_http_client_config_t { const char *url; int timeout_ms; int (*crt_bundle_attach)(void *);
                                  esp_err_t (*event_handler)(esp_http_client_event_t *); int buffer_size, buffer_size_tx;
                                  bool disable_auto_redirect; int addr_type; };
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *c);
esp_err_t esp_http_client_set_url(esp_http_client_handle_t c, const char *url);
static inline esp_err_t esp_http_client_set_method(esp_http_client_handle_t, esp_http_client_method_t) { return ESP_OK; }
static inline esp_err_t esp_http_client_set_header(esp_http_client_handle_t, const char *, const char *) { return ESP_OK; }
static inline esp_err_t esp_http_client_delete_header(esp_http_client_handle_t, const char *) { return ESP_OK; }
esp_err_t esp_http_client_set_post_field(esp_http_client_handle_t c, const char *body, int len);
esp_err_t esp_http_client_perform(esp_http_client_handle_t c);
esp_err_t esp_http_client_open(esp_http_client_handle_t c, int);
static inline int esp_http_client_fetch_headers(esp_http_client_handle_t) { return 0; }
int esp_http_client_read(esp_http_client_handle_t c, char *buf, int n);
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t c);
int esp_http_client_get_status_code(esp_http_client_handle_t c);
static inline esp_err_t esp_http_client_close(esp_http_client_handle_t) { return ESP_OK; }
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c);
