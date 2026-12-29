// Round trip time ranging (802.11mc FTM) through the C6, for locate.c. Only with CONFIG_C3NAV_WIFI_RTT; without it nothing is ranged and positioning uses the scan alone.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_wifi_types.h"
#include "sdkconfig.h"

typedef struct {
    int32_t  dist_cm;
    uint32_t dist_sd_cm;
    uint8_t  attempts, successes;
} ftm_range_t;

#if CONFIG_C3NAV_WIFI_RTT
void        ftm_init(void);      // once, from the task that ranges
void        ftm_reset(void);     // ask the C6 again: its firmware may have been updated
bool        ftm_possible(void);  // whether ranging is worth a try with this C6 firmware
bool        ftm_measure(const wifi_ap_record_t* ap, ftm_range_t* out);
const char* ftm_state(void);     // for the status line
#else
static inline void ftm_init(void) {}
static inline void ftm_reset(void) {}
static inline bool ftm_possible(void) {
    return false;
}
static inline bool ftm_measure(const wifi_ap_record_t* ap, ftm_range_t* out) {
    return false;
}
#endif
