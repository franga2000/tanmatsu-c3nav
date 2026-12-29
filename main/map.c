// Slippy map core: view, tile cache, levels, labels, keys, drawing. See map.h.
#include "map.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "bsp/input.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "http.h"
#include "pax_codecs.h"
#include "pax_fonts.h"
#include "pax_text.h"
#include "sdkconfig.h"
#if CONFIG_C3NAV_TILES_WEBP
#include "webp/decode.h"
#define TILE_EXT "webp"
#else
#define TILE_EXT "png"
#endif

#define RETRY_US    5000000
#define BG          0xFFDCDCDC  // --color-leaflet-background
#define PENDING     0xFFCFCFCF  // tile not loaded yet
#define HUD_BG      0xC0202028
#define HUD_FG      0xFFFFFFFF
#define HUD_SIZE    16
#define LABEL_BG    0x99FFFFFF  // --color-overlay-background: rgba(255,255,255,0.6)
#define LABEL_FG    0xFF000000
#define LABEL_FONT  pax_font_saira_regular
#define LABEL_PAD   0.2  // the &#8239; around every line, in em
#define LABEL_GAP   5    // L.LayerGroup.collision({margin: 5})
#define LEVEL_BTN   36   // level control button size
#define ME_COLOR    0x3388FF  // Leaflet's default path colour
#define FOUND_COLOR 0xFFE0301E  // the search result's pin
#define MAX_PLACED  256

static int64_t floor_div(int64_t a, int64_t b) {
    return a / b - (a % b != 0 && (a < 0) != (b < 0));
}

static int tile_zoom(int zoom) {
    return zoom < MAP_TILE_ZMIN ? MAP_TILE_ZMIN : zoom;
}

static int shrink_of(int zoom) {
    return tile_zoom(zoom) - zoom;
}

static int tile_px(int zoom) {
    return MAP_TILE_SIZE >> shrink_of(zoom);
}

static int screen_w(map_t* m) {
    return pax_buf_get_width(m->fb);
}

static int screen_h(map_t* m) {
    return pax_buf_get_height(m->fb);
}

static int hud_h(void) {
    return 2 * HUD_SIZE + 12;
}

static int level_id(map_t* m) {
    return m->meta.nlevels ? m->meta.levels[m->level].id : 0;
}

// Map coordinates (y up) to screen pixels at the current zoom.
static double to_sx(map_t* m, double x) {
    return ldexp(x, m->zoom) - m->ox;
}

static double to_sy(map_t* m, double y) {
    return -ldexp(y, m->zoom) - m->oy;
}

// Puts display pixel (cx, cy) as close to the screen centre as the tile grid allows.
static void set_center(map_t* m, double cx, double cy) {
    int s = tile_px(m->zoom);
    m->ox = (int64_t)floor((cx - screen_w(m) / 2.0) / s + 0.5) * s;
    m->oy = (int64_t)floor((cy - screen_h(m) / 2.0) / s + 0.5) * s;
}

static void center_on(map_t* m, double x, double y) {
    set_center(m, ldexp(x, m->zoom), -ldexp(y, m->zoom));
}

static bool select_level(map_t* m, int id) {
    for (int i = 0; i < m->meta.nlevels; i++)
        if (m->meta.levels[i].id == id) {
            m->level = i;
            return true;
        }
    return false;
}

// The web fits initial_bounds into the window; here: the largest whole zoom at which they fit above the status line.
static void go_home(map_t* m) {
    double w = m->meta.initial[2] - m->meta.initial[0], h = m->meta.initial[3] - m->meta.initial[1];
    m->zoom  = MAP_DISP_ZMIN;
    while (m->zoom < MAP_DISP_ZMAX && ldexp(w, m->zoom + 1) <= screen_w(m) && ldexp(h, m->zoom + 1) <= screen_h(m) - hud_h()) m->zoom++;
    if (!select_level(m, m->meta.initial_level)) m->level = 0;
    center_on(m, (m->meta.initial[0] + m->meta.initial[2]) / 2, (m->meta.initial[1] + m->meta.initial[3]) / 2);
}

