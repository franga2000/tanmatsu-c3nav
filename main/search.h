// The search overlay: type a name, pick a result, the map goes there (map_show_place).
#pragma once

#include <stdbool.h>
#include "bsp/input.h"
#include "map.h"

#define SEARCH_RESULTS 8

typedef struct {
    bool open;
    char query[48];               // UTF-8
    int  results[SEARCH_RESULTS];  // indices into map_t.places, best first
    int  nresults, selected;
    int  searched;                 // map_t.nplaces the results were made from (the places come after the map data)
} search_t;

void search_open(search_t* s);
bool search_input(search_t* s, map_t* m, const bsp_input_event_t* e);  // true if the picture changed; ESC closes, ENTER goes to the selected result
void search_draw(search_t* s, map_t* m);                               // over the map, when open
