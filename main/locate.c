// Positioning as the c3nav app does it (c3nav.js _wifi_scan_results / _after_scan_results): a WiFi scan, sent to positioning/locate/ together with the distances measured to the peers the server suggested last time (suggested_peers) and to those that announce 802.11mc (FTM responder).
//
// The distances (round trip time, FTM) are measured by ftm.c, only with CONFIG_C3NAV_WIFI_RTT: without it the server locates by the scan alone.
#include "locate.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "ftm.h"
#include "http.h"
#include "net.h"

#define MAX_APS      40
#define MAX_RANGED   8      // FTM sessions per round
#define ROUND_MS     5000   // c3nav.js sends at most every 4 s
#define KEEP_US      75000000  // a round without a position keeps the last one this long (_set_user_location)

static SemaphoreHandle_t lock;
static TaskHandle_t      task;
static volatile bool     enabled;
static char              api_key[96];
static map_position_t    result;
static uint32_t          result_seq;
static int64_t           result_at;
static char              status[64];

typedef struct {
    uint8_t bssid[6];
} peer_t;
static peer_t suggested[MAX_RANGED];  // from the last answer
static int    nsuggested;

static void set_status(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_status(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    xSemaphoreTake(lock, portMAX_DELAY);
    vsnprintf(status, sizeof status, fmt, ap);
    xSemaphoreGive(lock);
    va_end(ap);
}

static void publish(const map_position_t* p) {
    xSemaphoreTake(lock, portMAX_DELAY);
    int64_t now = esp_timer_get_time();
    if (p->valid || now - result_at > KEEP_US) {
        result = *p;
        result_seq++;
        if (p->valid) result_at = now;
    }
    xSemaphoreGive(lock);
}

// ---------------------------------------------------------------- the request

static int frequency(int channel) {
    return channel == 14 ? 2484 : 2407 + 5 * channel;  // the C6 is 2.4 GHz only
}

static void bssid_str(const uint8_t* b, char* out) {
    sprintf(out, "%02x:%02x:%02x:%02x:%02x:%02x", b[0], b[1], b[2], b[3], b[4], b[5]);
}

static bool parse_bssid(const char* s, uint8_t* b) {
    return s && sscanf(s, "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6;
}

// An SSID is any 32 bytes: keep valid UTF-8, replace the rest, so that the server can parse the JSON.
static void ssid_str(const uint8_t* s, char* out) {
    size_t o = 0;
    for (size_t i = 0; i < 32 && s[i];) {
        unsigned c = s[i], n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        bool     ok = n && i + n <= 32 && (n > 1 || c >= 0x20);
        for (unsigned k = 1; ok && k < n; k++) ok = (s[i + k] & 0xC0) == 0x80;
        if (ok) {
            memcpy(out + o, s + i, n);
            o += n;
            i += n;
        } else {
            out[o++] = '?';
            i++;
        }
    }
    out[o] = 0;
}

static bool was_suggested(const uint8_t* bssid) {
    for (int i = 0; i < nsuggested; i++)
        if (!memcmp(suggested[i].bssid, bssid, 6)) return true;
    return false;
}

static void read_answer(const cJSON* json, map_position_t* p) {
    const cJSON* loc    = cJSON_GetObjectItemCaseSensitive(json, "location");
    const cJSON* coords = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(loc, "geometry"), "coordinates");
    const cJSON* level  = cJSON_GetObjectItemCaseSensitive(loc, "level");
    const cJSON* prec   = cJSON_GetObjectItemCaseSensitive(json, "precision");
    const cJSON* title  = cJSON_GetObjectItemCaseSensitive(loc, "title");
    if (cJSON_IsNumber(level) && cJSON_GetArraySize(coords) >= 2) {
        p->valid     = true;
        p->level     = level->valueint;
        p->x         = cJSON_GetArrayItem(coords, 0)->valuedouble;
        p->y         = cJSON_GetArrayItem(coords, 1)->valuedouble;
        p->precision = cJSON_IsNumber(prec) ? prec->valuedouble : -1;
        snprintf(p->title, sizeof p->title, "%s", cJSON_IsString(title) ? title->valuestring : "");
    }
    nsuggested = 0;
    const cJSON* s;
    cJSON_ArrayForEach(s, cJSON_GetObjectItemCaseSensitive(json, "suggested_peers")) {
        if (nsuggested < MAX_RANGED && parse_bssid(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(s, "bssid")), suggested[nsuggested].bssid)) nsuggested++;
    }
}

