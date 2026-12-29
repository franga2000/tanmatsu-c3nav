// The search overlay. See search.h.
//
// A place matches when every word of the query starts a word of its title, subtitle or keywords (add_search), ignoring ASCII case; a number must be the whole number: so "level 1" is not found in "T-A11" or "15L". Best first: the title starts with the query, the title has the first query word, only the subtitle or keywords match; then the shorter title.
#include "search.h"
#include <stdio.h>
#include <string.h>
#include "pax_text.h"

#define PANEL_BG  0xF0202028
#define PANEL_FG  0xFFFFFFFF
#define DIM_FG    0xFFA0A0A8
#define SEL_BG    0xFF3388FF
#define TEXT_SIZE 16
#define MARGIN    16
#define ROW_H     (2 * TEXT_SIZE + 8)

static char fold(char c) {
    return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c;
}

static bool starts_with(const char* s, const char* w, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (!s[i] || fold(s[i]) != fold(w[i])) return false;
    return true;
}

static bool word_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c & 0x80);  // UTF-8 counts as letters
}

static bool digit(char c) {
    return c >= '0' && c <= '9';
}

// Where a word of s starts with w (n bytes), or NULL. A w of digits only must not go on with a digit.
static const char* find(const char* s, const char* w, size_t n) {
    bool number = true;
    for (size_t i = 0; i < n; i++) number = number && digit(w[i]);
    for (const char* p = s; *p; p++)
        if ((p == s || !word_char(p[-1])) && starts_with(p, w, n) && !(number && digit(p[n]))) return p;
    return NULL;
}

static bool in_place(const map_place_t* p, const char* w, size_t n) {
    return find(p->title, w, n) || find(p->subtitle, w, n) || find(p->keywords, w, n);
}

// -1: no match, else lower is better.
static int score(const map_place_t* p, const char* q) {
    const char* first = NULL;
    size_t      nfirst = 0;
    for (const char* w = q;;) {
        while (*w == ' ') w++;
        if (!*w) break;
        size_t n = strcspn(w, " ");
        if (!in_place(p, w, n)) return -1;
        if (!first) {
            first  = w;
            nfirst = n;
        }
        w += n;
    }
    if (!first) return -1;
    if (starts_with(p->title, first, strlen(first))) return 0;  // the whole query, from where its first word starts
    if (find(p->title, first, nfirst)) return 1;
    return 2;
}

static bool better(const map_place_t* a, int sa, const map_place_t* b, int sb) {
    if (sa != sb) return sa < sb;
    return strlen(a->title) < strlen(b->title);
}

static void run(search_t* s, map_t* m) {
    int scores[SEARCH_RESULTS];
    s->nresults = 0;
    s->selected = 0;
    s->searched = m->nplaces;
    for (int i = 0; i < m->nplaces; i++) {
        int sc = score(&m->places[i], s->query);
        if (sc < 0) continue;
        // insert into the sorted top SEARCH_RESULTS
        int at = s->nresults;
        while (at > 0 && better(&m->places[i], sc, &m->places[s->results[at - 1]], scores[at - 1])) at--;
        if (at == SEARCH_RESULTS) continue;
        int last = s->nresults < SEARCH_RESULTS ? s->nresults++ : SEARCH_RESULTS - 1;
        for (int k = last; k > at; k--) {
            s->results[k] = s->results[k - 1];
            scores[k]     = scores[k - 1];
        }
        s->results[at] = i;
        scores[at]     = sc;
    }
}

void search_open(search_t* s) {
    *s = (search_t){.open = true, .searched = -1};
}

bool search_input(search_t* s, map_t* m, const bsp_input_event_t* e) {
    size_t len = strlen(s->query);
    if (e->type == INPUT_EVENT_TYPE_NAVIGATION && e->args_navigation.state) {
        switch (e->args_navigation.key) {
            case BSP_INPUT_NAVIGATION_KEY_ESC:
                s->open = false;
                return true;
            case BSP_INPUT_NAVIGATION_KEY_RETURN:
                if (s->nresults && s->searched == m->nplaces) {
                    map_show_place(m, &m->places[s->results[s->selected]]);
                    s->open = false;
                }
                return true;
            case BSP_INPUT_NAVIGATION_KEY_UP:
                if (s->selected > 0) s->selected--;
                return true;
            case BSP_INPUT_NAVIGATION_KEY_DOWN:
                if (s->selected + 1 < s->nresults) s->selected++;
                return true;
            case BSP_INPUT_NAVIGATION_KEY_BACKSPACE:
                if (!len) return false;
                while (len > 0 && (s->query[len - 1] & 0xC0) == 0x80) len--;  // a whole UTF-8 character
                s->query[len - 1] = 0;
                s->searched       = -1;
                return true;
            default:
                return false;
        }
    }
    if (e->type == INPUT_EVENT_TYPE_KEYBOARD) {
        const char* c = e->args_keyboard.utf8;
        char        ascii[2] = {e->args_keyboard.ascii, 0};
        if (!c[0]) c = ascii;
        size_t n = strlen(c);
        if (!n || (unsigned char)c[0] < 0x20 || c[0] == 0x7F) return false;  // ENTER, BACKSPACE, ESC come as navigation keys
        if (len + n >= sizeof s->query) return false;
        memcpy(s->query + len, c, n + 1);
        s->searched = -1;
        return true;
    }
    return false;
}

static void text(map_t* m, uint32_t color, float x, float y, const char* t) {
    pax_draw_text_adv(m->fb, color, m->font, TEXT_SIZE, x, y, t, strlen(t), PAX_ALIGN_BEGIN, PAX_ALIGN_BEGIN, -1);
}

void search_draw(search_t* s, map_t* m) {
    if (!s->open) return;
    if (s->searched != m->nplaces) run(s, m);
    int  w = pax_buf_get_width(m->fb) - 2 * MARGIN;
    int  rows = s->query[0] ? (s->nresults ? s->nresults : 1) : 1;
    int  h    = TEXT_SIZE + 16 + rows * ROW_H;
    char line[80];
    pax_draw_rect(m->fb, PANEL_BG, MARGIN, MARGIN, w, h);
    snprintf(line, sizeof line, "Search: %s_", s->query);
    text(m, PANEL_FG, MARGIN + 8, MARGIN + 8, line);
    const char* hint = "UP/DN select  ENTER go  ESC close";
    float       hw   = pax_text_size_adv(m->font, TEXT_SIZE, hint, strlen(hint), PAX_ALIGN_BEGIN, PAX_ALIGN_BEGIN, -1).x0;
    text(m, DIM_FG, MARGIN + w - 8 - hw, MARGIN + 8, hint);
    int y = MARGIN + TEXT_SIZE + 16;
    if (!m->labels_ready) {
        text(m, DIM_FG, MARGIN + 8, y + 4, "the locations are still loading");
    } else if (!s->query[0]) {
        text(m, DIM_FG, MARGIN + 8, y + 4, "type a name, e.g. a room, a hall or WC");
    } else if (!s->nresults) {
        text(m, DIM_FG, MARGIN + 8, y + 4, "nothing found");
    }
    for (int i = 0; i < s->nresults; i++, y += ROW_H) {
        const map_place_t* p = &m->places[s->results[i]];
        if (i == s->selected) pax_draw_rect(m->fb, SEL_BG, MARGIN, y, w, ROW_H);
        text(m, PANEL_FG, MARGIN + 8, y + 4, p->title);
        text(m, i == s->selected ? PANEL_FG : DIM_FG, MARGIN + 8, y + 4 + TEXT_SIZE + 2, p->subtitle);
    }
}