static void set_zoom(map_t* m, int zoom) {
    if (zoom < MAP_DISP_ZMIN || zoom > MAP_DISP_ZMAX) return;
    double f  = ldexp(1.0, zoom - m->zoom);
    double cx = (m->ox + screen_w(m) / 2.0) * f, cy = (m->oy + screen_h(m) / 2.0) * f;
    m->zoom   = zoom;
    set_center(m, cx, cy);
}

// ---------------------------------------------------------------- cache

static map_tile_t* find_tile(map_t* m, int level, int z, int x, int y) {
    for (int i = 0; i < MAP_CACHE; i++) {
        map_tile_t* t = &m->tiles[i];
        if (t->state != TILE_FREE && t->level == level && t->z == z && t->x == x && t->y == y && t->shrink == shrink_of(m->zoom)) return t;
    }
    return NULL;
}

static void drop_tile(map_tile_t* t) {
    if (t->state == TILE_OK) pax_buf_destroy(&t->buf);
    t->state = TILE_FREE;
}

// A free slot, or the least recently used one (visible tiles are always stamped newer, see visible()).
static map_tile_t* alloc_tile(map_t* m) {
    map_tile_t* lru = &m->tiles[0];
    for (int i = 0; i < MAP_CACHE; i++) {
        if (m->tiles[i].state == TILE_FREE) return &m->tiles[i];
        if (m->tiles[i].state != TILE_LOADING && (lru->state == TILE_LOADING || m->tiles[i].used < lru->used)) lru = &m->tiles[i];
    }
    drop_tile(lru);
    return lru;
}

// ---------------------------------------------------------------- tiles (workers)

// Decodes a server tile (PNG, or WebP with CONFIG_C3NAV_TILES_WEBP), crops it from 257 px to 256 and shrinks it by 2^shrink (box filter) into out, in the framebuffer's format. Runs in a worker.
static bool make_tile(pax_buf_t* out, pax_buf_type_t type, int shrink, const uint8_t* data, size_t len) {
    int w = 0, h = 0;
#if CONFIG_C3NAV_TILES_WEBP
    // B, G, R, A in memory: on a little-endian CPU the 0xAARRGGBB of PAX_BUF_32_8888ARGB
    uint8_t*        bgra = WebPDecodeBGRA(data, len, &w, &h);
    const uint32_t* px   = (const uint32_t*)bgra;
#else
    pax_buf_t src;
    if (!pax_decode_png_buf(&src, data, len, PAX_BUF_32_8888ARGB, 0)) return false;
    const uint32_t* px = pax_buf_get_pixels(&src);
    w = pax_buf_get_width(&src);
    h = pax_buf_get_height(&src);
#endif
    bool ok = px && w >= MAP_TILE_SIZE && h >= MAP_TILE_SIZE;
    int  f = 1 << shrink, s = MAP_TILE_SIZE / f;
    if (ok) ok = pax_buf_init(out, NULL, s, s, type);
    if (ok) {
        for (int y = 0; y < s; y++)
            for (int x = 0; x < s; x++) {
                uint32_t sum[4] = {0};
                for (int dy = 0; dy < f; dy++)
                    for (int dx = 0; dx < f; dx++) {
                        uint32_t c = px[(y * f + dy) * w + x * f + dx];
                        for (int ch = 0; ch < 4; ch++) sum[ch] += (c >> (ch * 8)) & 0xFF;
                    }
                uint32_t c = 0;
                for (int ch = 0; ch < 4; ch++) c |= (sum[ch] / (f * f)) << (ch * 8);
                pax_set_pixel(out, c, x, y);
            }
    }
#if CONFIG_C3NAV_TILES_WEBP
    WebPFree(bgra);
#else
    pax_buf_destroy(&src);
#endif
    return ok;
}

// ---------------------------------------------------------------- SD card cache (workers)

#define SD_PATH 96  // MAP_SD_TILES/<level>/<z>/<x>/<y>.webp with four ints

static void sd_path(char* out, size_t n, const map_job_t* j) {
    snprintf(out, n, MAP_SD_TILES "/%d/%d/%d/%d." TILE_EXT, j->level, j->z, j->x, j->y);
}

