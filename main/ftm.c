// FTM through the C6 (CONFIG_C3NAV_WIFI_RTT). The radio is the C6, running ESP-Hosted: ESP-Hosted does not forward esp_wifi_ftm_*(). The C6 firmware of why2025-tanmatsu (c6-hosted/fork/slave/main/slave_ftm.c) does the FTM session for us over the custom RPC channel: a request with SLAVE_FTM_MSG_REQ, the result back as custom data SLAVE_FTM_MSG_RESULT. A C6 firmware without that handler answers the request with an error: then positioning goes on without ranging.
#include "ftm.h"
#include <string.h>
#include "esp_hosted.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

// ---- wire format of slave_ftm.h (keep equal)
#define FTM_MSG_REQ    0xC3FA0001u
#define FTM_MSG_RESULT 0xC3FA0002u

typedef struct __attribute__((packed)) {
    uint8_t  mac[6];
    uint8_t  channel;
    uint8_t  frm_count;
    uint16_t burst_period;
} ftm_req_t;

typedef struct __attribute__((packed)) {
    uint8_t  mac[6];
    uint8_t  status;  // 0: success
    uint8_t  frm_count;
    uint8_t  entries;
    int8_t   rssi;
    uint32_t rtt_est_ns;
    int32_t  dist_cm;
    uint32_t dist_sd_cm;
} ftm_result_t;
// ----

#define FTM_FRAMES  16
#define FTM_WAIT_MS 6000  // the C6 gives up after 4 s

static const char* TAG = "ftm";

static QueueHandle_t results;
static enum { UNKNOWN, NONE, MAYBE, WORKS } support;  // NONE: not in the C6 firmware; MAYBE: its version allows it, no answer yet
static int silent;                                     // requests accepted without a result coming back

// Runs in the ESP-Hosted RPC thread: only queue it.
static void on_result(uint32_t msg_id, const uint8_t* data, size_t len) {
    if (len == sizeof(ftm_result_t)) xQueueSend(results, data, 0);
}

static void no_ftm(const char* why) {
    ESP_LOGW(TAG, "no ranging (%s): positioning by the scan alone", why);
    support = NONE;
}

void ftm_init(void) {
    results = xQueueCreate(4, sizeof(ftm_result_t));
    esp_hosted_register_custom_callback(FTM_MSG_RESULT, on_result);
}

void ftm_reset(void) {
    support = UNKNOWN;
    silent  = 0;
}

// Custom RPC with message IDs exists from ESP-Hosted 2.8.2 on: an older firmware might not answer the request at all (a 5 s RPC timeout every time) or read it as something else, so it is not even asked. A newer one without the FTM handler (the original firmware) refuses the request at once, see ftm_measure().
bool ftm_possible(void) {
    if (support != UNKNOWN) return support != NONE;
    esp_hosted_coprocessor_fwver_t v = {0};
    if (esp_hosted_get_coprocessor_fwversion(&v) != ESP_OK) {
        no_ftm("C6 firmware version unknown");
        return false;
    }
    ESP_LOGI(TAG, "C6 firmware: ESP-Hosted %lu.%lu.%lu", (unsigned long)v.major1, (unsigned long)v.minor1, (unsigned long)v.patch1);
    if (v.major1 < 2 || (v.major1 == 2 && (v.minor1 < 8 || (v.minor1 == 8 && v.patch1 < 2)))) {
        no_ftm("C6 firmware older than ESP-Hosted 2.8.2");
        return false;
    }
    support = MAYBE;
    return true;
}

// The C6 answers every request it takes with a result (also a failed or timed out session), so silence means the request went nowhere: after two of those ranging is given up as well.
bool ftm_measure(const wifi_ap_record_t* ap, ftm_range_t* out) {
    ftm_req_t req = {.channel = ap->primary, .frm_count = FTM_FRAMES, .burst_period = 2};
    memcpy(req.mac, ap->bssid, 6);
    xQueueReset(results);
    if (esp_hosted_send_custom_data(FTM_MSG_REQ, (const uint8_t*)&req, sizeof req) != ESP_OK) {
        no_ftm("the C6 firmware has no FTM handler");
        return false;
    }
    int64_t until = esp_timer_get_time() + FTM_WAIT_MS * 1000LL;
    for (int64_t now; (now = esp_timer_get_time()) < until;) {
        ftm_result_t r;
        if (xQueueReceive(results, &r, pdMS_TO_TICKS((until - now) / 1000 + 1)) != pdTRUE) break;
        if (memcmp(r.mac, ap->bssid, 6)) continue;  // a late answer to an earlier request
        support = WORKS;
        silent  = 0;
        *out    = (ftm_range_t){.dist_cm = r.dist_cm, .dist_sd_cm = r.dist_sd_cm, .attempts = r.frm_count, .successes = r.entries};
        return r.status == 0 && r.entries > 0;
    }
    if (support != WORKS && ++silent >= 2) no_ftm("no answer from the C6");
    return false;
}

const char* ftm_state(void) {
    return support == NONE ? "no RTT in C6 fw" : "RTT";  // without ranging the server still locates by the scan
}
