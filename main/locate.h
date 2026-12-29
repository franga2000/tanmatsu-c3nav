// Positioning on the badge: WiFi scan and round trip time ranging through the C6, located by c3nav (positioning/locate/).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "map.h"

// Starts (or stops) locating in the background; api_key must be a session key, locate/ is a POST.
void        locate_set_enabled(bool on, const char* api_key);
bool        locate_enabled(void);
// Copies the latest result into *p if it is newer than *seq; true if so.
bool        locate_poll(map_position_t* p, uint32_t* seq);
const char* locate_status(void);  // short text for the status line, NULL when off