// A tile as the server sent it: 200 with its data, 404 for an empty file (outside the map), 0 if the card does not have it.
static int sd_read(const char* path, uint8_t** data, size_t* len) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    uint8_t* d      = malloc(st.st_size + 1);
    int      status = 0;
    if (d && fread(d, 1, st.st_size, f) == (size_t)st.st_size) {
        *data  = d;
        *len   = st.st_size;
        status = st.st_size ? 200 : 404;
    } else {
        free(d);
    }
    fclose(f);
    return status;
}

// Makes the directories of path, up to its last '/'.
static void sd_mkdirs(const char* path) {
    char dir[SD_PATH + 4];
    snprintf(dir, sizeof dir, "%s", path);
    for (char* p = strchr(dir + 1, '/'); p; p = strchr(p + 1, '/')) {
        *p = 0;
        mkdir(dir, 0777);  // fails for those that exist
        *p = '/';
    }
}

// Stores a tile (len 0: a 404), through a temporary file so that a reset or a pulled card never leaves half a tile under its name. Without a card it does nothing.
static void sd_write(const char* path, const uint8_t* data, size_t len) {
    char tmp[SD_PATH + 4];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE* f = fopen(tmp, "wb");
    if (!f) {
        sd_mkdirs(tmp);
        f = fopen(tmp, "wb");
        if (!f) return;
    }
    bool ok = fwrite(data, 1, len, f) == len;
    ok      = fclose(f) == 0 && ok;
    if (ok) {
        unlink(path);  // FAT does not rename onto an existing file
        ok = rename(tmp, path) == 0;
    }
    if (!ok) unlink(tmp);
}

// From the SD card if it has the tile (unless reloading), else from the server (when online), which then goes onto the card.
static void load_tile(map_job_t* j) {
    char     path[SD_PATH];
    uint8_t* data = NULL;
    size_t   len  = 0;
    sd_path(path, sizeof path, j);
    j->status = j->reload ? 0 : sd_read(path, &data, &len);
    if (j->status == 200 && !(j->ok = make_tile(&j->buf, j->type, j->shrink, data, len))) {
        fprintf(stderr, "map: %s does not decode, fetching it again\n", path);
        unlink(path);
        j->status = 0;
    }
    free(data);
    if (j->status || !j->online) return;
    data      = NULL;
    j->status = http_request(j->url, NULL, NULL, &data, &len);
    j->ok     = j->status == 200 && make_tile(&j->buf, j->type, j->shrink, data, len);  // a captive portal's page does not decode, and is not stored
    if (j->ok)
        sd_write(path, data, len);
    else if (j->status == 404)
        sd_write(path, NULL, 0);
    else
        fprintf(stderr, "map: failed to load %s (HTTP %d)\n", j->url, j->status);
    free(data);
}

// ---------------------------------------------------------------- visible tiles

// Leaflet's tileLayer bounds option: only tiles that touch the map bounds are requested.
static bool in_bounds(map_t* m, int z, int x, int y) {
    double k = ldexp(1.0, z) / MAP_TILE_SIZE;  // tiles per map unit
    return x >= floor(m->meta.bounds[0] * k) && x < ceil(m->meta.bounds[2] * k) && y >= floor(-m->meta.bounds[3] * k) && y < ceil(-m->meta.bounds[1] * k);
}

// Calls fn for every in-bounds tile position on screen (stamping cached ones as used). Returns how many tiles fn counted.
typedef int (*tile_fn)(map_t* m, int z, int x, int y, int sx, int sy, int s, map_tile_t* t, void* ctx);
static int visible(map_t* m, tile_fn fn, void* ctx) {
    int     s = tile_px(m->zoom), z = tile_zoom(m->zoom), n = 0;
    int64_t tx0 = floor_div(m->ox, s), ty0 = floor_div(m->oy, s);
    m->clock++;
    for (int row = 0; row * s < screen_h(m); row++)
        for (int col = 0; col * s < screen_w(m); col++) {
            int x = (int)(tx0 + col), y = (int)(ty0 + row);
            if (!in_bounds(m, z, x, y)) continue;
            map_tile_t* t = find_tile(m, level_id(m), z, x, y);
            if (t) t->used = m->clock;
            n += fn(m, z, x, y, col * s, row * s, s, t, ctx);
        }
    return n;
}

