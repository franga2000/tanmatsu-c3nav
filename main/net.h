#pragma once
#include <stdbool.h>

void        net_start(void);  // background: start the radio and connect to a saved network
bool        net_is_connected(void);
const char* net_status(void);  // short text for the status line
