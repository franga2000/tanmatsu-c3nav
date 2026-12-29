// The c3nav API (MAP_API): what the web client gets from the map page and from c3nav_api. See map.h. Run by the workers: everything goes into the caller's structures, never into the map.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "http.h"
#include "map.h"

// GETs MAP_API path and parses the answer; NULL unless it is a 200 with JSON.
static cJSON* api_get(const char* api_key, const char* path) {
    char url[192];
    snprintf(url, sizeof url, "%s%s", MAP_API, path);
    uint8_t* data   = NULL;
    size_t   len    = 0;
    int      status = http_request(url, api_key && api_key[0] ? api_key : NULL, NULL, &data, &len);
    cJSON*   json   = status == 200 ? cJSON_ParseWithLength((const char*)data, len) : NULL;
    if (!json) fprintf(stderr, "api: GET %s: HTTP %d\n", path, status);
    free(data);
    return json;
}

static double num(const cJSON* o, const char* key, double fallback) {
    const cJSON* v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsNumber(v) ? v->valuedouble : fallback;
}

static const char* str(const cJSON* o, const char* key) {
    const cJSON* v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

// [[x0, y0], [x1, y1]]
static bool read_bounds(const cJSON* a, double out[4]) {
    if (cJSON_GetArraySize(a) != 2) return false;
    for (int i = 0; i < 2; i++) {
        const cJSON* p = cJSON_GetArrayItem(a, i);
        if (cJSON_GetArraySize(p) != 2 || !cJSON_IsNumber(cJSON_GetArrayItem(p, 0)) || !cJSON_IsNumber(cJSON_GetArrayItem(p, 1))) return false;
        out[2 * i]     = cJSON_GetArrayItem(p, 0)->valuedouble;
        out[2 * i + 1] = cJSON_GetArrayItem(p, 1)->valuedouble;
    }
    return true;
}

static int by_altitude(const void* a, const void* b) {
    double d = ((const double*)a)[0] - ((const double*)b)[0];
    return (d > 0) - (d < 0);
}

// mapdata/levels/: the levels the web lists are those not on top of another, by base_altitude (levels_by_level_index_for_request). The others are drawn on the one they are on top of.
static bool load_levels(map_meta_t* m) {
    cJSON* json = api_get(m->api_key, "mapdata/levels/");
    if (!cJSON_IsArray(json)) {
        cJSON_Delete(json);
        return false;
    }
    struct {
        double      altitude;
        map_level_t level;
    } found[MAP_LEVELS];
    int          n = 0;
    const cJSON* l;
    cJSON_ArrayForEach(l, json) {
        const char*  label = str(l, "short_label");
        const cJSON* base  = cJSON_GetObjectItemCaseSensitive(l, "on_top_of");
        if (cJSON_IsNumber(base)) {
            if (m->nsublevels < MAP_LEVELS) {
                m->sublevels[m->nsublevels].id        = (int)num(l, "id", 0);
                m->sublevels[m->nsublevels].on_top_of = base->valueint;
                m->nsublevels++;
            }
            continue;
        }
        if (n == MAP_LEVELS || !label) continue;
        found[n].altitude = num(l, "base_altitude", 0);
        found[n].level.id = (int)num(l, "id", 0);
        snprintf(found[n].level.label, sizeof found[n].level.label, "%s", label);
        n++;
    }
    cJSON_Delete(json);
    qsort(found, n, sizeof found[0], by_altitude);
    for (int i = 0; i < n; i++) m->levels[i] = found[i].level;
    m->nlevels = n;
    return n > 0;
}

bool map_api_load(map_meta_t* m) {
    memset(m, 0, sizeof *m);
    // auth/session/ hands out a session key, as c3nav_api.authenticate() does; it needs no key itself.
    cJSON*      json = api_get(NULL, "auth/session/");
    const char* key  = str(json, "key");
    snprintf(m->api_key, sizeof m->api_key, "%s", key ? key : "anonymous");  // anonymous still reads the map
    cJSON_Delete(json);

    json      = api_get(m->api_key, "map/settings/");
    bool ok   = json && read_bounds(cJSON_GetObjectItemCaseSensitive(json, "initial_bounds"), m->initial);
    const char* tiles = str(json, "tile_server");
    m->initial_level  = (int)num(json, "initial_level", -1);
    snprintf(m->tile_server, sizeof m->tile_server, "%s", tiles ? tiles : "");
    cJSON_Delete(json);
    if (!ok || !m->tile_server[0]) return false;
    if (m->tile_server[strlen(m->tile_server) - 1] != '/') snprintf(m->tile_server + strlen(m->tile_server), sizeof m->tile_server - strlen(m->tile_server), "/");

    json = api_get(m->api_key, "map/bounds/");
    ok   = json && read_bounds(cJSON_GetObjectItemCaseSensitive(json, "bounds"), m->bounds);
    cJSON_Delete(json);
    return ok && load_levels(m);
}

// ---------------------------------------------------------------- labels

static size_t utf8_len(const char* s, size_t n) {
    size_t c = 0;
    for (size_t i = 0; i < n; i++) c += ((unsigned char)s[i] & 0xC0) != 0x80;
    return c;
}

typedef struct {
    char*  s;
    size_t len, cap;
} sbuf_t;

static void put(sbuf_t* b, const char* s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t cap = (b->len + n + 1) * 2;
        char*  p   = realloc(b->s, cap);
        if (!p) return;
        b->s   = p;
        b->cap = cap;
    }
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = 0;
}