// ---------------------------------------------------------------- workers

// Runs a job without touching the map: everything it needs is in the job, everything it makes goes into it.
static void run_job(map_job_t* j) {
    switch (j->kind) {
        case JOB_META:
            j->ok = map_api_load(&j->meta);
            break;
        case JOB_LABELS:
            j->ok = map_api_load_locations(j->api_key, &j->labels, &j->nlabels, &j->places, &j->nplaces);
            break;
        case JOB_TILE:
            load_tile(j);
            break;
    }
}

static void worker(void* arg) {
    map_t* m = arg;
    for (;;) {
        xSemaphoreTake(m->queued, portMAX_DELAY);
        xSemaphoreTake(m->lock, portMAX_DELAY);
        map_job_t* j = NULL;
        for (int i = 0; i < MAP_WORKERS && !j; i++)
            if (m->jobs[i].state == JOB_QUEUED) j = &m->jobs[i];
        if (j) j->state = JOB_RUNNING;
        xSemaphoreGive(m->lock);
        if (!j) continue;
        run_job(j);  // the job is ours while RUNNING: no lock needed
        xSemaphoreTake(m->lock, portMAX_DELAY);
        j->state = JOB_DONE;
        xSemaphoreGive(m->lock);
        bsp_input_event_t e = {.type = INPUT_EVENT_TYPE_NONE};
        xQueueSend(m->wake, &e, 0);
    }
}

static void queue_job(map_t* m, map_job_t* j) {
    j->state = JOB_QUEUED;
    xSemaphoreGive(m->queued);
}

static bool job_running(map_t* m, map_job_kind_t kind) {
    for (int i = 0; i < MAP_WORKERS; i++)
        if (m->jobs[i].state != JOB_IDLE && m->jobs[i].kind == kind) return true;
    return false;
}

// ---------------------------------------------------------------- scheduling (UI loop)

typedef struct {
    int     z, x, y;
    int64_t best, now;
    bool    online;
} pick_t;

// Not loaded, failed a while ago, or to be reloaded (which needs the server).
static bool wanted(const map_tile_t* t, const pick_t* p) {
    return !t || (t->state == TILE_FAILED && p->now - t->failed_at > RETRY_US) || (t->state == TILE_STALE && p->online);
}

// Picks the wanted tile closest to the screen centre.
static int pick_fn(map_t* m, int z, int x, int y, int sx, int sy, int s, map_tile_t* t, void* ctx) {
    pick_t* p = ctx;
    if (!wanted(t, p)) return 0;
    int64_t dx = sx + s / 2 - screen_w(m) / 2, dy = sy + s / 2 - screen_h(m) / 2, d = dx * dx + dy * dy;
    if (p->best < 0 || d < p->best) {
        p->z    = z;
        p->x    = x;
        p->y    = y;
        p->best = d;
    }
    return 1;
}

// Marks the wanted tile nearest the centre as loading and fills j with it; false if no tile is wanted.
static bool next_tile(map_t* m, map_job_t* j, bool online) {
    pick_t p = {.best = -1, .now = esp_timer_get_time(), .online = online};
    if (!visible(m, pick_fn, &p)) return false;
    map_tile_t* t      = find_tile(m, level_id(m), p.z, p.x, p.y);
    bool        reload = t && t->state == TILE_STALE;
    if (!t) t = alloc_tile(m);
    *t = (map_tile_t){.state = TILE_LOADING, .level = level_id(m), .z = p.z, .x = p.x, .y = p.y, .shrink = shrink_of(m->zoom), .used = m->clock};
    *j = (map_job_t){.kind = JOB_TILE, .level = t->level, .z = t->z, .x = t->x, .y = t->y, .shrink = t->shrink, .online = online, .reload = reload, .type = pax_buf_get_type(m->fb)};
    // LevelControl.createTileLayer: <tile_server><level>/<z>/<x>/<y>/<theme>.webp. The server also has .png, which pax-codecs decodes (the default); WebP needs libwebp (CONFIG_C3NAV_TILES_WEBP). Tiles need no API key.
    snprintf(j->url, sizeof j->url, "%s%d/%d/%d/%d/%d." TILE_EXT, m->meta.tile_server, t->level, t->z, t->x, t->y, MAP_THEME);
    return true;
}

