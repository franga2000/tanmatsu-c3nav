// HTTP over esp_http_client, see http.h.
//
// Keep-alive connections save a TLS handshake per request. The map workers and locate.c ask at the same time, so there is one for each of them; a request takes a free one for its server if there is one, else any free one (which then reconnects).
#include "http.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "map.h"

static const char* TAG = "http";

typedef struct {
    SemaphoreHandle_t        lock;
    char                     origin[96];  // scheme://host[:port]
    esp_http_client_handle_t client;
    uint8_t*                 data;
    size_t                   len, cap;
    bool                     oom;
} conn_t;

#define NCONNS (MAP_WORKERS + 1)  // + locate.c
static conn_t            conns[NCONNS];
static SemaphoreHandle_t conns_lock;

void http_init(void) {
    conns_lock = xSemaphoreCreateMutex();
    for (int i = 0; i < NCONNS; i++) conns[i].lock = xSemaphoreCreateMutex();
}

static esp_err_t on_http(esp_http_client_event_t* e) {
    conn_t* c = e->user_data;
    if (e->event_id != HTTP_EVENT_ON_DATA || c->oom) return ESP_OK;
    if (c->len + e->data_len + 1 > c->cap) {
        size_t   cap = (c->len + e->data_len + 1) * 2;
        uint8_t* d   = realloc(c->data, cap);
        if (!d) {
            c->oom = true;
            return ESP_OK;
        }
        c->data = d;
        c->cap  = cap;
    }
    memcpy(c->data + c->len, e->data, e->data_len);
    c->len += e->data_len;
    return ESP_OK;
}

static bool same_origin(const conn_t* c, const char* url, size_t n) {
    return !strncmp(c->origin, url, n) && !c->origin[n];
}

// A free connection, locked: one to url's server if possible. There are as many as tasks that ask, so one is always free.
static conn_t* take_conn(const char* url) {
    const char* host = strstr(url, "://");
    size_t      n    = host ? (size_t)(host + 3 - url) + strcspn(host + 3, "/") : strlen(url);
    if (n >= sizeof conns[0].origin) n = sizeof conns[0].origin - 1;
    conn_t* c = NULL;
    xSemaphoreTake(conns_lock, portMAX_DELAY);
    for (int pass = 0; pass < 3 && !c; pass++)  // same server, unused, any
        for (int i = 0; i < NCONNS && !c; i++) {
            bool fits = pass == 0 ? same_origin(&conns[i], url, n) : pass == 1 ? !conns[i].origin[0] : true;
            if (fits && xSemaphoreTake(conns[i].lock, 0) == pdTRUE) c = &conns[i];
        }
    xSemaphoreGive(conns_lock);
    if (!c) {  // more tasks than connections: wait for one
        c = &conns[0];
        xSemaphoreTake(c->lock, portMAX_DELAY);
    }
    if (!same_origin(c, url, n)) {  // another server: a new connection
        if (c->client) esp_http_client_cleanup(c->client);
        c->client = NULL;
        memcpy(c->origin, url, n);
        c->origin[n] = 0;
    }
    return c;
}

int http_request(const char* url, const char* api_key, const char* json, uint8_t** data, size_t* len) {
    conn_t* c      = take_conn(url);
    int     status = 0;
    for (int attempt = 0; attempt < 2; attempt++) {  // a second try on a fresh connection if the old one dropped
        if (!c->client) {
            esp_http_client_config_t cfg = {
                .url               = url,
                .crt_bundle_attach = esp_crt_bundle_attach,
                .event_handler     = on_http,
                .user_data         = c,
                .timeout_ms        = 15000,
                .buffer_size       = 4096,
                .keep_alive_enable = true,
                .user_agent        = "badge-c3nav",
            };
            c->client = esp_http_client_init(&cfg);
            if (!c->client) break;
        }
        esp_http_client_set_url(c->client, url);
        esp_http_client_set_method(c->client, json ? HTTP_METHOD_POST : HTTP_METHOD_GET);
        esp_http_client_set_header(c->client, "Accept", "application/json");
        if (api_key)
            esp_http_client_set_header(c->client, "X-API-Key", api_key);
        else
            esp_http_client_delete_header(c->client, "X-API-Key");
        if (json) {
            esp_http_client_set_header(c->client, "Content-Type", "application/json");
            esp_http_client_set_post_field(c->client, json, strlen(json));
        } else {
            esp_http_client_delete_header(c->client, "Content-Type");
            esp_http_client_set_post_field(c->client, NULL, 0);
        }
        c->data = NULL;
        c->len = c->cap = 0;
        c->oom          = false;
        esp_err_t err   = esp_http_client_perform(c->client);
        if (err == ESP_OK && !c->oom) {
            status = esp_http_client_get_status_code(c->client);
            break;
        }
        free(c->data);
        c->data = NULL;
        ESP_LOGW(TAG, "%s %s: %s", json ? "POST" : "GET", url, c->oom ? "out of memory" : esp_err_to_name(err));
        esp_http_client_cleanup(c->client);
        c->client = NULL;
        if (c->oom) break;
    }
    if (!c->data) c->data = malloc(1);
    if (c->data) c->data[c->len] = 0;
    *data = c->data;
    *len  = c->data ? c->len : 0;
    c->data = NULL;
    xSemaphoreGive(c->lock);
    return status;
}
