// c3nav: a slippy map of the c3nav tiles.
//
//   map.c     view, tile cache (in RAM and on the SD card), levels, labels, key handling, drawing into a pax buffer
//   api.c     the c3nav API: session key, map settings, bounds, levels, labels and searchable locations
//   search.c  the search overlay: finds a location by name and shows it on the map
//   http.c    HTTP(S) over keep-alive connections
//   main.c    the badge app: BSP display, input and SD card, WiFi via net.c, positioning via locate.c
//
// Like the web client (c3nav.js), the map comes from the API: the bounds, the initial view and level, the tile server, the levels (those not on top of another one, by altitude) and the location labels. Every API request carries X-API-Key, a session key from auth/session/ (the guest key "anonymous" is read-only, and positioning/locate/ is a POST).
//
// Nothing in the UI loop waits for the network: map_update() only hands jobs (map data, a tile, the labels) to MAP_WORKERS background tasks and takes in what they have finished; the workers wake the UI loop through its input queue. So on a slow network keys and redraws still come at once, and a tile that is no longer wanted does not hold up the others for long: the next free worker takes the wanted tile nearest the centre.
//
// Tiles are 256 px (the server sends 257 px with a one pixel overlap, which is cropped), in Leaflet's CRS.Simple: at zoom z one map unit (metre) is 2^z px, y points up. The view is always aligned to whole tiles and the display zoom changes in powers of two, so tiles are never scaled freely: at display zoom d the tiles of zoom max(d, MAP_TILE_ZMIN) are used, and below MAP_TILE_ZMIN they are shrunk by an integer factor (box filter) once, when loaded. Higher zoom tiles are only requested when the lower ones would have to be upscaled.
//
// The tiles as the server sends them are kept on the SD card in MAP_SD_TILES/<level>/<z>/<x>/<y>.png (or .webp), an empty file for a 404; a worker reads a tile from there before it asks the server. tools/preload_tiles.py fills that directory on a PC. MAP_KEY_RELOAD fetches the visible tiles from the server again and replaces them on the card.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "pax_gfx.h"

#define MAP_API       "https://40c3.c3nav.de/api/v2/"
#define MAP_THEME     0
#define MAP_TILE_SIZE 256
#define MAP_TILE_ZMIN 1   // lowest tile zoom ever requested
#define MAP_TILE_ZMAX 5   // highest tile zoom (the web's maxNativeZoom)
#define MAP_DISP_ZMIN -1  // display zoom range; below MAP_TILE_ZMIN the tiles are shrunk
#define MAP_DISP_ZMAX MAP_TILE_ZMAX
#define MAP_LOCATE_Z  3   // zoom when jumping to the own position (as the web does)
#define MAP_CACHE     160  // must exceed the visible tile count at MAP_DISP_ZMIN (13x8 on 800x480)
#define MAP_LEVELS    16
#define MAP_WORKERS   2    // downloads at once (each its own keep-alive connection)
#define MAP_SD_TILES  "/sd/c3nav/tiles"  // the tile cache on the SD card (mounted at /sd by main.c)

typedef enum {
    MAP_KEY_NONE,
    MAP_KEY_LEFT,
    MAP_KEY_RIGHT,
    MAP_KEY_UP,
    MAP_KEY_DOWN,
    MAP_KEY_ZOOM_IN,
    MAP_KEY_ZOOM_OUT,
    MAP_KEY_LEVEL_UP,
    MAP_KEY_LEVEL_DOWN,
    MAP_KEY_HOME,
    MAP_KEY_RELOAD,  // fetch the visible tiles from the server again
    MAP_KEY_EXIT,
} map_key_t;

typedef enum {
    TILE_FREE,
    TILE_LOADING,  // a worker is fetching it
    TILE_OK,       // buf holds the (shrunk) tile
    TILE_EMPTY,    // 404: outside the map
    TILE_FAILED,   // network/decode error, retried after a while
    TILE_STALE,    // to be fetched from the server, not the SD card (MAP_KEY_RELOAD)
} map_tile_state_t;

typedef struct {
    map_tile_state_t state;
    int              level, z, x, y;  // level id, tile zoom and coordinates
    int              shrink;          // log2 of the downscale factor
    uint32_t         used;            // LRU stamp
    int64_t          failed_at;
    pax_buf_t        buf;
} map_tile_t;

typedef struct {
    int  id;
    char label[24];  // short_label
} map_level_t;

typedef struct {
    int   level;               // level id
    float x, y;                // map coordinates
    float min_zoom, max_zoom;  // effective_label_settings
    int   font_size;           // px
    char* text;                // wrapped as the web does it, lines separated by '\n'
} map_label_t;