// Puts a finished job into the map and makes it idle.
static void take_result(map_t* m, map_job_t* j) {
    int64_t now = esp_timer_get_time();
    switch (j->kind) {
        case JOB_META:
            if (j->ok) {
                m->meta  = j->meta;
                m->ready = true;
                go_home(m);
            } else {
                m->meta_retry_at = now + RETRY_US;
            }
            break;
        case JOB_LABELS:
            if (j->ok) {
                m->labels       = j->labels;
                m->nlabels      = j->nlabels;
                m->places       = j->places;
                m->nplaces      = j->nplaces;
                m->labels_ready = true;
            } else {
                m->labels_retry_at = now + RETRY_US;
            }
            break;
        case JOB_TILE: {
            map_tile_t* t = NULL;  // its slot, unless the cache has given it away meanwhile
            for (int i = 0; i < MAP_CACHE && !t; i++) {
                map_tile_t* c = &m->tiles[i];
                if (c->state == TILE_LOADING && c->level == j->level && c->z == j->z && c->x == j->x && c->y == j->y && c->shrink == j->shrink) t = c;
            }
            if (!t) {
                if (j->ok) pax_buf_destroy(&j->buf);
                break;
            }
            if (j->ok) {
                t->buf   = j->buf;
                t->state = TILE_OK;
            } else if (j->status >= 400 && j->status < 500) {
                t->state = TILE_EMPTY;
            } else {
                t->state     = TILE_FAILED;
                t->failed_at = now;
            }
            break;
        }
    }
    j->state = JOB_IDLE;
}

// Hands an idle worker the next job: the map data first (nothing can be drawn without it), then the visible tiles, then the labels. Offline only tiles, from the SD card.
static bool schedule(map_t* m, map_job_t* j, bool online) {
    int64_t now = esp_timer_get_time();
    if (!m->ready) {
        if (!online || job_running(m, JOB_META) || now < m->meta_retry_at) return false;
        *j = (map_job_t){.kind = JOB_META};
        return true;
    }
    if (next_tile(m, j, online)) return true;
    if (online && !m->labels_ready && !job_running(m, JOB_LABELS) && now >= m->labels_retry_at) {
        *j = (map_job_t){.kind = JOB_LABELS};
        snprintf(j->api_key, sizeof j->api_key, "%s", m->meta.api_key);
        return true;
    }
    return false;
}

bool map_update(map_t* m, bool online) {
    bool changed = false;
    xSemaphoreTake(m->lock, portMAX_DELAY);
    for (int i = 0; i < MAP_WORKERS; i++)
        if (m->jobs[i].state == JOB_DONE) {
            take_result(m, &m->jobs[i]);
            changed = true;
        }
    for (int i = 0; i < MAP_WORKERS; i++)
        if (m->jobs[i].state == JOB_IDLE && schedule(m, &m->jobs[i], online)) {
            queue_job(m, &m->jobs[i]);
            changed = true;  // a tile shows as pending now
        }
    xSemaphoreGive(m->lock);
    return changed;
}

// ---------------------------------------------------------------- drawing

static int draw_fn(map_t* m, int z, int x, int y, int sx, int sy, int s, map_tile_t* t, void* ctx) {
    if (t && t->state == TILE_OK) {
        pax_draw_image_op(m->fb, &t->buf, sx, sy);
    } else if (!t || t->state != TILE_EMPTY) {  // also TILE_STALE: reloading
        pax_draw_rect(m->fb, PENDING, sx + 1, sy + 1, s - 2, s - 2);
        return 1;
    }
    return 0;
}

typedef struct {
    float x0, y0, x1, y1;
} box_t;

typedef struct {
    box_t box[MAX_PLACED];
    int   n;
} placed_t;

