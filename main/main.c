// c3nav, the badge app: display, input, SD card and WiFi around the map core (map.c), positioning (locate.c).
#include <stdlib.h>
#include <string.h>
#include "bsp/device.h"
#include "bsp/display.h"
#include "bsp/input.h"
#include "bsp/storage.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "http.h"
#include "locate.h"
#include "map.h"
#include "net.h"
#include "nvs_flash.h"
#include "pax_gfx.h"
#include "search.h"

static const char* TAG = "c3nav";

// cJSON makes a node per value: the location list alone (~0.5 MB of JSON) needs a few MB, more than the internal RAM, where small allocations would go.
static void* psram_malloc(size_t n) {
    return heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
}

// ---------------------------------------------------------------- input, display

typedef enum {
    INPUT_NONE,
    INPUT_MAP,     // a map_key_t
    INPUT_CHAR,    // a character (a level's short label)
    INPUT_LOCATE,  // L: start / stop positioning
    INPUT_SEARCH,  // S: open the search
} input_t;

static input_t translate(const bsp_input_event_t* e, map_key_t* k, uint32_t* ch) {
    if (e->type == INPUT_EVENT_TYPE_NAVIGATION && e->args_navigation.state) {
        switch (e->args_navigation.key) {
            case BSP_INPUT_NAVIGATION_KEY_LEFT:
                *k = MAP_KEY_LEFT;
                return INPUT_MAP;
            case BSP_INPUT_NAVIGATION_KEY_RIGHT:
                *k = MAP_KEY_RIGHT;
                return INPUT_MAP;
            case BSP_INPUT_NAVIGATION_KEY_UP:
                *k = MAP_KEY_UP;
                return INPUT_MAP;
            case BSP_INPUT_NAVIGATION_KEY_DOWN:
                *k = MAP_KEY_DOWN;
                return INPUT_MAP;
            case BSP_INPUT_NAVIGATION_KEY_PGUP:
                *k = MAP_KEY_LEVEL_UP;
                return INPUT_MAP;
            case BSP_INPUT_NAVIGATION_KEY_PGDN:
                *k = MAP_KEY_LEVEL_DOWN;
                return INPUT_MAP;
            case BSP_INPUT_NAVIGATION_KEY_ESC:
                *k = MAP_KEY_EXIT;
                return INPUT_MAP;
            default:
                break;
        }
    } else if (e->type == INPUT_EVENT_TYPE_KEYBOARD) {
        switch (e->args_keyboard.ascii) {
            case '+':
            case '=':
                *k = MAP_KEY_ZOOM_IN;
                return INPUT_MAP;
            case '-':
                *k = MAP_KEY_ZOOM_OUT;
                return INPUT_MAP;
            case 'h':
            case 'H':
                *k = MAP_KEY_HOME;
                return INPUT_MAP;
            case 'r':
            case 'R':
                *k = MAP_KEY_RELOAD;
                return INPUT_MAP;
            case 'l':
            case 'L':
                return INPUT_LOCATE;
            case 's':
            case 'S':
                return INPUT_SEARCH;
            case 0:
                break;
            default:
                *ch = (unsigned char)e->args_keyboard.ascii;
                return INPUT_CHAR;
        }
    }
    return INPUT_NONE;
}

static bool display_init(pax_buf_t* fb) {
    size_t                     w, h;
    bsp_display_color_format_t fmt;
    bsp_display_endianness_t   endian;
    if (bsp_display_get_parameters(&w, &h, &fmt, &endian) != ESP_OK) return false;
    pax_buf_type_t type;
    switch (fmt) {
        case BSP_DISPLAY_COLOR_FORMAT_16_565RGB:
            type = PAX_BUF_16_565RGB;
            break;
        case BSP_DISPLAY_COLOR_FORMAT_24_888RGB:
            type = PAX_BUF_24_888RGB;
            break;
        default:
            ESP_LOGE(TAG, "unsupported display format %d", (int)fmt);
            return false;
    }
    pax_buf_init(fb, NULL, w, h, type);
    if (!pax_buf_get_pixels(fb)) return false;
    pax_buf_reversed(fb, endian == BSP_DISPLAY_ENDIAN_BIG);
    switch (bsp_display_get_default_rotation()) {
        case BSP_DISPLAY_ROTATION_90:
            pax_buf_set_orientation(fb, PAX_O_ROT_CCW);
            break;
        case BSP_DISPLAY_ROTATION_180:
            pax_buf_set_orientation(fb, PAX_O_ROT_HALF);
            break;
        case BSP_DISPLAY_ROTATION_270:
            pax_buf_set_orientation(fb, PAX_O_ROT_CW);
            break;
        default:
            break;
    }
    return true;
}

