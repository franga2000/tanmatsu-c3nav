// HTTP(S) requests over keep-alive connections, for the map workers (map.c, api.c) and positioning (locate.c).
#pragma once
#include <stddef.h>
#include <stdint.h>

void http_init(void);  // once, before the first request
/** A GET, or a POST of json (sent as application/json) when it is not NULL; api_key (X-API-Key) may be NULL. Safe to call from several tasks at once. Returns the status, 0 on a network error; then *data (malloc'd, NUL terminated, for the caller to free) holds the body, also of an error answer. **/
int http_request(const char* url, const char* api_key, const char* json, uint8_t** data, size_t* len);