static float line_w(const char* s, size_t n, int size) {
    return pax_text_size_adv(LABEL_FONT, size, s, n, PAX_ALIGN_BEGIN, PAX_ALIGN_BEGIN, -1).x0 + 2 * LABEL_PAD * size;
}

// Draws the label centred on its point (translate(-50%, -50%)), every line on its own background, unless it would overlap one already placed (L.LayerGroup.collision).
static void place_label(map_t* m, placed_t* pl, const map_label_t* l) {
    int   lines = 1;
    float w     = 0;
    for (const char* s = l->text;; lines++) {
        size_t n = strcspn(s, "\n");
        float  lw = line_w(s, n, l->font_size);
        if (lw > w) w = lw;
        if (!s[n]) break;
        s += n + 1;
    }
    float cx = to_sx(m, l->x), cy = to_sy(m, l->y), h = (float)lines * l->font_size;
    box_t b = {cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2};
    if (pl->n == MAX_PLACED) return;
    for (int i = 0; i < pl->n; i++) {
        const box_t* o = &pl->box[i];
        if (b.x0 - LABEL_GAP < o->x1 && o->x0 < b.x1 + LABEL_GAP && b.y0 - LABEL_GAP < o->y1 && o->y0 < b.y1 + LABEL_GAP) return;
    }
    pl->box[pl->n++] = b;
    float y = b.y0;
    for (const char* s = l->text;; y += l->font_size) {
        size_t n  = strcspn(s, "\n");
        float  lw = line_w(s, n, l->font_size);
        pax_draw_rect(m->fb, LABEL_BG, cx - lw / 2, y, lw, l->font_size);
        pax_draw_text_adv(m->fb, LABEL_FG, LABEL_FONT, l->font_size, cx, y, s, n, PAX_ALIGN_CENTER, PAX_ALIGN_BEGIN, -1);
        if (!s[n]) break;
        s += n + 1;
    }
}

// update_location_labels: labels of the current level whose min_zoom is reached, inside the view padded by 15%. Those still below their max_zoom first, in priority order; the others after them, in reverse order.
static void draw_labels(map_t* m) {
    static placed_t pl;
    pl.n = 0;
    double padx = screen_w(m) * 0.15, pady = screen_h(m) * 0.15;
    for (int pass = 0; pass < 2; pass++)
        for (int k = 0; k < m->nlabels; k++) {
            int                i = pass ? m->nlabels - 1 - k : k;
            const map_label_t* l = &m->labels[i];
            if (l->level != level_id(m) || m->zoom < l->min_zoom) continue;
            double sx = to_sx(m, l->x), sy = to_sy(m, l->y);
            if (sx < -padx || sx > screen_w(m) + padx || sy < -pady || sy > screen_h(m) + pady) continue;
            bool below_max = l->max_zoom > m->zoom;
            if (below_max == (pass == 0)) place_label(m, &pl, l);
        }
}

// _set_user_location: a disc of the precision radius, the dot faded on other levels.
static void draw_me(map_t* m) {
    if (!m->me.valid) return;
    float x = to_sx(m, m->me.x), y = to_sy(m, m->me.y);
    float r = m->me.precision > 0 ? (float)ldexp(m->me.precision, m->zoom) : 11;
    pax_draw_circle(m->fb, 0x1A000000 | ME_COLOR, x, y, r);
    pax_draw_circle(m->fb, (m->me.level == level_id(m) ? 0xFF000000 : 0x4D000000) | ME_COLOR, x, y, 5);
}