static void locate_round(void) {
    static wifi_ap_record_t aps[MAX_APS];
    static ftm_range_t      ranged[MAX_APS];
    static bool             has_range[MAX_APS];

    wifi_scan_config_t scan = {.scan_type = WIFI_SCAN_TYPE_ACTIVE};
    uint16_t           n    = MAX_APS;
    if (esp_wifi_scan_start(&scan, true) != ESP_OK || esp_wifi_scan_get_ap_records(&n, aps) != ESP_OK) {
        set_status("locate: scan failed");
        return;
    }

    // Range the suggested peers first, then the others that announce FTM.
    int tried = 0, nranged = 0;
    memset(has_range, 0, sizeof has_range);
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < n && tried < MAX_RANGED && ftm_possible(); i++) {
            bool want = pass == 0 ? was_suggested(aps[i].bssid) : aps[i].ftm_responder && !was_suggested(aps[i].bssid);
            if (!want) continue;
            tried++;
            has_range[i] = ftm_measure(&aps[i], &ranged[i]);
            nranged += has_range[i];
        }

    // LocateRequestSchema: wifi_peers (LocateWifiPeerSchema), ibeacon_peers
    cJSON* root  = cJSON_CreateObject();
    cJSON* peers = cJSON_AddArrayToObject(root, "wifi_peers");
    cJSON_AddArrayToObject(root, "ibeacon_peers");
    for (int i = 0; i < n; i++) {
        char   bssid[18], ssid[33 * 4];
        cJSON* o = cJSON_CreateObject();
        bssid_str(aps[i].bssid, bssid);
        ssid_str(aps[i].ssid, ssid);
        cJSON_AddStringToObject(o, "bssid", bssid);
        cJSON_AddStringToObject(o, "ssid", ssid);
        cJSON_AddNumberToObject(o, "rssi", aps[i].rssi < 0 ? aps[i].rssi : -1);
        cJSON_AddNumberToObject(o, "frequency", frequency(aps[i].primary));
        cJSON_AddBoolToObject(o, "supports80211mc", aps[i].ftm_responder || has_range[i]);
        if (has_range[i]) {
            cJSON_AddNumberToObject(o, "distance", ranged[i].dist_cm / 100.0);
            cJSON_AddNumberToObject(o, "distance_sd", ranged[i].dist_sd_cm / 100.0);
            cJSON_AddNumberToObject(o, "ranging_attempts", ranged[i].attempts);
            cJSON_AddNumberToObject(o, "ranging_successes", ranged[i].successes);
        }
        cJSON_AddItemToArray(peers, o);
    }
    char* body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return;

    uint8_t* data   = NULL;
    size_t   len    = 0;
    int      code   = http_request(MAP_API "positioning/locate/", api_key, body, &data, &len);
    cJSON*   answer = code == 200 ? cJSON_ParseWithLength((const char*)data, len) : NULL;
    cJSON_free(body);
    free(data);
    if (!answer) {
        set_status("locate: HTTP %d", code);
        return;
    }
    map_position_t p = {0};
    read_answer(answer, &p);
    cJSON_Delete(answer);
    publish(&p);

    char rtt[32] = "";
#if CONFIG_C3NAV_WIFI_RTT
    snprintf(rtt, sizeof rtt, ", %d %s", nranged, ftm_state());
#endif
    if (p.valid && p.precision > 0)
        set_status("%d APs%s: +-%.0f m", n, rtt, p.precision);
    else if (p.valid)
        set_status("%d APs%s: located", n, rtt);
    else
        set_status("%d APs%s: no position", n, rtt);
}

static void locate_task(void* arg) {
    ftm_init();
    for (;;) {
        if (!enabled) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (net_is_connected())
            locate_round();
        else
            set_status("locate: waiting for WiFi");
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ROUND_MS));  // a toggle wakes it early
    }
}

void locate_set_enabled(bool on, const char* key) {
    if (!lock) lock = xSemaphoreCreateMutex();
    xSemaphoreTake(lock, portMAX_DELAY);
    if (on) {
        snprintf(api_key, sizeof api_key, "%s", key);
        snprintf(status, sizeof status, "locating...");
        result     = (map_position_t){0};
        result_at  = 0;
        nsuggested = 0;
        ftm_reset();
    }
    enabled = on;
    xSemaphoreGive(lock);
    if (!task) xTaskCreatePinnedToCore(locate_task, "locate", 8192, NULL, 4, &task, 1);
    xTaskNotifyGive(task);
}

bool locate_enabled(void) {
    return enabled;
}

bool locate_poll(map_position_t* p, uint32_t* seq) {
    if (!lock) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    bool fresh = *seq != result_seq;
    if (fresh) {
        *p   = result;
        *seq = result_seq;
    }
    xSemaphoreGive(lock);
    return fresh;
}

const char* locate_status(void) {
    return enabled ? status : NULL;  // read without the lock: a torn line at worst
}