// A searchable location with a point (map/locations/), for search.c.
typedef struct {
    int         level;  // level id, maybe a sub-level (see map_display_level)
    float       x, y;   // map coordinates
    const char* title;  // title, subtitle and keywords share one allocation, owned by title
    const char* subtitle;
    const char* keywords;  // add_search
} map_place_t;

typedef struct {
    bool   valid;
    int    level;      // level id
    double x, y;       // map coordinates
    double precision;  // metres, < 0 if unknown
    char   title[64];
} map_position_t;

// The map data from the API (api.c).
typedef struct {
    char        api_key[96];
    char        tile_server[128];
    double      bounds[4];   // x0, y0, x1, y1
    double      initial[4];  // initial_bounds
    int         initial_level;
    map_level_t levels[MAP_LEVELS];  // lowest first
    int         nlevels;
    struct {
        int id, on_top_of;  // a level drawn on top of another one (not in levels)
    } sublevels[MAP_LEVELS];
    int nsublevels;
} map_meta_t;

typedef enum { JOB_IDLE, JOB_QUEUED, JOB_RUNNING, JOB_DONE } map_job_state_t;
typedef enum { JOB_META, JOB_LABELS, JOB_TILE } map_job_kind_t;

// One unit of background work. The UI loop owns it while IDLE or DONE, a worker while RUNNING; the state changes under map_t.lock.
typedef struct {
    map_job_state_t state;
    map_job_kind_t  kind;
    // in
    int             level, z, x, y, shrink;  // JOB_TILE
    bool            online;                  // JOB_TILE: may ask the server
    bool            reload;                  // JOB_TILE: from the server even if the SD card has it
    pax_buf_type_t  type;                    // of the framebuffer
    char            url[192];
    char            api_key[96];             // JOB_LABELS
    // out
    bool            ok;
    int             status;  // HTTP
    pax_buf_t       buf;     // JOB_TILE
    map_meta_t      meta;    // JOB_META
    map_label_t*    labels;  // JOB_LABELS
    int             nlabels;
    map_place_t*    places;  // JOB_LABELS
    int             nplaces;
} map_job_t;

typedef struct {
    pax_buf_t*        fb;
    const pax_font_t* font;
    const char*       status;  // shown in the status line when set (e.g. the WiFi state)
    int               zoom;    // display zoom
    int64_t           ox, oy;  // screen origin in display pixels, a multiple of the displayed tile size
    uint32_t          clock;
    map_tile_t        tiles[MAP_CACHE];
    map_job_t         jobs[MAP_WORKERS];
    SemaphoreHandle_t lock;    // guards the jobs' state
    SemaphoreHandle_t queued;  // counts the queued jobs, for the workers
    QueueHandle_t     wake;    // the UI loop's input queue: a worker sends it an event of type NONE when a job is done

    bool           ready;         // meta loaded
    bool           labels_ready;  // labels and places loaded
    int64_t        meta_retry_at, labels_retry_at;  // next attempt after a failure
    map_meta_t     meta;
    int            level;  // index into meta.levels
    map_label_t*   labels;
    int            nlabels;
    map_place_t*   places;  // searchable locations
    int            nplaces;
    map_position_t me;
    map_position_t found;  // the location the search went to, marked on the map until H
} map_t;

void map_init(map_t* m, pax_buf_t* fb, const pax_font_t* font, QueueHandle_t wake);  // also starts the workers
void map_free(map_t* m);  // only at exit: workers may still run (their results are dropped with the process)
bool map_key(map_t* m, map_key_t k);          // true: the user asked to leave
bool map_key_char(map_t* m, uint32_t ch);     // picks the level with this short label; true if there is one
void map_set_position(map_t* m, const map_position_t* p, bool go_there);  // the own position (go_there: switch level and centre on it)
void map_show_place(map_t* m, const map_place_t* p);  // switches to its level, centres on it (zoom at least MAP_LOCATE_Z) and marks it
int  map_display_level(const map_t* m, int id);       // index into meta.levels of the level a level id is drawn on (a sub-level: its base), or -1
void map_draw(map_t* m);                      // draws into m->fb (the caller shows it)
// Never blocks: takes in finished jobs and hands out new ones (map data first, then the visible tiles, then the labels). Call it after every key, on a wake event and about once a second (retries). Offline only tiles from the SD card are loaded. True if the picture changed.
bool map_update(map_t* m, bool online);

// api.c, run by the workers
bool map_api_load(map_meta_t* meta);  // session key, settings, bounds and levels
// map/locations/?searchable=true (~0.5 MB): the labels and the places (every location with a point)
bool map_api_load_locations(const char* api_key, map_label_t** labels, int* nlabels, map_place_t** places, int* nplaces);
void map_api_free_labels(map_label_t* labels, int n);
void map_api_free_places(map_place_t* places, int n);