// _build_location_label: words longer than 12 characters are cut after . , - : ; ! ? / &, then the pieces are joined into lines of less than 12 characters (a piece longer than that gets a line of its own).
static char* wrap_label(const char* text) {
    sbuf_t seg = {0}, out = {0};  // seg: the pieces, each followed by a 0
    for (const char* w = text; *w;) {
        size_t n = strcspn(w, " ");
        if (utf8_len(w, n) > 12) {
            size_t start = 0;
            for (size_t i = 0; i < n; i++)
                if (strchr(".,-:;!?/&", w[i])) {
                    put(&seg, w + start, i + 1 - start);
                    put(&seg, "", 1);
                    start = i + 1;
                }
            put(&seg, w + start, n - start);
        } else {
            put(&seg, w, n);
        }
        put(&seg, " ", 1);
        put(&seg, "", 1);
        w += n;
        if (*w == ' ') w++;
    }
    size_t line = 0;  // characters in the current line
    for (size_t i = 0; i < seg.len;) {
        const char* p = seg.s + i;
        size_t      n = strlen(p), c = utf8_len(p, n);
        if (line == 0 || line + c < 12) {
            line += c;
        } else {
            put(&out, "\n", 1);
            line = c;
        }
        put(&out, p, n);
        i += n + 1;
    }
    free(seg.s);
    if (!out.s) return NULL;
    // trim every line
    char* dst = out.s;
    for (char* l = out.s; l;) {
        char* nl = strchr(l, '\n');
        char* e  = nl ? nl : l + strlen(l);
        while (l < e && *l == ' ') l++;
        while (e > l && e[-1] == ' ') e--;
        if (dst != out.s) *dst++ = '\n';
        memmove(dst, l, e - l);
        dst += e - l;
        l = nl ? nl + 1 : NULL;
    }
    *dst = 0;
    return out.s;
}

// _sort_labels: by min_zoom, then the bigger font first. Grouped by level here.
static int by_priority(const void* pa, const void* pb) {
    const map_label_t *a = pa, *b = pb;
    if (a->level != b->level) return a->level - b->level;
    if (a->min_zoom != b->min_zoom) return a->min_zoom < b->min_zoom ? -1 : 1;
    return b->font_size - a->font_size;
}

// A place: title, subtitle and keywords copied into one allocation in PSRAM (about 1000 of them, ~80 KB).
static bool make_place(map_place_t* p, const cJSON* l, const cJSON* point) {
    const char* title = str(l, "title");
    const char* sub   = str(l, "subtitle");
    const char* kw    = str(l, "add_search");
    if (!title || !title[0]) return false;
    if (!sub) sub = "";
    if (!kw) kw = "";
    size_t nt = strlen(title) + 1, ns = strlen(sub) + 1, nk = strlen(kw) + 1;
    char*  s  = heap_caps_malloc(nt + ns + nk, MALLOC_CAP_SPIRAM);
    if (!s) return false;
    memcpy(s, title, nt);
    memcpy(s + nt, sub, ns);
    memcpy(s + nt + ns, kw, nk);
    p->title    = s;
    p->subtitle = s + nt;
    p->keywords = s + nt + ns;
    p->level    = cJSON_GetArrayItem(point, 0)->valueint;
    p->x        = (float)cJSON_GetArrayItem(point, 1)->valuedouble;
    p->y        = (float)cJSON_GetArrayItem(point, 2)->valuedouble;
    return true;
}

// _searchable_locations_loaded: every location with a point and effective_label_settings is a label, its text label_override or the title. Every location with a point is a place for the search.
bool map_api_load_locations(const char* api_key, map_label_t** out, int* nout, map_place_t** out_places, int* nout_places) {
    cJSON* json = api_get(api_key, "map/locations/?searchable=true");
    if (!cJSON_IsArray(json)) {
        cJSON_Delete(json);
        return false;
    }
    int          count  = cJSON_GetArraySize(json);
    map_label_t* labels = calloc(count, sizeof *labels);
    map_place_t* places = heap_caps_calloc(count, sizeof *places, MALLOC_CAP_SPIRAM);
    int          n = 0, np = 0;
    const cJSON* l;
    cJSON_ArrayForEach(l, json) {
        const cJSON* point = cJSON_GetObjectItemCaseSensitive(l, "point");
        if (!labels || !places || cJSON_GetArraySize(point) != 3) continue;
        if (make_place(&places[np], l, point)) np++;
        const cJSON* set  = cJSON_GetObjectItemCaseSensitive(l, "effective_label_settings");
        const char*  text = str(l, "label_override");
        if (!text || !text[0]) text = str(l, "title");
        if (!cJSON_IsObject(set) || !text) continue;
        map_label_t* t = &labels[n];
        t->level       = cJSON_GetArrayItem(point, 0)->valueint;
        t->x           = (float)cJSON_GetArrayItem(point, 1)->valuedouble;
        t->y           = (float)cJSON_GetArrayItem(point, 2)->valuedouble;
        t->min_zoom    = (float)num(set, "min_zoom", -10);  // `|| -10` / `|| 10` in c3nav.js
        t->max_zoom    = (float)num(set, "max_zoom", 10);
        t->font_size   = (int)num(set, "font_size", 16);
        if (t->min_zoom == 0) t->min_zoom = -10;
        if (t->max_zoom == 0) t->max_zoom = 10;
        t->text = wrap_label(text);
        if (t->text) n++;
    }
    cJSON_Delete(json);
    if (!labels || !places) {
        map_api_free_labels(labels, n);
        map_api_free_places(places, np);
        return false;
    }
    qsort(labels, n, sizeof *labels, by_priority);
    *out        = labels;
    *nout       = n;
    *out_places = places;
    *nout_places = np;
    return true;
}

void map_api_free_labels(map_label_t* labels, int n) {
    for (int i = 0; i < n; i++) free(labels[i].text);
    free(labels);
}

void map_api_free_places(map_place_t* places, int n) {
    for (int i = 0; i < n; i++) free((char*)places[i].title);
    free(places);
}