// The search result: a pin with its title, faded on other levels.
static void draw_found(map_t* m) {
    if (!m->found.valid) return;
    float    x = to_sx(m, m->found.x), y = to_sy(m, m->found.y);
    bool     here = map_display_level(m, m->found.level) == m->level;
    uint32_t c    = here ? FOUND_COLOR : (FOUND_COLOR & 0x00FFFFFF) | 0x60000000;
    pax_draw_circle(m->fb, here ? 0xFFFFFFFF : 0x60FFFFFF, x, y, 9);
    pax_draw_circle(m->fb, c, x, y, 7);
    size_t n = strlen(m->found.title);
    float  w = pax_text_size_adv(m->font, HUD_SIZE, m->found.title, n, PAX_ALIGN_BEGIN, PAX_ALIGN_BEGIN, -1).x0;
    pax_draw_rect(m->fb, here ? 0xE0FFFFFF : 0x60FFFFFF, x + 12, y - HUD_SIZE / 2.0f - 2, w + 8, HUD_SIZE + 4);
    pax_draw_text_adv(m->fb, here ? 0xFF000000 : 0x80000000, m->font, HUD_SIZE, x + 16, y - HUD_SIZE / 2.0f, m->found.title, n, PAX_ALIGN_BEGIN, PAX_ALIGN_BEGIN, -1);
}

// LevelControl: one button per level, the highest on top, bottom right above the status line.
static void draw_levels(map_t* m) {
    int x = screen_w(m) - LEVEL_BTN - 8, y = screen_h(m) - hud_h() - 8 - m->meta.nlevels * LEVEL_BTN;
    for (int i = m->meta.nlevels - 1; i >= 0; i--, y += LEVEL_BTN) {
        bool cur = i == m->level, here = m->me.valid && m->me.level == m->meta.levels[i].id;
        pax_draw_rect(m->fb, cur ? 0xFF202028 : 0xFFFFFFFF, x, y, LEVEL_BTN, LEVEL_BTN);
        pax_outline_rect(m->fb, 0xFF808080, x, y, LEVEL_BTN - 1, LEVEL_BTN - 1);
        pax_draw_text_adv(m->fb, cur ? 0xFFFFFFFF : 0xFF000000, m->font, HUD_SIZE, x + LEVEL_BTN / 2.0f, y + (LEVEL_BTN - HUD_SIZE) / 2.0f, m->meta.levels[i].label, strlen(m->meta.levels[i].label), PAX_ALIGN_CENTER, PAX_ALIGN_BEGIN, -1);
        if (here) pax_draw_circle(m->fb, 0xFF000000 | ME_COLOR, x + 6, y + 6, 3);
    }
}

void map_draw(map_t* m) {
    pax_background(m->fb, BG);
    char line[160];
    int  w = screen_w(m), h = screen_h(m), shrink = shrink_of(m->zoom), pending = 0;
    if (m->ready) {
        pending = visible(m, draw_fn, NULL);
        draw_labels(m);
        draw_me(m);
        draw_found(m);
        draw_levels(m);
        if (shrink)
            snprintf(line, sizeof line, "level %s   zoom %d (tiles z%d 1/%d)", m->meta.levels[m->level].label, m->zoom, tile_zoom(m->zoom), 1 << shrink);
        else
            snprintf(line, sizeof line, "level %s   zoom %d", m->meta.levels[m->level].label, m->zoom);
        if (pending) snprintf(line + strlen(line), sizeof line - strlen(line), "   loading %d", pending);
        else if (!m->labels_ready) snprintf(line + strlen(line), sizeof line - strlen(line), "   loading labels");
    } else {
        snprintf(line, sizeof line, "loading map data");
    }
    if (m->status) snprintf(line + strlen(line), sizeof line - strlen(line), "   %s", m->status);
    pax_draw_rect(m->fb, HUD_BG, 0, h - hud_h(), w, hud_h());
    pax_draw_text(m->fb, HUD_FG, m->font, HUD_SIZE, 8, h - 2 * HUD_SIZE - 8, line);
    pax_draw_text(m->fb, HUD_FG, m->font, HUD_SIZE, 8, h - HUD_SIZE - 6, "ARROWS move  +/- zoom  PGUP/DN level  S search  L locate  H home  R reload  ESC exit");
}

// ---------------------------------------------------------------- keys, lifecycle

// MAP_KEY_RELOAD: the visible tiles are fetched from the server again (and replace those on the SD card). A tile a worker is loading now keeps what it gets.
static int stale_fn(map_t* m, int z, int x, int y, int sx, int sy, int s, map_tile_t* t, void* ctx) {
    if (t && t->state != TILE_LOADING) {
        if (t->state == TILE_OK) pax_buf_destroy(&t->buf);
        t->state = TILE_STALE;
    }
    return 0;
}