static void show(map_t* m, search_t* s) {
    map_draw(m);
    search_draw(s, m);
    pax_join();
    bsp_display_blit(0, 0, pax_buf_get_width(m->fb), pax_buf_get_height(m->fb), pax_buf_get_pixels(m->fb));
}

// ---------------------------------------------------------------- main loop

void app_main(void) {
    // The launcher keeps its settings (incl. the WiFi networks) in NVS: never erase it here.
    esp_err_t res = nvs_flash_init();
    if (res != ESP_OK) ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(res));
    cJSON_InitHooks(&(cJSON_Hooks){.malloc_fn = psram_malloc, .free_fn = free});
    http_init();

    bsp_configuration_t cfg = {.display = {.requested_color_format = BSP_DISPLAY_COLOR_FORMAT_16_565RGB, .num_fbs = 1}};
    static pax_buf_t    fb;
    QueueHandle_t       queue = NULL;
    map_t*              m     = malloc(sizeof *m);  // ~20 KiB
    if (!m || bsp_device_initialize(&cfg) != ESP_OK || !display_init(&fb) || bsp_input_get_queue(&queue) != ESP_OK) {
        ESP_LOGE(TAG, "BSP / display init failed");
        bsp_device_restart_to_launcher();
        return;
    }
    bsp_display_set_backlight_brightness(100);
    // The tile cache (MAP_SD_TILES). Without a card the tiles only come from the server. Mounting never formats.
    res = bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, "/sd");
    if (res != ESP_OK) ESP_LOGW(TAG, "no SD card (%s): tiles are not cached", esp_err_to_name(res));
    net_start();
    map_init(m, &fb, pax_font_sky, queue);

    // The downloads run in the map workers (map.c), which wake this loop through the input queue when one is done; so a key is handled at once, whatever the network does. Otherwise it looks once a second (failed tiles are retried after a while), twice a second while locating or without WiFi (the status line).
    bool            dirty = true, quit = false, go_there = false;
    uint32_t        seq   = 0;
    static search_t search;
    while (!quit) {
        bool online = net_is_connected();
        m->status   = !online ? net_status() : locate_status();
        dirty |= map_update(m, online);
        map_position_t pos;
        if (locate_poll(&pos, &seq)) {
            map_set_position(m, &pos, go_there);
            if (pos.valid) go_there = false;
            dirty = true;
        }
        if (dirty) {
            show(m, &search);
            dirty = false;
        }
        bsp_input_event_t e;
        TickType_t        wait = !online || locate_enabled() ? pdMS_TO_TICKS(500) : pdMS_TO_TICKS(1000);
        if (xQueueReceive(queue, &e, wait) == pdTRUE) {
            if (search.open) {  // takes every key while open
                if (search_input(&search, m, &e)) dirty = true;
                continue;
            }
            map_key_t k  = MAP_KEY_NONE;
            uint32_t  ch = 0;
            switch (translate(&e, &k, &ch)) {
                case INPUT_MAP:
                    quit  = map_key(m, k);
                    dirty = true;
                    break;
                case INPUT_CHAR:
                    if (map_key_char(m, ch)) dirty = true;
                    break;
                case INPUT_SEARCH:
                    if (!m->ready) break;
                    search_open(&search);
                    dirty = true;
                    break;
                case INPUT_LOCATE:
                    if (!m->ready) break;
                    go_there = !locate_enabled();
                    locate_set_enabled(go_there, m->meta.api_key);
                    if (!go_there) map_set_position(m, &(map_position_t){0}, false);
                    dirty = true;
                    break;
                default:
                    break;
            }
        } else {
            dirty = dirty || !online || locate_enabled();  // the status line may have changed
        }
    }

    locate_set_enabled(false, "");
    map_free(m);
    bsp_device_restart_to_launcher();
}