bool map_key(map_t* m, map_key_t k) {
    if (k == MAP_KEY_EXIT) return true;
    if (!m->ready) return false;
    int s = tile_px(m->zoom);
    switch (k) {
        case MAP_KEY_LEFT:
            m->ox -= s;
            break;
        case MAP_KEY_RIGHT:
            m->ox += s;
            break;
        case MAP_KEY_UP:
            m->oy -= s;
            break;
        case MAP_KEY_DOWN:
            m->oy += s;
            break;
        case MAP_KEY_ZOOM_IN:
            set_zoom(m, m->zoom + 1);
            break;
        case MAP_KEY_ZOOM_OUT:
            set_zoom(m, m->zoom - 1);
            break;
        case MAP_KEY_LEVEL_UP:  // _level_up / _level_down: PageUp / PageDown, stopping at the ends
            if (m->level + 1 < m->meta.nlevels) m->level++;
            break;
        case MAP_KEY_LEVEL_DOWN:
            if (m->level > 0) m->level--;
            break;
        case MAP_KEY_HOME:
            m->found.valid = false;
            go_home(m);
            break;
        case MAP_KEY_RELOAD:
            visible(m, stale_fn, NULL);
            break;
        default:
            break;
    }
    return false;
}

bool map_key_char(map_t* m, uint32_t ch) {
    if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
    for (int i = 0; i < m->meta.nlevels; i++) {
        const char* l = m->meta.levels[i].label;
        uint32_t    c = (unsigned char)l[0];
        if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        if (l[0] && !l[1] && c == ch) {
            m->level = i;
            return true;
        }
    }
    return false;
}

// _goto_user_location_click: to the position's level, centred at zoom 3.
void map_set_position(map_t* m, const map_position_t* p, bool go_there) {
    m->me = *p;
    if (!go_there || !p->valid || !m->ready) return;
    select_level(m, p->level);
    m->zoom = MAP_LOCATE_Z;
    center_on(m, p->x, p->y);
}

int map_display_level(const map_t* m, int id) {
    for (int i = 0; i < m->meta.nsublevels; i++)
        if (m->meta.sublevels[i].id == id) {
            id = m->meta.sublevels[i].on_top_of;
            break;
        }
    for (int i = 0; i < m->meta.nlevels; i++)
        if (m->meta.levels[i].id == id) return i;
    return -1;
}

void map_show_place(map_t* m, const map_place_t* p) {
    if (!m->ready) return;
    m->found = (map_position_t){.valid = true, .level = p->level, .x = p->x, .y = p->y, .precision = -1};
    size_t n = strlen(p->title);
    if (n >= sizeof m->found.title) {
        n = sizeof m->found.title - 1;
        while (n > 0 && (p->title[n] & 0xC0) == 0x80) n--;  // cut before a character, not inside it
    }
    memcpy(m->found.title, p->title, n);
    m->found.title[n] = 0;
    int i = map_display_level(m, p->level);
    if (i >= 0) m->level = i;
    if (m->zoom < MAP_LOCATE_Z) m->zoom = MAP_LOCATE_Z;
    center_on(m, p->x, p->y);
}

void map_init(map_t* m, pax_buf_t* fb, const pax_font_t* font, QueueHandle_t wake) {
    memset(m, 0, sizeof *m);
    m->fb     = fb;
    m->font   = font;
    m->wake   = wake;
    m->lock   = xSemaphoreCreateMutex();
    m->queued = xSemaphoreCreateCounting(MAP_WORKERS * 4, 0);
    for (int i = 0; i < MAP_WORKERS; i++) xTaskCreatePinnedToCore(worker, "map worker", 12288, m, 4, NULL, 1);  // core 1, beside net and locate: the UI keeps core 0
}

void map_free(map_t* m) {
    for (int i = 0; i < MAP_CACHE; i++) drop_tile(&m->tiles[i]);
    map_api_free_labels(m->labels, m->nlabels);
    map_api_free_places(m->places, m->nplaces);
}
