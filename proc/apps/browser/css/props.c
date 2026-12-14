// CSS properties (props.h): the registry, value parsing with shorthand
// expansion, computed values and getComputedStyle serialization.

#include "transform.h"
#include "grid.h"
#include "props.h"

const char g_css_prop_names[P_COUNT][24] = {
#define CSS_PROP_NAME(id, name, flags, kind, initial, kws) name,
    CSS_PROPERTIES(CSS_PROP_NAME)
#undef CSS_PROP_NAME
};

const uint8_t g_css_prop_flags[P_COUNT] = {
#define CSS_PROP_FLAGS(id, name, flags, kind, initial, kws) flags,
    CSS_PROPERTIES(CSS_PROP_FLAGS)
#undef CSS_PROP_FLAGS
};

const uint8_t g_css_prop_kind[P_COUNT] = {
#define CSS_PROP_KIND(id, name, flags, kind, initial, kws) kind,
    CSS_PROPERTIES(CSS_PROP_KIND)
#undef CSS_PROP_KIND
};

// Switches, not tables: a table of string pointers would need relocations.
static const char* prop_keywords(int p) {
    switch (p) {
#define CSS_PROP_KWS(id, name, flags, kind, initial, kws) \
    case P_##id:                                          \
        return kws;
        CSS_PROPERTIES(CSS_PROP_KWS)
#undef CSS_PROP_KWS
    }
    return "";
}

static const char* prop_initial(int p) {
    switch (p) {
#define CSS_PROP_INIT(id, name, flags, kind, initial, kws) \
    case P_##id:                                           \
        return initial;
        CSS_PROPERTIES(CSS_PROP_INIT)
#undef CSS_PROP_INIT
    }
    return "";
}

// ---- helpers ----

static uint32_t slen(const char* s) {
    uint32_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static uint32_t trim_end(const css_tokens* ts, uint32_t i, uint32_t end) {
    while (end > i && ts->t[end - 1].type == CT_WS) {
        end--;
    }
    return end;
}

static uint16_t kw_find(const char* s, uint32_t len) {
    for (uint16_t k = 1; k < K_COUNT; k++) {
        if (css_ieq(s, len, g_css_keywords[k])) {
            return k;
        }
    }
    return K_INVALID;
}

// Is the word w one of the space-separated words of list?
static bool in_list(const char* list, const char* w, uint32_t wl) {
    const char* p = list;
    while (*p) {
        while (*p == ' ') {
            p++;
        }
        uint32_t n = 0;
        while (p[n] && p[n] != ' ') {
            n++;
        }
        if (n > 0 && n == wl) {
            bool same = true;
            for (uint32_t k = 0; k < n && same; k++) {
                char c = w[k];
                if (c >= 'A' && c <= 'Z') {
                    c = (char) (c + 32);
                }
                same = c == p[k];
            }
            if (same) {
                return true;
            }
        }
        p += n;
    }
    return false;
}

// The keyword [i, end) is, if it's a single ident from the list.
static uint16_t list_kw(const char* list, const css_tokens* ts, uint32_t i, uint32_t end) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (end != i + 1 || ts->t[i].type != CT_IDENT || !in_list(list, ts->t[i].s, ts->t[i].len)) {
        return K_INVALID;
    }
    return kw_find(ts->t[i].s, ts->t[i].len);
}

static bool single_ident(const css_tokens* ts, uint32_t i, uint32_t end, const char* lower) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    return end == i + 1 && css_is_ident(&ts->t[i], lower);
}

static css_value kw_value(uint16_t k) {
    css_value v = {0};
    v.type = CV_KW;
    v.kw = k;
    return v;
}

// Top-level component values of [i, end): their start indices.
#define MAX_COMPS 32
static uint32_t components(const css_tokens* ts, uint32_t i, uint32_t end, uint32_t* out) {
    uint32_t n = 0;
    i = css_skip_ws(ts, i, end);
    while (i < end) {
        if (n == MAX_COMPS) {
            return MAX_COMPS + 1;
        }
        out[n++] = i;
        uint32_t nx = css_next(ts, i);
        i = css_skip_ws(ts, nx > end ? end : nx, end);
    }
    return n;
}

static uint32_t comp_end(const css_tokens* ts, uint32_t c, uint32_t end) {
    uint32_t e = css_next(ts, c);
    return e > end ? end : e;
}

static unsigned len_flags(int p, bool quirks) {
    uint8_t f = g_css_prop_flags[p];
    unsigned lf = CSS_LP_LENGTH | CSS_LP_UNITLESS_ZERO;
    if (f & PF_PCT) {
        lf |= CSS_LP_PERCENT;
    }
    if (f & PF_NEG) {
        lf |= CSS_LP_NEGATIVE;
    }
    if (quirks && (f & PF_QUIRKY)) {
        lf |= CSS_LP_QUIRKY;
    }
    return lf;
}

// ---- longhand grammars ----

static const char g_generic_families[] =
    "serif sans-serif monospace cursive fantasy system-ui math emoji fangsong ui-serif ui-sans-serif "
    "ui-monospace ui-rounded";

static bool parse_font_family(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    // family [, family]*: a string, or idents joined by single spaces.
    css_value items[64];
    uint32_t n = 0;
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    bool ok = i < end;
    while (ok && i < end) {
        if (n == 64) {
            ok = false;
            break;
        }
        uint32_t j = i;
        while (j < end && ts->t[j].type != CT_COMMA) {
            j++;
        }
        uint32_t e = trim_end(ts, i, j);
        css_value v = {0};
        if (e == i + 1 && ts->t[i].type == CT_STRING) {
            v.type = CV_STR;
            v.u.p = ts->t[i].s;
            v.n = ts->t[i].len;
        } else if (e == i + 1 && ts->t[i].type == CT_IDENT && in_list(g_generic_families, ts->t[i].s, ts->t[i].len)) {
            v = kw_value(kw_find(ts->t[i].s, ts->t[i].len));
        } else {
            // Identifiers joined by single spaces: measure, then copy.
            uint32_t total = 0;
            for (uint32_t k = i; k < e && ok; k++) {
                if (ts->t[k].type == CT_WS) {
                    continue;
                }
                ok = ts->t[k].type == CT_IDENT;
                total += (total > 0 ? 1 : 0) + ts->t[k].len;
            }
            if (!ok || total == 0) {
                ok = false;
                break;
            }
            char* name = (char*) arena_alloc(mem, total + 1);
            if (name == NULL) {
                ok = false;
                break;
            }
            uint32_t w = 0;
            for (uint32_t k = i; k < e; k++) {
                if (ts->t[k].type == CT_IDENT) {
                    if (w > 0) {
                        name[w++] = ' ';
                    }
                    for (uint32_t q = 0; q < ts->t[k].len; q++) {
                        name[w++] = ts->t[k].s[q];
                    }
                }
            }
            v.type = CV_STR;
            v.unit = 1;  // written as identifiers
            v.u.p = name;
            v.n = total;
        }
        items[n++] = v;
        i = j < end ? css_skip_ws(ts, j + 1, end) : end;
        if (j < end && i >= end) {
            ok = false;  // a trailing comma
        }
    }
    if (!ok || n == 0) {
        return false;
    }
    css_value* arr = (css_value*) arena_alloc(mem, sizeof(css_value) * n);
    if (arr == NULL) {
        return false;
    }
    for (uint32_t k = 0; k < n; k++) {
        arr[k] = items[k];
    }
    out->type = CV_LIST;
    out->u.p = arr;
    out->n = n;
    return true;
}

static const char g_font_size_kws[] = "xx-small x-small small medium large x-large xx-large xxx-large larger smaller";

static bool parse_font_weight(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    uint16_t k = list_kw("normal bold bolder lighter", ts, i, end);
    if (k != K_INVALID) {
        *out = kw_value(k);
        return true;
    }
    if (!css_parse_number(mem, ts, i, end, false, out)) {
        return false;
    }
    if (out->num < 1 || out->num > 1000) {
        return false;
    }
    return true;
}

static bool parse_td_line(const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    if (single_ident(ts, i, end, "none")) {
        *out = kw_value(K_NONE);
        return true;
    }
    uint32_t mask = 0;
    uint32_t c[MAX_COMPS + 1];
    uint32_t n = components(ts, i, end, c);
    if (n == 0 || n > 4) {
        return false;
    }
    for (uint32_t k = 0; k < n; k++) {
        const css_token* t = &ts->t[c[k]];
        uint32_t bit = css_is_ident(t, "underline")      ? 1
                       : css_is_ident(t, "overline")     ? 2
                       : css_is_ident(t, "line-through") ? 4
                       : css_is_ident(t, "blink")        ? 8
                                                         : 0;
        if (bit == 0 || (mask & bit)) {
            return false;
        }
        mask |= bit;
    }
    *out = kw_value(K_UNDERLINE);
    out->n = mask;
    return true;
}

static const char g_list_style_types[] =
    "disc circle square decimal decimal-leading-zero lower-roman upper-roman lower-greek lower-alpha lower-latin "
    "upper-alpha upper-latin disclosure-open disclosure-closed none";

static bool parse_list_style_type(const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (end != i + 1) {
        return false;
    }
    const css_token* t = &ts->t[i];
    css_value v = {0};
    if (t->type == CT_IDENT) {
        uint16_t k = in_list(g_list_style_types, t->s, t->len) ? kw_find(t->s, t->len) : K_INVALID;
        if (k != K_INVALID) {
            *out = kw_value(k);
            return true;
        }
        if (css_ieq(t->s, t->len, "default") || css_ieq(t->s, t->len, "inherit") || css_ieq(t->s, t->len, "initial")
            || css_ieq(t->s, t->len, "unset")) {
            return false;
        }
        v.type = CV_STR;
        v.unit = 1;  // a counter style name
    } else if (t->type == CT_STRING) {
        v.type = CV_STR;
    } else {
        return false;
    }
    v.u.p = t->s;
    v.n = t->len;
    *out = v;
    return true;
}

static bool parse_content(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    if (single_ident(ts, i, end, "normal")) {
        *out = kw_value(K_NORMAL);
        return true;
    }
    if (single_ident(ts, i, end, "none")) {
        *out = kw_value(K_NONE);
        return true;
    }
    css_value items[MAX_COMPS];
    uint32_t c[MAX_COMPS + 1];
    // Alt text after "/" is dropped (not shown, not serialized by Chromium).
    uint32_t stop = end;
    for (uint32_t k = i; k < end; k = css_next(ts, k)) {
        if (css_is_delim(&ts->t[k], '/')) {
            stop = k;
            break;
        }
    }
    uint32_t n = components(ts, i, stop, c);
    if (n == 0 || n > MAX_COMPS) {
        return false;
    }
    for (uint32_t k = 0; k < n; k++) {
        const css_token* t = &ts->t[c[k]];
        css_value v = {0};
        if (t->type == CT_STRING) {
            v.type = CV_STR;
            v.u.p = t->s;
            v.n = t->len;
        } else if (t->type == CT_URL) {
            v.type = CV_URL;
            v.u.p = t->s;
            v.n = t->len;
        } else if (t->type == CT_IDENT
                   && in_list("open-quote close-quote no-open-quote no-close-quote", t->s, t->len)) {
            v = kw_value(kw_find(t->s, t->len));
        } else if (t->type == CT_FUNCTION && css_ieq(t->s, t->len, "attr")) {
            uint32_t a = css_skip_ws(ts, c[k] + 1, t->end);
            if (a >= t->end || ts->t[a].type != CT_IDENT || css_skip_ws(ts, a + 1, t->end) != t->end) {
                return false;
            }
            v.type = CV_ATTR;
            v.u.p = ts->t[a].s;
            v.n = ts->t[a].len;
        } else if (t->type == CT_FUNCTION
                   && (css_ieq(t->s, t->len, "counter") || css_ieq(t->s, t->len, "counters"))) {
            bool many = css_ieq(t->s, t->len, "counters");
            css_value* args = (css_value*) arena_alloc(mem, sizeof(css_value) * 3);
            if (args == NULL) {
                return false;
            }
            uint32_t a = css_skip_ws(ts, c[k] + 1, t->end);
            if (a >= t->end || ts->t[a].type != CT_IDENT) {
                return false;
            }
            args[0].type = CV_STR;
            args[0].u.p = ts->t[a].s;
            args[0].n = ts->t[a].len;
            a = css_skip_ws(ts, a + 1, t->end);
            if (many) {
                if (a >= t->end || ts->t[a].type != CT_COMMA) {
                    return false;
                }
                a = css_skip_ws(ts, a + 1, t->end);
                if (a >= t->end || ts->t[a].type != CT_STRING) {
                    return false;
                }
                args[1].type = CV_STR;
                args[1].u.p = ts->t[a].s;
                args[1].n = ts->t[a].len;
                a = css_skip_ws(ts, a + 1, t->end);
            }
            args[2] = kw_value(K_DECIMAL);
            if (a < t->end) {
                if (ts->t[a].type != CT_COMMA) {
                    return false;
                }
                uint32_t e = t->end;
                if (!parse_list_style_type(ts, a + 1, e, &args[2])) {
                    return false;
                }
            }
            v.type = CV_COUNTER;
            v.unit = many ? 1 : 0;
            v.u.p = args;
        } else {
            return false;
        }
        items[k] = v;
    }
    css_value* arr = (css_value*) arena_alloc(mem, sizeof(css_value) * n);
    if (arr == NULL) {
        return false;
    }
    for (uint32_t k = 0; k < n; k++) {
        arr[k] = items[k];
    }
    out->type = CV_LIST;
    out->u.p = arr;
    out->n = n;
    return true;
}

static bool parse_border_spacing(arena* mem, int p, const css_tokens* ts, uint32_t i, uint32_t end, bool quirks,
                                  css_value* out) {
    uint32_t c[MAX_COMPS + 1];
    uint32_t n = components(ts, i, end, c);
    if (n < 1 || n > 2) {
        return false;
    }
    unsigned lf = CSS_LP_LENGTH | CSS_LP_UNITLESS_ZERO | (quirks && (g_css_prop_flags[p] & PF_QUIRKY) ? CSS_LP_QUIRKY : 0);
    css_value h;
    css_value v;
    if (!css_parse_length(mem, ts, c[0], comp_end(ts, c[0], end), lf, &h) || h.type != CV_LEN) {
        return false;
    }
    v = h;
    if (n == 2 && (!css_parse_length(mem, ts, c[1], comp_end(ts, c[1], end), lf, &v) || v.type != CV_LEN)) {
        return false;
    }
    // num/unit: horizontal; pct/kw: vertical (value, unit).
    *out = h;
    out->pct = v.num;
    out->kw = v.unit;
    return true;
}

static bool parse_cursor(const css_tokens* ts, uint32_t i, uint32_t end, int p, css_value* out) {
    // [<url> [x y]? ,]* <keyword>: the images are skipped.
    uint32_t last = i;
    for (uint32_t k = i; k < end; k = css_next(ts, k)) {
        if (ts->t[k].type == CT_COMMA) {
            last = k + 1;
        }
    }
    uint16_t kw = list_kw(prop_keywords(p), ts, last, end);
    if (kw == K_INVALID) {
        return false;
    }
    *out = kw_value(kw);
    return true;
}

// ---- backgrounds ----
//
// Every background longhand is a list of layers (CV_LIST, n >= 1), one
// value per comma-separated layer:
//   image          CV_URL, CV_GRADIENT or none
//   position-x/-y  CV_LEN: a percentage plus an offset (left 10px = 0% + 10px,
//                  right 10px = 100% - 10px); kw = 1 marks a percentage
//   size           cover / contain, or CV_LIST of two: CV_LEN or auto each
//   repeat         CV_KW: kw horizontal, n vertical
//   attachment, origin, clip: CV_KW
// The layer count is the image list's; shorter lists repeat (Backgrounds 3).

#define MAX_LAYERS 32

static bool layer_list(arena* mem, const css_value* items, uint32_t n, css_value* out) {
    css_value* arr = (css_value*) arena_alloc(mem, sizeof(css_value) * (n ? n : 1));
    if (arr == NULL) {
        return false;
    }
    for (uint32_t k = 0; k < n; k++) {
        arr[k] = items[k];
    }
    *out = (css_value){0};
    out->type = CV_LIST;
    out->u.p = arr;
    out->n = n;
    return true;
}

static bool bg_image_layer(arena* mem, const css_tokens* ts, uint32_t c, css_value* out);

static uint16_t comp_kw(const css_tokens* ts, uint32_t c, const char* list) {
    const css_token* t = &ts->t[c];
    if (t->type != CT_IDENT || !in_list(list, t->s, t->len)) {
        return K_INVALID;
    }
    return kw_find(t->s, t->len);
}

static bool bg_lp(arena* mem, const css_tokens* ts, uint32_t c, uint32_t end, unsigned extra, css_value* out) {
    if (!css_parse_length(mem, ts, c, comp_end(ts, c, end), CSS_LP_LENGTH | CSS_LP_PERCENT | CSS_LP_UNITLESS_ZERO | extra,
                          out)
        || (out->type != CV_LEN && out->type != CV_CALC)) {
        return false;
    }
    if (ts->t[c].type == CT_PERCENT) {
        out->kw = 1;  // a percentage, even 0%
    }
    return true;
}

typedef struct {
    uint16_t kw;     // left right top bottom center, or 0 for a bare offset
    bool has_off;
    css_value off;
} bg_pos_item;

static bool x_kw(uint16_t k) {
    return k == K_LEFT || k == K_RIGHT;
}
static bool y_kw(uint16_t k) {
    return k == K_TOP || k == K_BOTTOM;
}

// One axis: an edge keyword (or center) with an optional offset, or a bare offset.
static bool bg_axis(const bg_pos_item* it, css_value* out) {
    *out = (css_value){0};
    out->type = CV_LEN;
    out->unit = U_PX;
    if (it->kw == 0) {
        *out = it->off;
        return true;
    }
    float base = it->kw == K_CENTER ? 50 : (it->kw == K_RIGHT || it->kw == K_BOTTOM) ? 100 : 0;
    if (it->has_off && it->off.type != CV_LEN) {
        return base == 0 && (*out = it->off, true);  // calc() from the near edge only
    }
    if (it->has_off) {
        *out = it->off;
        if (base == 100) {  // from the far edge: 100% - offset
            out->num = -out->num;
            out->pct = -out->pct;
        }
    }
    out->pct += base;
    if (out->pct != 0 || !it->has_off) {
        out->kw = 1;
    }
    return true;
}

// <bg-position> from n components (1-4).
static bool parse_bg_position(arena* mem, const css_tokens* ts, const uint32_t* cs, uint32_t n, uint32_t end,
                              bool quirks, css_value* x, css_value* y) {
    if (n < 1 || n > 4) {
        return false;
    }
    bg_pos_item it[4];
    for (uint32_t k = 0; k < n; k++) {
        it[k] = (bg_pos_item){0};
        it[k].kw = comp_kw(ts, cs[k], "left right top bottom center");
        if (it[k].kw == K_INVALID
            && !bg_lp(mem, ts, cs[k], end, CSS_LP_NEGATIVE | (quirks ? CSS_LP_QUIRKY : 0), &it[k].off)) {
            return false;
        }
    }
    bg_pos_item a, b;
    bg_pos_item center = {K_CENTER, false, {0}};
    if (n == 1) {
        a = it[0];
        b = center;
        if (y_kw(a.kw)) {
            b = a;
            a = center;
        }
    } else if (n == 2) {
        a = it[0];
        b = it[1];
        if (a.kw && b.kw && (y_kw(a.kw) || x_kw(b.kw))) {
            bg_pos_item t = a;
            a = b;
            b = t;
        }
        if (y_kw(a.kw) || x_kw(b.kw)) {
            return false;
        }
    } else {
        // [center | edge offset?] && [center | edge offset?]: two groups.
        bg_pos_item g[2];
        uint32_t k = 0;
        for (int gi = 0; gi < 2; gi++) {
            if (k >= n || it[k].kw == 0) {
                return false;
            }
            g[gi] = it[k++];
            if (k < n && it[k].kw == 0) {
                if (g[gi].kw == K_CENTER) {
                    return false;
                }
                g[gi].has_off = true;
                g[gi].off = it[k++].off;
            }
        }
        if (k != n) {
            return false;
        }
        a = g[0];
        b = g[1];
        if (y_kw(a.kw) || x_kw(b.kw)) {
            bg_pos_item t = a;
            a = b;
            b = t;
        }
        if (y_kw(a.kw) || x_kw(b.kw)) {
            return false;
        }
    }
    return bg_axis(&a, x) && bg_axis(&b, y);
}

static bool parse_bg_size(arena* mem, const css_tokens* ts, const uint32_t* cs, uint32_t n, uint32_t end,
                          css_value* out) {
    if (n == 1) {
        uint16_t k = comp_kw(ts, cs[0], "cover contain");
        if (k != K_INVALID) {
            *out = kw_value(k);
            return true;
        }
    }
    if (n < 1 || n > 2) {
        return false;
    }
    css_value pair[2] = {kw_value(K_AUTO), kw_value(K_AUTO)};
    for (uint32_t k = 0; k < n; k++) {
        if (comp_kw(ts, cs[k], "auto") == K_INVALID && !bg_lp(mem, ts, cs[k], end, 0, &pair[k])) {
            return false;
        }
    }
    return layer_list(mem, pair, 2, out);
}

static bool parse_bg_repeat(const css_tokens* ts, const uint32_t* cs, uint32_t n, css_value* out) {
    static const char g_rep[] = "repeat space round no-repeat";
    uint16_t x, y;
    if (n == 1) {
        x = comp_kw(ts, cs[0], "repeat-x repeat-y repeat space round no-repeat");
        if (x == K_INVALID) {
            return false;
        }
        y = x;
        if (x == K_REPEAT_X) {
            x = K_REPEAT;
            y = K_NO_REPEAT;
        } else if (x == K_REPEAT_Y) {
            x = K_NO_REPEAT;
            y = K_REPEAT;
        }
    } else if (n == 2) {
        x = comp_kw(ts, cs[0], g_rep);
        y = comp_kw(ts, cs[1], g_rep);
        if (x == K_INVALID || y == K_INVALID) {
            return false;
        }
    } else {
        return false;
    }
    *out = kw_value(x);
    out->n = y;
    return true;
}

static const char* bg_keywords(int p) {
    return p == P_BACKGROUND_ATTACHMENT ? "scroll fixed local"
           : p == P_BACKGROUND_ORIGIN   ? "border-box padding-box content-box"
                                        : "border-box padding-box content-box text";
}

// The layer ranges of [i, end), split at top-level commas.
static uint32_t bg_layers(const css_tokens* ts, uint32_t i, uint32_t end, uint32_t* s, uint32_t* e) {
    uint32_t n = 0;
    uint32_t start = i;
    for (uint32_t k = i;; k = css_next(ts, k)) {
        if (k >= end || ts->t[k].type == CT_COMMA) {
            if (n == MAX_LAYERS) {
                return MAX_LAYERS + 1;
            }
            s[n] = start;
            e[n++] = k > end ? end : k;
            if (k >= end) {
                return n;
            }
            start = k + 1;
        }
    }
}

// ---- gradients ----

// The comma-separated groups of a function's arguments [i, end).
static uint32_t arg_groups(const css_tokens* ts, uint32_t i, uint32_t end, uint32_t* s, uint32_t* e, uint32_t max) {
    uint32_t n = 0, start = i;
    for (uint32_t k = i;; k = css_next(ts, k)) {
        if (k >= end || ts->t[k].type == CT_COMMA) {
            if (n == max) {
                return max + 1;
            }
            s[n] = start;
            e[n++] = k > end ? end : k;
            if (k >= end) {
                return n;
            }
            start = k + 1;
        }
    }
}

static bool angle_of(const css_token* t, float* deg) {
    if (t->type == CT_NUMBER && t->num == 0) {
        *deg = 0;
        return true;
    }
    if (t->type != CT_DIMENSION) {
        return false;
    }
    float f = t->num;
    if (css_ieq(t->u, t->ulen, "deg")) {
        *deg = f;
    } else if (css_ieq(t->u, t->ulen, "rad")) {
        *deg = f * 57.29577951308232f;
    } else if (css_ieq(t->u, t->ulen, "grad")) {
        *deg = f * 0.9f;
    } else if (css_ieq(t->u, t->ulen, "turn")) {
        *deg = f * 360;
    } else {
        return false;
    }
    return true;
}

// in <color-space> [<hue-interpolation> hue]? at cs[*k]: accepted, the
// interpolation stays premultiplied sRGB.
static bool skip_interpolation(const css_tokens* ts, const uint32_t* cs, uint32_t n, uint32_t* k) {
    if (*k >= n || !css_is_ident(&ts->t[cs[*k]], "in") || *k + 1 >= n || ts->t[cs[*k + 1]].type != CT_IDENT) {
        return false;
    }
    *k += 2;
    if (*k + 1 < n && ts->t[cs[*k + 1]].type == CT_IDENT && css_is_ident(&ts->t[cs[*k + 1]], "hue")
        && comp_kw(ts, cs[*k], "shorter longer increasing decreasing") != K_INVALID) {
        *k += 2;
    }
    return true;
}

// A color stop or hint [s, e): <color> <position>{0,2} (conic: angles or
// percentages), or a lone position (a hint). Appends 1-2 stops.
static bool gradient_stop(arena* mem, const css_tokens* ts, uint32_t s, uint32_t e, bool conic, hbuf* out) {
    uint32_t cs[MAX_COMPS + 1];
    uint32_t n = components(ts, s, e, cs);
    if (n == 0 || n > 3) {
        return false;
    }
    css_value color = {0}, pos[2] = {{0}, {0}};
    uint32_t npos = 0;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t ce = comp_end(ts, cs[k], e);
        css_value v;
        float deg;
        if (conic && angle_of(&ts->t[cs[k]], &deg)) {
            v = (css_value){0};
            v.type = CV_LEN;
            v.pct = deg / 360.0f * 100.0f;
            v.kw = 1;
        } else if (conic ? (ts->t[cs[k]].type == CT_PERCENT
                            && css_parse_length(mem, ts, cs[k], ce, CSS_LP_PERCENT | CSS_LP_NEGATIVE, &v))
                         : css_parse_length(mem, ts, cs[k], ce,
                                            CSS_LP_LENGTH | CSS_LP_PERCENT | CSS_LP_NEGATIVE | CSS_LP_UNITLESS_ZERO, &v)) {
            // a position
        } else if (k == 0 && css_parse_color(mem, ts, cs[k], ce, &color)) {
            continue;
        } else {
            return false;
        }
        if (npos == 2) {
            return false;
        }
        pos[npos++] = v;
    }
    if (color.type == CV_NONE && npos != 1) {
        return false;
    }
    for (uint32_t k = 0; k < (npos ? npos : 1); k++) {
        css_gstop st = {color, k < npos ? pos[k] : (css_value){0}};
        if (!hbuf_push(out, &st, sizeof(st))) {
            return false;
        }
    }
    return true;
}

static bool parse_gradient(arena* mem, const css_tokens* ts, uint32_t c, css_value* out) {
    const css_token* t = &ts->t[c];
    const char* name = t->s;
    uint32_t len = t->len;
    css_gradient g = {0};
    if (len > 10 && css_ieq(name, 10, "repeating-")) {
        g.repeating = 1;
        name += 10;
        len -= 10;
    }
    if (css_ieq(name, len, "linear-gradient")) {
        g.kind = CG_LINEAR;
        g.angle = 180;  // to bottom
    } else if (css_ieq(name, len, "radial-gradient")) {
        g.kind = CG_RADIAL;
    } else if (css_ieq(name, len, "conic-gradient")) {
        g.kind = CG_CONIC;
    } else {
        return false;
    }
    g.px.type = g.py.type = CV_LEN;
    g.px.pct = g.py.pct = 50;
    g.px.kw = g.py.kw = 1;
    // The groups: many stops are allowed, but not unbounded.
    enum { MAX_GROUPS = 1024 };
    uint32_t* gs = (uint32_t*) arena_alloc(mem, sizeof(uint32_t) * 2 * (MAX_GROUPS + 1));
    if (gs == NULL) {
        return false;
    }
    uint32_t* ge = gs + MAX_GROUPS + 1;
    uint32_t ng = arg_groups(ts, c + 1, t->end, gs, ge, MAX_GROUPS);
    if (ng > MAX_GROUPS || ng < 2) {
        return false;
    }
    // The prelude, when the first group isn't a stop.
    uint32_t first = 0;
    uint32_t cs[MAX_COMPS + 1];
    uint32_t n = components(ts, gs[0], ge[0], cs);
    if (n == 0 || n > MAX_COMPS) {
        return false;
    }
    uint32_t k = 0;
    bool prelude = false;
    skip_interpolation(ts, cs, n, &k);
    if (g.kind == CG_LINEAR) {
        float deg;
        if (k < n && angle_of(&ts->t[cs[k]], &deg)) {
            g.angle = deg;
            k++;
        } else if (k < n && css_is_ident(&ts->t[cs[k]], "to")) {
            k++;
            uint8_t to = 0;
            while (k < n && ts->t[cs[k]].type == CT_IDENT) {
                uint16_t kw = comp_kw(ts, cs[k], "left right top bottom");
                uint8_t bit = kw == K_LEFT ? 1 : kw == K_RIGHT ? 2 : kw == K_TOP ? 4 : kw == K_BOTTOM ? 8 : 0;
                if (bit == 0 || (to & bit) || ((bit & 3) && (to & 3)) || ((bit & 12) && (to & 12))) {
                    break;
                }
                to |= bit;
                k++;
            }
            if (to == 0) {
                return false;
            }
            g.to = to;
        }
    } else {
        bool shape = false, size = false;
        while (k < n) {
            const css_token* x = &ts->t[cs[k]];
            float deg;
            int szk = css_is_ident(x, "farthest-corner") ? CG_FARTHEST_CORNER
                      : css_is_ident(x, "farthest-side") ? CG_FARTHEST_SIDE
                      : css_is_ident(x, "closest-corner") ? CG_CLOSEST_CORNER
                      : css_is_ident(x, "closest-side")   ? CG_CLOSEST_SIDE
                                                          : -1;
            if (g.kind == CG_RADIAL && !shape && (css_is_ident(x, "circle") || css_is_ident(x, "ellipse"))) {
                g.circle = css_is_ident(x, "circle");
                shape = true;
                k++;
            } else if (g.kind == CG_RADIAL && !size && szk >= 0) {
                g.size = (uint8_t) szk;
                size = true;
                k++;
            } else if (g.kind == CG_RADIAL && !size
                       && css_parse_length(mem, ts, cs[k], comp_end(ts, cs[k], ge[0]),
                                           CSS_LP_LENGTH | CSS_LP_PERCENT | CSS_LP_UNITLESS_ZERO, &g.rx)) {
                g.size = CG_EXPLICIT;
                size = true;
                k++;
                if (k < n && css_parse_length(mem, ts, cs[k], comp_end(ts, cs[k], ge[0]),
                                              CSS_LP_LENGTH | CSS_LP_PERCENT | CSS_LP_UNITLESS_ZERO, &g.ry)) {
                    k++;
                } else {
                    g.ry = (css_value){0};
                }
            } else if (g.kind == CG_CONIC && css_is_ident(x, "from") && k + 1 < n
                       && angle_of(&ts->t[cs[k + 1]], &deg)) {
                g.angle = deg;
                k += 2;
            } else if (css_is_ident(x, "at")) {
                uint32_t run = n - k - 1 < 4 ? n - k - 1 : 4;
                while (run > 0 && !parse_bg_position(mem, ts, cs + k + 1, run, ge[0], false, &g.px, &g.py)) {
                    run--;
                }
                if (run == 0) {
                    return false;
                }
                k += 1 + run;
            } else if (!skip_interpolation(ts, cs, n, &k)) {
                break;
            }
        }
        if (g.size == CG_EXPLICIT) {
            bool two = g.ry.type != CV_NONE;
            bool pct = (g.rx.type == CV_LEN && g.rx.pct != 0) || g.rx.type == CV_CALC;
            if ((shape && g.circle && (two || pct)) || (shape && !g.circle && !two) || (!two && pct)) {
                return false;
            }
            g.circle = !two;
            if (g.rx.type == CV_LEN && (g.rx.num < 0 || g.rx.pct < 0)) {
                return false;
            }
            if (two && g.ry.type == CV_LEN && (g.ry.num < 0 || g.ry.pct < 0)) {
                return false;
            }
        }
    }
    if (k > 0) {
        if (k != n) {
            return false;
        }
        prelude = true;
        first = 1;
    }
    (void) prelude;
    // The stops: color stops, a hint only between two of them.
    hbuf stops = {0};
    bool ok = true;
    for (uint32_t i = first; i < ng && ok; i++) {
        uint32_t before = stops.len / sizeof(css_gstop);
        ok = gradient_stop(mem, ts, gs[i], ge[i], g.kind == CG_CONIC, &stops);
        const css_gstop* all = (const css_gstop*) stops.p;
        if (ok && all[before].color.type == CV_NONE
            && (i == first || i == ng - 1 || all[before - 1].color.type == CV_NONE)) {
            ok = false;
        }
    }
    uint32_t ns = stops.len / sizeof(css_gstop);
    uint32_t colors = 0;
    for (uint32_t i = 0; ok && i < ns; i++) {
        colors += ((const css_gstop*) stops.p)[i].color.type != CV_NONE;
    }
    css_gradient* gp = ok && colors >= 2 ? (css_gradient*) arena_alloc(mem, sizeof(css_gradient)) : NULL;
    css_gstop* sp = gp ? (css_gstop*) arena_alloc(mem, stops.len) : NULL;
    if (sp != NULL) {
        __builtin_memcpy(sp, stops.p, stops.len);
        g.stops = sp;
        g.nstops = ns;
        *gp = g;
        *out = (css_value){0};
        out->type = CV_GRADIENT;
        out->u.p = gp;
    }
    hbuf_free(&stops);
    return sp != NULL;
}

static bool bg_image_layer(arena* mem, const css_tokens* ts, uint32_t c, css_value* out) {
    const css_token* t = &ts->t[c];
    *out = (css_value){0};
    if (css_is_ident(t, "none")) {
        *out = kw_value(K_NONE);
        return true;
    }
    if (t->type == CT_URL) {
        out->type = CV_URL;
        out->u.p = t->s;
        out->n = t->len;
        return true;
    }
    if (t->type != CT_FUNCTION) {
        return false;
    }
    if (css_ieq(t->s, t->len, "url")) {
        uint32_t a = css_skip_ws(ts, c + 1, t->end);
        if (a >= t->end || ts->t[a].type != CT_STRING || css_skip_ws(ts, a + 1, t->end) != t->end) {
            return false;
        }
        out->type = CV_URL;
        out->u.p = ts->t[a].s;
        out->n = ts->t[a].len;
        return true;
    }
    static const char g_gradients[] = "linear-gradient radial-gradient conic-gradient repeating-linear-gradient "
                                      "repeating-radial-gradient repeating-conic-gradient";
    if (in_list(g_gradients, t->s, t->len)) {
        return parse_gradient(mem, ts, c, out);
    }
    return false;
}

static bool parse_bg(arena* mem, int p, const css_tokens* ts, uint32_t i, uint32_t end, bool quirks, css_value* out) {
    uint32_t ls[MAX_LAYERS + 1], le[MAX_LAYERS + 1];
    uint32_t nl = bg_layers(ts, i, end, ls, le);
    if (nl > MAX_LAYERS) {
        return false;
    }
    css_value items[MAX_LAYERS];
    for (uint32_t l = 0; l < nl; l++) {
        uint32_t cs[MAX_COMPS + 1];
        uint32_t n = components(ts, ls[l], le[l], cs);
        if (n == 0 || n > 4) {
            return false;
        }
        css_value y;
        bool ok;
        switch (p) {
        case P_BACKGROUND_IMAGE:
            ok = n == 1 && bg_image_layer(mem, ts, cs[0], &items[l]);
            break;
        case P_BACKGROUND_POSITION_X:
        case P_BACKGROUND_POSITION_Y: {
            // One axis: [center | [left | right | top | bottom] <lp>? | <lp>].
            if (n > 2) {
                return false;
            }
            bg_pos_item it = {0};
            it.kw = comp_kw(ts, cs[0], p == P_BACKGROUND_POSITION_X ? "left right center" : "top bottom center");
            uint32_t off = it.kw == K_INVALID ? 0 : 1;
            if (n > off) {
                if (it.kw == K_CENTER || n - off != 1
                    || !bg_lp(mem, ts, cs[off], le[l], CSS_LP_NEGATIVE | (quirks ? CSS_LP_QUIRKY : 0), &it.off)) {
                    return false;
                }
                it.has_off = true;
            }
            ok = (it.kw != K_INVALID || it.has_off) && bg_axis(&it, &items[l]);
            break;
        }
        case P_BACKGROUND_SIZE:
            ok = parse_bg_size(mem, ts, cs, n, le[l], &items[l]);
            break;
        case P_BACKGROUND_REPEAT:
            ok = parse_bg_repeat(ts, cs, n, &items[l]);
            break;
        default: {
            uint16_t k = n == 1 ? comp_kw(ts, cs[0], bg_keywords(p)) : K_INVALID;
            ok = k != K_INVALID;
            items[l] = kw_value(k);
            break;
        }
        }
        (void) y;
        if (!ok) {
            return false;
        }
    }
    return layer_list(mem, items, nl, out);
}

// Box Alignment 3's values: one keyword from the property's list, or
// [first | last] baseline, [safe | unsafe] <position> (self or content
// positions: not normal/stretch/auto/baseline/space-*), and for
// justify-items legacy [left | right | center] in either order.
static bool parse_align(int p, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    const css_token* w[3];
    uint32_t n = 0;
    for (uint32_t k = css_skip_ws(ts, i, end); k < end; k = css_skip_ws(ts, k + 1, end)) {
        if (n == 2 || ts->t[k].type != CT_IDENT) {
            return false;
        }
        w[n++] = &ts->t[k];
    }
    const char* list = prop_keywords(p);
    if (n == 1) {
        if (!in_list(list, w[0]->s, w[0]->len)) {
            return false;
        }
        *out = kw_value(kw_find(w[0]->s, w[0]->len));
        return true;
    }
    if (n != 2) {
        return false;
    }
    uint16_t a = kw_find(w[0]->s, w[0]->len), b = kw_find(w[1]->s, w[1]->len);
    if (!in_list(list, w[1]->s, w[1]->len) && !(a == K_LEGACY || b == K_LEGACY)) {
        return false;
    }
    if ((a == K_FIRST || a == K_LAST) && b == K_BASELINE) {
        if (a == K_LAST && p == P_ALIGN_CONTENT) {
            return false; // Chrome takes no last baseline for content
        }
        *out = kw_value(K_BASELINE);
        out->n = a == K_LAST ? CSS_ALIGN_LAST : 0;
        return true;
    }
    if (a == K_SAFE || a == K_UNSAFE) {
        if (b == K_NORMAL || b == K_STRETCH || b == K_AUTO || b == K_BASELINE || b == K_LEGACY
            || b == K_SPACE_BETWEEN || b == K_SPACE_AROUND || b == K_SPACE_EVENLY) {
            return false;
        }
        *out = kw_value(b);
        out->n = a == K_SAFE ? CSS_ALIGN_SAFE : CSS_ALIGN_UNSAFE;
        return true;
    }
    if (p == P_JUSTIFY_ITEMS && (a == K_LEGACY) != (b == K_LEGACY)) {
        uint16_t pos = a == K_LEGACY ? b : a;
        if (pos != K_LEFT && pos != K_RIGHT && pos != K_CENTER) {
            return false;
        }
        *out = kw_value(pos);
        out->n = CSS_ALIGN_LEGACY;
        return true;
    }
    return false;
}

static bool parse_longhand(arena* mem, int p, const css_tokens* ts, uint32_t i, uint32_t end, bool quirks,
                           css_value* out) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    *out = (css_value){0};  // every byte defined: computed styles are hashed bytewise
    if (i >= end) {
        return false;
    }
    uint16_t k;
    switch (g_css_prop_kind[p]) {
    case PK_KW:
        k = list_kw(prop_keywords(p), ts, i, end);
        if (k == K_INVALID) {
            return false;
        }
        *out = kw_value(k);
        return true;
    case PK_LEN:
        k = list_kw(prop_keywords(p), ts, i, end);
        if (k != K_INVALID) {
            *out = kw_value(k);
            return true;
        }
        return css_parse_length(mem, ts, i, end, len_flags(p, quirks), out);
    case PK_COLOR:
        return css_parse_color(mem, ts, i, end, out);
    case PK_NUM:
        return css_parse_number(mem, ts, i, end, false, out);
    case PK_INT:
        k = list_kw(prop_keywords(p), ts, i, end);
        if (k != K_INVALID) {
            *out = kw_value(k);
            return true;
        }
        return css_parse_integer(mem, ts, i, end, out);
    case PK_BWIDTH:
        k = list_kw("thin medium thick", ts, i, end);
        if (k != K_INVALID) {
            *out = kw_value(k);
            return true;
        }
        return css_parse_length(mem, ts, i, end, len_flags(p, quirks) & ~(unsigned) CSS_LP_PERCENT, out);
    case PK_FSIZE:
        k = list_kw(g_font_size_kws, ts, i, end);
        if (k != K_INVALID) {
            *out = kw_value(k);
            return true;
        }
        return css_parse_length(mem, ts, i, end, len_flags(p, quirks) | CSS_LP_PERCENT, out);
    case PK_FWEIGHT:
        return parse_font_weight(mem, ts, i, end, out);
    case PK_FFAMILY:
        return parse_font_family(mem, ts, i, end, out);
    case PK_LHEIGHT:
        if (single_ident(ts, i, end, "normal")) {
            *out = kw_value(K_NORMAL);
            return true;
        }
        if (css_parse_number(mem, ts, i, end, false, out)) {
            return true;
        }
        return css_parse_length(mem, ts, i, end, CSS_LP_LENGTH | CSS_LP_PERCENT, out);
    case PK_TDLINE:
        return parse_td_line(ts, i, end, out);
    case PK_CONTENT:
        return parse_content(mem, ts, i, end, out);
    case PK_BSPACING:
        return parse_border_spacing(mem, p, ts, i, end, quirks, out);
    case PK_LSTYPE:
        return parse_list_style_type(ts, i, end, out);
    case PK_CURSOR:
        return parse_cursor(ts, i, end, p, out);
    case PK_BG:
        return parse_bg(mem, p, ts, i, end, quirks, out);
    case PK_TRANSFORM:
        return css_parse_transform(mem, ts, i, end, out);
    case PK_TORIGIN:
        return css_parse_transform_origin(mem, ts, i, end, out);
    case PK_FILTER:
        return css_parse_filter(mem, ts, i, end, out);
    case PK_GTRACKS:
        return css_parse_grid_tracks(mem, ts, i, end, out);
    case PK_GAUTO:
        return css_parse_grid_auto_tracks(mem, ts, i, end, out);
    case PK_GAREAS:
        return css_parse_grid_areas(mem, ts, i, end, out);
    case PK_GFLOW:
        return css_parse_grid_flow(ts, i, end, out);
    case PK_LDIR: {
        // normal | [row | column] [fill-reverse || track-reverse]
        uint16_t kw[3];
        uint32_t n = 0;
        for (uint32_t k = css_skip_ws(ts, i, end); k < end; k = css_skip_ws(ts, k + 1, end)) {
            if (n == 3 || ts->t[k].type != CT_IDENT) {
                return false;
            }
            kw[n++] = kw_find(ts->t[k].s, ts->t[k].len);
        }
        if (n == 0 || (n > 1 && kw[0] != K_ROW && kw[0] != K_COLUMN)) {
            return false;
        }
        if (kw[0] != K_NORMAL && kw[0] != K_ROW && kw[0] != K_COLUMN) {
            return false;
        }
        uint32_t flags = 0;
        for (uint32_t k = 1; k < n; k++) {
            uint32_t f = kw[k] == K_FILL_REVERSE ? CSS_LANES_FILL_REVERSE
                         : kw[k] == K_TRACK_REVERSE ? CSS_LANES_TRACK_REVERSE : 0;
            if (f == 0 || (flags & f)) {
                return false;
            }
            flags |= f;
        }
        *out = kw_value(kw[0]);
        out->n = flags;
        return true;
    }
    case PK_GLINE:
        return css_parse_grid_line(ts, i, end, out);
    case PK_ALIGN:
        return parse_align(p, ts, i, end, out);
    case PK_OPACITY: {
        const css_token* t = &ts->t[i];
        if (end == i + 1 && t->type == CT_PERCENT) {
            out->type = CV_NUM;
            out->num = (float) (t->num / 100);
            return true;
        }
        return css_parse_number(mem, ts, i, end, true, out);
    }
    }
    return false;
}

// ---- names: longhands, logical longhands, shorthands ----

int css_prop_lookup(const char* name, uint32_t len) {
    for (int p = 0; p < P_COUNT; p++) {
        if (css_ieq(name, len, g_css_prop_names[p])) {
            return p;
        }
    }
    return -1;
}

enum {
    SH_MARGIN = 1,
    SH_PADDING,
    SH_INSET,
    SH_BORDER_WIDTH,
    SH_BORDER_STYLE,
    SH_BORDER_COLOR,
    SH_BORDER,
    SH_BORDER_TOP,
    SH_BORDER_RIGHT,
    SH_BORDER_BOTTOM,
    SH_BORDER_LEFT,
    SH_OUTLINE,
    SH_FONT,
    SH_BACKGROUND,
    SH_LIST_STYLE,
    SH_FLEX,
    SH_FLEX_FLOW,
    SH_OVERFLOW,
    SH_TEXT_DECORATION,
    SH_GAP,
    SH_PLACE_CONTENT,
    SH_PLACE_ITEMS,
    SH_PLACE_SELF,
    SH_BG_POSITION,
    SH_GRID_ROW,
    SH_GRID_COLUMN,
    SH_GRID_AREA,
    SH_GRID_TEMPLATE,
    SH_GRID,
    // Logical shorthands: the two physical longhands of a "block"/"inline" pair.
    SH_PAIR,          // generic two-value pair (margin-block, padding-inline, inset-block, border-block-width...)
    SH_BORDER_PAIR,   // border-block / border-inline (width style color, both sides)
    SH_BORDER_SIDE1,  // border-block-start etc.: width style color of one side
    SH_COUNT
};

// What a property name means.
typedef struct {
    int16_t p;        // a longhand (>= 0) or -1
    uint8_t sh;       // a shorthand, SH_NONE if none
    uint8_t flip;     // DF_FLIP for logical names on the inline axis
    uint8_t n;        // longhands
    uint16_t l[12];   // longhands
} prop_name;

static void add_l(prop_name* r, int p) {
    r->l[r->n++] = (uint16_t) p;
}

static void box4(prop_name* r, int top) {
    for (int k = 0; k < 4; k++) {
        add_l(r, top + k);
    }
}

// side: 0 top 1 right 2 bottom 3 left. part: 0 width 1 style 2 color.
static int border_prop(int side, int part) {
    static const uint8_t base[3] = {P_BORDER_TOP_WIDTH, P_BORDER_TOP_STYLE, P_BORDER_TOP_COLOR};
    return base[part] + side;
}

// Physical side of a logical one (ltr, horizontal-tb). DF_FLIP marks the
// inline axis, swapped for rtl.
static bool logical_side(const char* s, uint32_t len, int* side, bool* inl) {
    if (css_ieq(s, len, "block-start")) {
        *side = 0;
        *inl = false;
    } else if (css_ieq(s, len, "block-end")) {
        *side = 2;
        *inl = false;
    } else if (css_ieq(s, len, "inline-start")) {
        *side = 3;
        *inl = true;
    } else if (css_ieq(s, len, "inline-end")) {
        *side = 1;
        *inl = true;
    } else {
        return false;
    }
    return true;
}

static bool starts(const char* s, uint32_t len, const char* prefix, uint32_t* rest) {
    uint32_t n = slen(prefix);
    if (len < n || !css_ieq(s, n, prefix)) {
        return false;
    }
    *rest = n;
    return true;
}

static bool resolve_name(const char* s, uint32_t len, prop_name* r) {
    *r = (prop_name){0};
    r->p = -1;
    int p = css_prop_lookup(s, len);
    if (p >= 0) {
        r->p = (int16_t) p;
        return true;
    }
    static const char g_simple[] =
        "margin\0padding\0inset\0border-width\0border-style\0border-color\0border\0border-top\0border-right\0"
        "border-bottom\0border-left\0outline\0font\0background\0list-style\0flex\0flex-flow\0overflow\0"
        "text-decoration\0gap\0place-content\0place-items\0place-self\0background-position\0grid-row\0"
        "grid-column\0grid-area\0grid-template\0grid\0";
    uint32_t off = 0;
    for (int sh = SH_MARGIN; sh <= SH_GRID; sh++) {
        uint32_t n = slen(g_simple + off);
        if (css_ieq(s, len, g_simple + off)) {
            r->sh = (uint8_t) sh;
            break;
        }
        off += n + 1;
    }
    switch (r->sh) {
    case SH_MARGIN:
        box4(r, P_MARGIN_TOP);
        return true;
    case SH_PADDING:
        box4(r, P_PADDING_TOP);
        return true;
    case SH_INSET:
        box4(r, P_TOP);
        return true;
    case SH_BORDER_WIDTH:
        box4(r, P_BORDER_TOP_WIDTH);
        return true;
    case SH_BORDER_STYLE:
        box4(r, P_BORDER_TOP_STYLE);
        return true;
    case SH_BORDER_COLOR:
        box4(r, P_BORDER_TOP_COLOR);
        return true;
    case SH_BORDER:
        for (int part = 0; part < 3; part++) {
            for (int side = 0; side < 4; side++) {
                add_l(r, border_prop(side, part));
            }
        }
        return true;
    case SH_BORDER_TOP:
    case SH_BORDER_RIGHT:
    case SH_BORDER_BOTTOM:
    case SH_BORDER_LEFT:
        for (int part = 0; part < 3; part++) {
            add_l(r, border_prop(r->sh - SH_BORDER_TOP, part));
        }
        return true;
    case SH_OUTLINE:
        add_l(r, P_OUTLINE_WIDTH);
        add_l(r, P_OUTLINE_STYLE);
        add_l(r, P_OUTLINE_COLOR);
        return true;
    case SH_FONT:
        add_l(r, P_FONT_STYLE);
        add_l(r, P_FONT_WEIGHT);
        add_l(r, P_FONT_SIZE);
        add_l(r, P_LINE_HEIGHT);
        add_l(r, P_FONT_FAMILY);
        return true;
    case SH_BACKGROUND:
        // The order parse_shorthand fills them in.
        add_l(r, P_BACKGROUND_COLOR);
        add_l(r, P_BACKGROUND_IMAGE);
        add_l(r, P_BACKGROUND_POSITION_X);
        add_l(r, P_BACKGROUND_POSITION_Y);
        add_l(r, P_BACKGROUND_SIZE);
        add_l(r, P_BACKGROUND_REPEAT);
        add_l(r, P_BACKGROUND_ATTACHMENT);
        add_l(r, P_BACKGROUND_ORIGIN);
        add_l(r, P_BACKGROUND_CLIP);
        return true;
    case SH_BG_POSITION:
        add_l(r, P_BACKGROUND_POSITION_X);
        add_l(r, P_BACKGROUND_POSITION_Y);
        return true;
    case SH_LIST_STYLE:
        add_l(r, P_LIST_STYLE_TYPE);
        add_l(r, P_LIST_STYLE_POSITION);
        return true;
    case SH_FLEX:
        add_l(r, P_FLEX_GROW);
        add_l(r, P_FLEX_SHRINK);
        add_l(r, P_FLEX_BASIS);
        return true;
    case SH_FLEX_FLOW:
        add_l(r, P_FLEX_DIRECTION);
        add_l(r, P_FLEX_WRAP);
        return true;
    case SH_OVERFLOW:
        add_l(r, P_OVERFLOW_X);
        add_l(r, P_OVERFLOW_Y);
        return true;
    case SH_TEXT_DECORATION:
        add_l(r, P_TEXT_DECORATION_LINE);
        add_l(r, P_TEXT_DECORATION_STYLE);
        add_l(r, P_TEXT_DECORATION_COLOR);
        return true;
    case SH_GAP:
        add_l(r, P_ROW_GAP);
        add_l(r, P_COLUMN_GAP);
        return true;
    case SH_PLACE_CONTENT:
        add_l(r, P_ALIGN_CONTENT);
        add_l(r, P_JUSTIFY_CONTENT);
        return true;
    case SH_PLACE_ITEMS:
        add_l(r, P_ALIGN_ITEMS);
        add_l(r, P_JUSTIFY_ITEMS);
        return true;
    case SH_PLACE_SELF:
        add_l(r, P_ALIGN_SELF);
        add_l(r, P_JUSTIFY_SELF);
        return true;
    case SH_GRID_ROW:
        add_l(r, P_GRID_ROW_START);
        add_l(r, P_GRID_ROW_END);
        return true;
    case SH_GRID_COLUMN:
        add_l(r, P_GRID_COLUMN_START);
        add_l(r, P_GRID_COLUMN_END);
        return true;
    case SH_GRID_AREA:
        add_l(r, P_GRID_ROW_START);
        add_l(r, P_GRID_COLUMN_START);
        add_l(r, P_GRID_ROW_END);
        add_l(r, P_GRID_COLUMN_END);
        return true;
    case SH_GRID_TEMPLATE:
        add_l(r, P_GRID_TEMPLATE_ROWS);
        add_l(r, P_GRID_TEMPLATE_COLUMNS);
        add_l(r, P_GRID_TEMPLATE_AREAS);
        return true;
    case SH_GRID:
        add_l(r, P_GRID_TEMPLATE_ROWS);
        add_l(r, P_GRID_TEMPLATE_COLUMNS);
        add_l(r, P_GRID_TEMPLATE_AREAS);
        add_l(r, P_GRID_AUTO_ROWS);
        add_l(r, P_GRID_AUTO_COLUMNS);
        add_l(r, P_GRID_AUTO_FLOW);
        return true;
    }
    // Logical names.
    uint32_t rest;
    int base = -1;  // the top longhand of a box4 family
    if (starts(s, len, "margin-", &rest)) {
        base = P_MARGIN_TOP;
    } else if (starts(s, len, "padding-", &rest)) {
        base = P_PADDING_TOP;
    } else if (starts(s, len, "inset-", &rest)) {
        base = P_TOP;
    }
    int side;
    bool inl;
    if (base >= 0) {
        if (logical_side(s + rest, len - rest, &side, &inl)) {
            r->p = (int16_t) (base + side);
            r->flip = inl ? DF_FLIP : 0;
            return true;
        }
        if (css_ieq(s + rest, len - rest, "block") || css_ieq(s + rest, len - rest, "inline")) {
            bool in = css_ieq(s + rest, len - rest, "inline");
            r->sh = SH_PAIR;
            add_l(r, base + (in ? 3 : 0));
            add_l(r, base + (in ? 1 : 2));
            r->flip = in ? DF_FLIP : 0;
            return true;
        }
        return false;
    }
    if (starts(s, len, "border-", &rest)) {
        const char* t = s + rest;
        uint32_t tl = len - rest;
        static const char g_parts[3][8] = {"-width", "-style", "-color"};
        // border-<logical side>[-part]
        for (int part = -1; part < 3; part++) {
            uint32_t pl = part < 0 ? 0 : 6;
            if (tl <= pl || (part >= 0 && !css_ieq(t + tl - pl, pl, g_parts[part]))) {
                continue;
            }
            if (logical_side(t, tl - pl, &side, &inl)) {
                r->flip = inl ? DF_FLIP : 0;
                if (part >= 0) {
                    r->p = (int16_t) border_prop(side, part);
                } else {
                    r->sh = SH_BORDER_SIDE1;
                    for (int q = 0; q < 3; q++) {
                        add_l(r, border_prop(side, q));
                    }
                }
                return true;
            }
            if (css_ieq(t, tl - pl, "block") || css_ieq(t, tl - pl, "inline")) {
                bool in = css_ieq(t, tl - pl, "inline");
                int s1 = in ? 3 : 0;
                int s2 = in ? 1 : 2;
                r->flip = in ? DF_FLIP : 0;
                if (part >= 0) {
                    r->sh = SH_PAIR;
                    add_l(r, border_prop(s1, part));
                    add_l(r, border_prop(s2, part));
                } else {
                    r->sh = SH_BORDER_PAIR;
                    for (int q = 0; q < 3; q++) {
                        add_l(r, border_prop(s1, q));
                        add_l(r, border_prop(s2, q));
                    }
                }
                return true;
            }
        }
        return false;
    }
    // Logical sizes.
    static const char g_sizes[] = "inline-size\0block-size\0min-inline-size\0min-block-size\0max-inline-size\0"
                                  "max-block-size\0";
    static const uint8_t g_size_props[6] = {P_WIDTH, P_HEIGHT, P_MIN_WIDTH, P_MIN_HEIGHT, P_MAX_WIDTH, P_MAX_HEIGHT};
    off = 0;
    for (int k = 0; k < 6; k++) {
        uint32_t n = slen(g_sizes + off);
        if (css_ieq(s, len, g_sizes + off)) {
            r->p = g_size_props[k];
            return true;
        }
        off += n + 1;
    }
    return false;
}

// ---- shorthand parsing ----

typedef struct {
    arena* mem;
    const css_tokens* ts;
    bool quirks;
} sh_ctx;

static bool comp_longhand(const sh_ctx* c, int p, uint32_t start, uint32_t end, css_value* out) {
    return parse_longhand(c->mem, p, c->ts, start, comp_end(c->ts, start, end), c->quirks, out);
}

// background: per layer <bg-image> || <bg-position> [/ <bg-size>]? ||
// <repeat-style> || <attachment> || <box> || <box>, the last layer also
// || <color>; what a layer leaves out is reset. One box sets origin and
// clip, two set origin then clip. vals: color, image, position-x/-y,
// size, repeat, attachment, origin, clip.
static bool parse_bg_shorthand(const sh_ctx* c, uint32_t i, uint32_t end, css_value* vals) {
    const css_tokens* ts = c->ts;
    uint32_t ls[MAX_LAYERS + 1], le[MAX_LAYERS + 1];
    uint32_t nl = bg_layers(ts, i, end, ls, le);
    if (nl > MAX_LAYERS) {
        return false;
    }
    css_value lay[8][MAX_LAYERS];
    for (uint32_t l = 0; l < nl; l++) {
        uint32_t cs[MAX_COMPS + 1];
        uint32_t n = components(ts, ls[l], le[l], cs);
        if (n == 0 || n > MAX_COMPS) {
            return false;
        }
        css_value v[8];
        for (int k = 0; k < 8; k++) {
            const css_value* init = css_initial_value((uint16_t) (P_BACKGROUND_IMAGE + k));
            v[k] = ((const css_value*) init->u.p)[0];
        }
        bool img = false, pos = false, rep = false, att = false, color = false;
        int boxes = 0;
        uint32_t k = 0;
        while (k < n) {
            const css_token* t = &ts->t[cs[k]];
            uint16_t kw;
            if (!img && bg_image_layer(c->mem, ts, cs[k], &v[0])) {
                img = true;
                k++;
                continue;
            }
            if (!pos && (comp_kw(ts, cs[k], "left right top bottom center") != K_INVALID
                         || t->type == CT_DIMENSION || t->type == CT_PERCENT || t->type == CT_NUMBER
                         || t->type == CT_FUNCTION)) {
                // The longest run of 1-4 components that is a position;
                // none (a color function, say) tries the other parts.
                uint32_t run = 0;
                while (k + run < n && run < 4 && !css_is_delim(&ts->t[cs[k + run]], '/')) {
                    run++;
                }
                css_value px = v[1], py = v[2];
                while (run > 0 && !parse_bg_position(c->mem, ts, cs + k, run, le[l], c->quirks, &v[1], &v[2])) {
                    run--;
                }
                if (run == 0) {
                    v[1] = px;
                    v[2] = py;
                    goto not_position;
                }
                k += run;
                pos = true;
                if (k < n && css_is_delim(&ts->t[cs[k]], '/')) {
                    k++;
                    uint32_t m = n - k < 2 ? n - k : 2;
                    while (m > 0 && !parse_bg_size(c->mem, ts, cs + k, m, le[l], &v[3])) {
                        m--;
                    }
                    if (m == 0) {
                        return false;
                    }
                    k += m;
                }
                continue;
            }
        not_position:
            if (!rep && (k + 1 < n && parse_bg_repeat(ts, cs + k, 2, &v[4]))) {
                rep = true;
                k += 2;
                continue;
            }
            if (!rep && parse_bg_repeat(ts, cs + k, 1, &v[4])) {
                rep = true;
                k++;
                continue;
            }
            if (!att && (kw = comp_kw(ts, cs[k], "scroll fixed local")) != K_INVALID) {
                v[5] = kw_value(kw);
                att = true;
                k++;
                continue;
            }
            if (boxes < 2 && (kw = comp_kw(ts, cs[k], "border-box padding-box content-box")) != K_INVALID) {
                if (boxes == 0) {
                    v[6] = kw_value(kw);
                }
                v[7] = kw_value(kw);
                boxes++;
                k++;
                continue;
            }
            if (!color && l == nl - 1 && comp_longhand(c, P_BACKGROUND_COLOR, cs[k], le[l], &vals[0])) {
                color = true;
                k++;
                continue;
            }
            return false;
        }
        for (int p = 0; p < 8; p++) {
            lay[p][l] = v[p];
        }
    }
    for (int p = 0; p < 8; p++) {
        if (!layer_list(c->mem, lay[p], nl, &vals[1 + p])) {
            return false;
        }
    }
    return true;
}

// Fills vals[] (aligned with r->l) from [i, end). Longhands a shorthand
// leaves out get their initial value.
static bool parse_shorthand(const sh_ctx* c, const prop_name* r, uint32_t i, uint32_t end, css_value* vals) {
    const css_tokens* ts = c->ts;
    // The grid shorthands may hold any number of components.
    switch (r->sh) {
    case SH_GRID_ROW:
    case SH_GRID_COLUMN:
        return css_parse_grid_line_pair(ts, i, end, vals);
    case SH_GRID_AREA:
        return css_parse_grid_area(ts, i, end, vals);
    case SH_GRID_TEMPLATE:
        return css_parse_grid_template(c->mem, ts, i, end, vals);
    case SH_GRID:
        return css_parse_grid(c->mem, ts, i, end, vals);
    }
    uint32_t cs[MAX_COMPS + 1];
    uint32_t n = components(ts, i, end, cs);
    if (n == 0 || n > MAX_COMPS) {
        return false;
    }
    for (uint32_t k = 0; k < r->n; k++) {
        vals[k] = *css_initial_value(r->l[k]);
    }
    switch (r->sh) {
    case SH_MARGIN:
    case SH_PADDING:
    case SH_INSET:
    case SH_BORDER_WIDTH:
    case SH_BORDER_STYLE:
    case SH_BORDER_COLOR: {
        if (n > 4) {
            return false;
        }
        css_value v[4];
        for (uint32_t k = 0; k < n; k++) {
            if (!comp_longhand(c, r->l[k], cs[k], end, &v[k])) {
                return false;
            }
        }
        vals[0] = v[0];
        vals[1] = n > 1 ? v[1] : v[0];
        vals[2] = n > 2 ? v[2] : v[0];
        vals[3] = n > 3 ? v[3] : vals[1];
        return true;
    }
    case SH_PLACE_CONTENT:
    case SH_PLACE_ITEMS:
    case SH_PLACE_SELF: {
        // Values may be two words (last baseline, safe center): the first
        // longhand takes the shortest prefix it parses, the second the rest.
        for (uint32_t k = 1; k < n; k++) {
            if (parse_longhand(c->mem, r->l[0], c->ts, cs[0], cs[k], c->quirks, &vals[0])
                && parse_longhand(c->mem, r->l[1], c->ts, cs[k], end, c->quirks, &vals[1])) {
                return true;
            }
        }
        if (!parse_longhand(c->mem, r->l[0], c->ts, cs[0], end, c->quirks, &vals[0])) {
            return false;
        }
        // One value: both. Where the justify part can't take it (baseline in
        // place-content, legacy), the fallback.
        if (!parse_longhand(c->mem, r->l[1], c->ts, cs[0], end, c->quirks, &vals[1])) {
            if (r->sh != SH_PLACE_CONTENT) {
                return false;
            }
            vals[1] = kw_value(vals[0].kw == K_BASELINE ? K_START : K_NORMAL);
        }
        return true;
    }
    case SH_PAIR:
    case SH_GAP:
    case SH_OVERFLOW: {
        if (n > 2) {
            return false;
        }
        if (!comp_longhand(c, r->l[0], cs[0], end, &vals[0])) {
            return false;
        }
        if (n == 2) {
            return comp_longhand(c, r->l[1], cs[1], end, &vals[1]);
        }
        // One value: both.
        return comp_longhand(c, r->l[1], cs[0], end, &vals[1]);
    }
    case SH_BORDER:
    case SH_BORDER_TOP:
    case SH_BORDER_RIGHT:
    case SH_BORDER_BOTTOM:
    case SH_BORDER_LEFT:
    case SH_BORDER_SIDE1:
    case SH_BORDER_PAIR:
    case SH_OUTLINE: {
        // width || style || color, applied to every side named.
        if (n > 3) {
            return false;
        }
        int wp = r->sh == SH_OUTLINE ? P_OUTLINE_WIDTH : P_BORDER_TOP_WIDTH;
        int sp = r->sh == SH_OUTLINE ? P_OUTLINE_STYLE : P_BORDER_TOP_STYLE;
        int cp = r->sh == SH_OUTLINE ? P_OUTLINE_COLOR : P_BORDER_TOP_COLOR;
        css_value part[3] = {*css_initial_value((uint16_t) wp), *css_initial_value((uint16_t) sp),
                             *css_initial_value((uint16_t) cp)};
        bool seen[3] = {false, false, false};
        for (uint32_t k = 0; k < n; k++) {
            css_value v;
            if (!seen[0] && comp_longhand(c, wp, cs[k], end, &v)) {
                part[0] = v;
                seen[0] = true;
            } else if (!seen[1] && comp_longhand(c, sp, cs[k], end, &v)) {
                part[1] = v;
                seen[1] = true;
            } else if (!seen[2] && comp_longhand(c, cp, cs[k], end, &v)) {
                part[2] = v;
                seen[2] = true;
            } else {
                return false;
            }
        }
        for (uint32_t k = 0; k < r->n; k++) {
            int l = r->l[k];
            int which = l == P_OUTLINE_WIDTH || (l >= P_BORDER_TOP_WIDTH && l <= P_BORDER_LEFT_WIDTH)   ? 0
                        : l == P_OUTLINE_STYLE || (l >= P_BORDER_TOP_STYLE && l <= P_BORDER_LEFT_STYLE) ? 1
                                                                                                         : 2;
            vals[k] = part[which];
        }
        return true;
    }
    case SH_FONT: {
        // [style || weight || variant/stretch normal]? size [/ line-height]? family
        uint32_t k = 0;
        int normals = 0;
        bool style = false;
        bool weight = false;
        for (; k < n; k++) {
            const css_token* t = &ts->t[cs[k]];
            css_value v;
            if (css_is_ident(t, "normal")) {
                normals++;
                continue;
            }
            if (!style && comp_longhand(c, P_FONT_STYLE, cs[k], end, &v)) {
                vals[0] = v;
                style = true;
            } else if (!weight && comp_longhand(c, P_FONT_WEIGHT, cs[k], end, &v)) {
                vals[1] = v;
                weight = true;
            } else if (css_is_ident(t, "small-caps")
                       || (t->type == CT_IDENT
                           && in_list("ultra-condensed extra-condensed condensed semi-condensed semi-expanded "
                                      "expanded extra-expanded ultra-expanded",
                                      t->s, t->len))) {
                // font-variant-caps / font-stretch: accepted, not supported
            } else {
                break;
            }
        }
        if (normals > 4 || k >= n) {
            return false;
        }
        if (!comp_longhand(c, P_FONT_SIZE, cs[k], end, &vals[2])) {
            return false;
        }
        k++;
        if (k < n && css_is_delim(&ts->t[cs[k]], '/')) {
            if (k + 1 >= n || !comp_longhand(c, P_LINE_HEIGHT, cs[k + 1], end, &vals[3])) {
                return false;
            }
            k += 2;
        }
        if (k >= n) {
            return false;
        }
        return parse_font_family(c->mem, ts, cs[k], end, &vals[4]);
    }
    case SH_BACKGROUND:
        return parse_bg_shorthand(c, i, end, vals);
    case SH_BG_POSITION: {
        uint32_t ls[MAX_LAYERS + 1], le[MAX_LAYERS + 1];
        uint32_t nl = bg_layers(ts, i, end, ls, le);
        if (nl > MAX_LAYERS) {
            return false;
        }
        css_value xs[MAX_LAYERS], ys[MAX_LAYERS];
        for (uint32_t l = 0; l < nl; l++) {
            uint32_t lc[MAX_COMPS + 1];
            uint32_t ln = components(ts, ls[l], le[l], lc);
            if (!parse_bg_position(c->mem, ts, lc, ln, le[l], c->quirks, &xs[l], &ys[l])) {
                return false;
            }
        }
        return layer_list(c->mem, xs, nl, &vals[0]) && layer_list(c->mem, ys, nl, &vals[1]);
    }
    case SH_LIST_STYLE: {
        // type || position || image; "none" goes to the image first, then the type.
        int nones = 0;
        bool type = false;
        bool pos = false;
        bool image = false;
        for (uint32_t k = 0; k < n; k++) {
            const css_token* t = &ts->t[cs[k]];
            css_value v;
            if (css_is_ident(t, "none")) {
                nones++;
            } else if (!pos && comp_longhand(c, P_LIST_STYLE_POSITION, cs[k], end, &v)) {
                vals[1] = v;
                pos = true;
            } else if (!image && (t->type == CT_URL || t->type == CT_FUNCTION)) {
                image = true;
            } else if (!type && comp_longhand(c, P_LIST_STYLE_TYPE, cs[k], end, &v)) {
                vals[0] = v;
                type = true;
            } else {
                return false;
            }
        }
        if (nones > 2 || (nones == 2 && (type || image)) || (nones == 1 && type && image)) {
            return false;
        }
        if (nones > 0 && !type && (nones == 2 || image || true)) {
            if (!(nones == 1 && !image && type)) {
                vals[0] = kw_value(K_NONE);
            }
        }
        return true;
    }
    case SH_FLEX: {
        if (n == 1 && css_is_ident(&ts->t[cs[0]], "none")) {
            vals[0].type = CV_NUM;
            vals[0].num = 0;
            vals[1].type = CV_NUM;
            vals[1].num = 0;
            vals[2] = kw_value(K_AUTO);
            return true;
        }
        if (n == 1 && css_is_ident(&ts->t[cs[0]], "auto")) {
            vals[0].type = CV_NUM;
            vals[0].num = 1;
            vals[1].type = CV_NUM;
            vals[1].num = 1;
            vals[2] = kw_value(K_AUTO);
            return true;
        }
        if (n > 3) {
            return false;
        }
        // <grow> <shrink>? || <basis>; an omitted basis is 0%.
        vals[0].type = CV_NUM;
        vals[0].num = 1;
        vals[1].type = CV_NUM;
        vals[1].num = 1;
        vals[2] = (css_value){0};
        vals[2].type = CV_LEN;
        vals[2].unit = U_PX;
        vals[2].pct = 0;
        vals[2].kw = 1;  // marks "0%" below
        bool grow = false;
        bool basis = false;
        for (uint32_t k = 0; k < n; k++) {
            css_value v;
            const css_token* t = &ts->t[cs[k]];
            if (!grow && (t->type == CT_NUMBER || (t->type == CT_FUNCTION && !basis))
                && css_parse_number(c->mem, ts, cs[k], comp_end(ts, cs[k], end), false, &v)
                && !(t->type == CT_NUMBER && t->num == 0 && basis == false && k + 1 == n && n == 3)) {
                vals[0] = v;
                grow = true;
                if (k + 1 < n && css_parse_number(c->mem, ts, cs[k + 1], comp_end(ts, cs[k + 1], end), false, &v)) {
                    vals[1] = v;
                    k++;
                }
            } else if (!basis && comp_longhand(c, P_FLEX_BASIS, cs[k], end, &v)) {
                vals[2] = v;
                basis = true;
            } else {
                return false;
            }
        }
        if (!basis) {
            vals[2] = (css_value){0};
            vals[2].type = CV_LEN;
            vals[2].unit = U_PX;
            vals[2].pct = 0;
            vals[2].kw = 1;  // "0%": a percentage of zero
        }
        return true;
    }
    case SH_FLEX_FLOW:
    case SH_TEXT_DECORATION: {
        bool seen[3] = {false, false, false};
        if (n > 4) {
            return false;
        }
        for (uint32_t k = 0; k < n; k++) {
            css_value v;
            bool ok = false;
            for (uint32_t q = 0; q < r->n && !ok; q++) {
                if (!seen[q]) {
                    if (r->l[q] == P_TEXT_DECORATION_LINE) {
                        // The line keywords may be several components.
                        uint32_t e = k;
                        while (e < n && ts->t[cs[e]].type == CT_IDENT
                               && in_list("underline overline line-through blink none", ts->t[cs[e]].s,
                                          ts->t[cs[e]].len)) {
                            e++;
                        }
                        if (e > k && parse_td_line(ts, cs[k], e < n ? cs[e] : end, &v)) {
                            vals[q] = v;
                            seen[q] = true;
                            ok = true;
                            k = e - 1;
                        }
                    } else if (comp_longhand(c, r->l[q], cs[k], end, &v)) {
                        vals[q] = v;
                        seen[q] = true;
                        ok = true;
                    }
                }
            }
            if (!ok) {
                return false;
            }
        }
        return true;
    }
    }
    return false;
}

// ---- declarations ----

static const char g_wide[] = "inherit initial unset revert revert-layer";

static bool has_var(const css_tokens* ts, uint32_t i, uint32_t end) {
    for (uint32_t k = i; k < end; k++) {
        const css_token* t = &ts->t[k];
        if (t->type == CT_FUNCTION && (css_ieq(t->s, t->len, "var") || css_ieq(t->s, t->len, "env"))) {
            return true;
        }
    }
    return false;
}

static bool push_decl(hbuf* out, uint16_t p, uint8_t flags, uint8_t sh, const css_value* v) {
    css_decl d = {0};
    d.prop = p;
    d.flags = flags;
    d.sh = sh;
    d.v = *v;
    return hbuf_push(out, &d, sizeof(d));
}

bool css_parse_declaration(arena* mem, const char* name, uint32_t name_len, const css_tokens* ts, uint32_t i,
                           uint32_t end, bool quirks, uint8_t flags, hbuf* out) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (name_len >= 2 && name[0] == '-' && name[1] == '-') {
        css_decl d = {0};
        d.prop = P_CUSTOM;
        d.flags = flags;
        d.name = name;
        d.name_len = name_len;
        d.v.type = CV_TOKENS;
        d.v.u.p = ts->t + i;
        d.v.n = end - i;
        if (end == i + 1 && ts->t[i].type == CT_IDENT && in_list(g_wide, ts->t[i].s, ts->t[i].len)) {
            d.flags |= DF_WIDE;
            d.v = kw_value(kw_find(ts->t[i].s, ts->t[i].len));
        }
        return hbuf_push(out, &d, sizeof(d));
    }
    prop_name r;
    if (!resolve_name(name, name_len, &r) || i >= end) {
        return false;
    }
    uint32_t mark = out->len;
    bool ok = true;
    if (end == i + 1 && ts->t[i].type == CT_IDENT && in_list(g_wide, ts->t[i].s, ts->t[i].len)) {
        css_value v = kw_value(kw_find(ts->t[i].s, ts->t[i].len));
        if (r.p >= 0) {
            ok = push_decl(out, (uint16_t) r.p, flags | DF_WIDE | r.flip, 0, &v);
        } else {
            for (uint32_t k = 0; k < r.n && ok; k++) {
                ok = push_decl(out, r.l[k], flags | DF_WIDE | r.flip, 0, &v);
            }
        }
    } else if (has_var(ts, i, end)) {
        css_value v = {0};
        v.type = CV_TOKENS;
        v.u.p = ts->t + i;
        v.n = end - i;
        if (r.p >= 0) {
            ok = push_decl(out, (uint16_t) r.p, flags | DF_PENDING | r.flip, SH_NONE, &v);
        } else {
            // The shorthand's own name goes with it, so the substituted value
            // parses as that shorthand again.
            for (uint32_t k = 0; k < r.n && ok; k++) {
                css_decl d = {0};
                d.prop = r.l[k];
                d.flags = flags | DF_PENDING | r.flip;
                d.sh = r.sh;
                d.v = v;
                d.name = name;
                d.name_len = name_len;
                ok = hbuf_push(out, &d, sizeof(d));
            }
        }
    } else if (r.p >= 0) {
        css_value v;
        ok = parse_longhand(mem, r.p, ts, i, end, quirks, &v) && push_decl(out, (uint16_t) r.p, flags | r.flip, 0, &v);
    } else {
        css_value vals[12];
        sh_ctx c = {mem, ts, quirks};
        ok = parse_shorthand(&c, &r, i, end, vals);
        for (uint32_t k = 0; k < r.n && ok; k++) {
            ok = push_decl(out, r.l[k], flags | r.flip, 0, &vals[k]);
        }
    }
    if (!ok) {
        out->len = mark;
    }
    return ok;
}

bool css_parse_substituted(arena* mem, uint16_t prop, uint8_t sh, const css_tokens* ts, bool quirks, css_value* out) {
    (void) sh;
    uint32_t end = ts->n - 1;  // the EOF token
    return parse_longhand(mem, prop, ts, 0, end, quirks, out);
}

bool css_parse_substituted_sh(arena* mem, const char* name, uint32_t name_len, uint16_t prop, const css_tokens* ts,
                              bool quirks, css_value* out) {
    prop_name r;
    if (!resolve_name(name, name_len, &r) || r.sh == SH_NONE) {
        return false;
    }
    css_value vals[12];
    sh_ctx c = {mem, ts, quirks};
    if (!parse_shorthand(&c, &r, 0, ts->n - 1, vals)) {
        return false;
    }
    for (uint32_t k = 0; k < r.n; k++) {
        if (r.l[k] == prop) {
            *out = vals[k];
            return true;
        }
    }
    return false;
}

// ---- initial values ----

static css_value g_initial[P_COUNT];
static bool g_initial_done;
static arena g_initial_mem;

static void init_initial(void) {
    for (int p = 0; p < P_COUNT; p++) {
        const char* s = prop_initial(p);
        css_tokens ts;
        if (!css_tokenize(&g_initial_mem, (const uint8_t*) s, slen(s), &ts, NULL)
            || !parse_longhand(&g_initial_mem, p, &ts, 0, ts.n - 1, false, &g_initial[p])) {
            g_initial[p] = kw_value(K_INITIAL);  // a bug in the table; the self-check catches it
        }
    }
    g_initial_done = true;
}

const css_value* css_initial_value(uint16_t prop) {
    if (!g_initial_done) {
        init_initial();
    }
    return &g_initial[prop];
}

// Checks the tables: every listed keyword exists, every initial value
// parses. Returns the number of problems (the host test prints them).
int css_props_selfcheck(char* bad, uint32_t cap) {
    int problems = 0;
    uint32_t w = 0;
    for (int p = 0; p < P_COUNT; p++) {
        const css_value* v = css_initial_value((uint16_t) p);
        const char* list = prop_keywords(p);
        bool init_bad = v->type == CV_KW && v->kw == K_INITIAL;
        const char* q = list;
        bool kw_bad = false;
        while (*q) {
            while (*q == ' ') {
                q++;
            }
            uint32_t n = 0;
            while (q[n] && q[n] != ' ') {
                n++;
            }
            if (n > 0 && kw_find(q, n) == K_INVALID) {
                kw_bad = true;
            }
            q += n;
        }
        if (init_bad || kw_bad) {
            problems++;
            const char* nm = g_css_prop_names[p];
            for (uint32_t k = 0; nm[k] && w + 2 < cap; k++) {
                bad[w++] = nm[k];
            }
            if (w + 2 < cap) {
                bad[w++] = ' ';
            }
        }
    }
    if (cap > 0) {
        bad[w < cap ? w : cap - 1] = 0;
    }
    return problems;
}

// ---- computed values ----

// Chromium's keyword font-size tables (strict mode) for a medium of 16px
// and of 13px (monospace).
static const uint8_t g_font_kw16[8] = {9, 10, 13, 16, 18, 24, 32, 48};
static const uint8_t g_font_kw13[8] = {9, 10, 12, 13, 16, 20, 26, 39};

static int font_kw_index(uint16_t kw) {
    switch (kw) {
    case K_XX_SMALL:
        return 1;
    case K_X_SMALL:
        return 2;
    case K_SMALL:
        return 3;
    case K_MEDIUM:
        return 4;
    case K_LARGE:
        return 5;
    case K_X_LARGE:
        return 6;
    case K_XX_LARGE:
        return 7;
    case K_XXX_LARGE:
        return 8;
    }
    return 0;
}

static float kw_size(int kw, bool mono) {
    return (float) (mono ? g_font_kw13 : g_font_kw16)[kw - 1];
}

static bool is_monospace(const css_value* fam) {
    if (fam->type != CV_LIST || fam->n != 1) {
        return false;
    }
    const css_value* v = (const css_value*) fam->u.p;
    return v->type == CV_KW && v->kw == K_MONOSPACE;
}

static float bwidth_px(const css_value* v, const css_len_ctx* lc) {
    if (v->type == CV_KW) {
        return v->kw == K_THIN ? 1.0f : v->kw == K_THICK ? 5.0f : 3.0f;
    }
    css_value o;
    if (v->type == CV_LEN) {
        return css_unit_to_px(v->num, v->unit, lc);
    }
    if (v->type == CV_CALC && css_compute_length(NULL, v, lc, &o) && o.type == CV_LEN) {
        return o.num;
    }
    return 3.0f;
}

// Chromium snaps border widths to device pixels: below 1 rounds up to 1,
// above floors.
static float snap_width(float w) {
    if (w <= 0) {
        return 0;
    }
    if (w < 1) {
        return 1;
    }
    return (float) (int64_t) w;
}

static uint16_t weight_bolder(float w) {
    return w < 350 ? 400 : w < 550 ? 700 : w < 900 ? 900 : (uint16_t) w;
}

static uint16_t weight_lighter(float w) {
    return w < 100 ? (uint16_t) w : w < 550 ? 100 : w < 750 ? 400 : 700;
}

// A background layer list with its lengths in px (positions, sizes);
// the list is shared when nothing changes.
static bool compute_bg_len(arena* mem, const css_value* v, const css_len_ctx* lc, css_value* o, bool* changed) {
    *o = *v;
    if (v->type == CV_CALC || (v->type == CV_LEN && v->unit != U_PX)) {
        uint16_t pct_mark = v->kw;
        if (!css_compute_length(mem, v, lc, o)) {
            return false;
        }
        if (o->type == CV_LEN) {
            o->kw = pct_mark;
        }
        *changed = true;
    } else if (v->type == CV_LIST) {
        const css_value* in = (const css_value*) v->u.p;
        css_value items[2];
        bool any = false;
        for (uint32_t k = 0; k < v->n && k < 2; k++) {
            if (!compute_bg_len(mem, &in[k], lc, &items[k], &any)) {
                return false;
            }
        }
        if (any) {
            *changed = true;
            return layer_list(mem, items, v->n, o);
        }
    }
    return true;
}

// A gradient's lengths in px (colors stay: currentcolor is the element's).
static bool compute_gradient(arena* mem, const css_value* v, const css_len_ctx* lc, css_value* o, bool* changed) {
    const css_gradient* g = (const css_gradient*) v->u.p;
    bool any = false;
    css_gradient* n = (css_gradient*) arena_alloc(mem, sizeof(css_gradient));
    css_gstop* s = n ? (css_gstop*) arena_alloc(mem, sizeof(css_gstop) * g->nstops) : NULL;
    if (s == NULL) {
        return false;
    }
    *n = *g;
    if (!compute_bg_len(mem, &g->rx, lc, &n->rx, &any) || !compute_bg_len(mem, &g->ry, lc, &n->ry, &any)
        || !compute_bg_len(mem, &g->px, lc, &n->px, &any) || !compute_bg_len(mem, &g->py, lc, &n->py, &any)) {
        return false;
    }
    for (uint32_t k = 0; k < g->nstops; k++) {
        s[k] = g->stops[k];
        if (!compute_bg_len(mem, &g->stops[k].pos, lc, &s[k].pos, &any)) {
            return false;
        }
    }
    n->stops = s;
    *o = *v;
    if (any) {
        o->u.p = n;  // else the copy is just unused arena space
        *changed = true;
    }
    return true;
}

static bool compute_bg(arena* mem, const css_value* v, const css_len_ctx* lc, css_value* o) {
    *o = *v;
    if (v->type != CV_LIST) {
        return true;
    }
    const css_value* in = (const css_value*) v->u.p;
    css_value items[MAX_LAYERS];
    bool changed = false;
    for (uint32_t k = 0; k < v->n && k < MAX_LAYERS; k++) {
        bool ok = in[k].type == CV_GRADIENT ? compute_gradient(mem, &in[k], lc, &items[k], &changed)
                                            : compute_bg_len(mem, &in[k], lc, &items[k], &changed);
        if (!ok) {
            return false;
        }
    }
    return !changed || layer_list(mem, items, v->n, o);
}

bool css_compute_style(arena* mem, const css_value* spec, const bool* inherited, const css_compute_ctx* ctx,
                       css_style* out) {
    const css_style* par = ctx->parent;
    // font-family first: it decides the keyword font-size table.
    out->v[P_FONT_FAMILY] = spec[P_FONT_FAMILY];
    out->monospace = is_monospace(&spec[P_FONT_FAMILY]);
    // font-size: em and percentages against the parent's.
    int pkw = par != NULL ? par->font_kw : 4;
    float pmul = par != NULL ? par->font_mul : 1;
    float ppx = par != NULL ? par->v[P_FONT_SIZE].num : 16;
    const css_value* fs = &spec[P_FONT_SIZE];
    out->font_kw = 0;
    out->font_mul = 1;
    float size = ppx;
    css_len_ctx pc = {ppx, ctx->root_font_size > 0 ? ctx->root_font_size : 16, ppx * 1.2f, ctx->root_line_height,
                      ctx->vw, ctx->vh};
    if (par == NULL) {
        pc.root_font_size = 16;
    }
    if (inherited[P_FONT_SIZE]) {
        if (pkw) {
            out->font_kw = (uint8_t) pkw;
            out->font_mul = pmul;
            size = kw_size(pkw, out->monospace) * pmul;
        }
    } else if (fs->type == CV_KW && (fs->kw == K_LARGER || fs->kw == K_SMALLER)) {
        float f = fs->kw == K_LARGER ? 1.2f : 1 / 1.2f;
        if (pkw) {
            out->font_kw = (uint8_t) pkw;
            out->font_mul = pmul * f;
            size = kw_size(pkw, out->monospace) * out->font_mul;
        } else {
            size = ppx * f;
        }
    } else if (fs->type == CV_KW) {
        out->font_kw = (uint8_t) font_kw_index(fs->kw);
        if (out->font_kw == 0) {
            out->font_kw = 4;
        }
        size = kw_size(out->font_kw, out->monospace);
    } else if (fs->type == CV_LEN && (fs->unit == U_EM || (fs->num == 0 && fs->pct != 0)) && pkw) {
        // A multiple of a keyword size stays keyword-based.
        float f = fs->unit == U_EM ? fs->num : fs->pct / 100;
        out->font_kw = (uint8_t) pkw;
        out->font_mul = pmul * f;
        size = kw_size(pkw, out->monospace) * out->font_mul;
    } else {
        css_value o;
        if (css_compute_length(mem, fs, &pc, &o) && o.type == CV_LEN) {
            size = o.num + ppx * o.pct / 100;
        }
    }
    if (size < 0) {
        size = 0;
    }
    out->v[P_FONT_SIZE] = (css_value){0};
    out->v[P_FONT_SIZE].type = CV_LEN;
    out->v[P_FONT_SIZE].num = size;
    // line-height: lh units need it in px.
    css_len_ctx lc = {size, ctx->root_font_size > 0 ? ctx->root_font_size : size, size * 1.2f, ctx->root_line_height,
                      ctx->vw, ctx->vh};
    const css_value* lh = &spec[P_LINE_HEIGHT];
    if (inherited[P_LINE_HEIGHT]) {
        out->v[P_LINE_HEIGHT] = *lh;
    } else if (lh->type == CV_LEN || lh->type == CV_CALC) {
        css_value o;
        if (!css_compute_length(mem, lh, &lc, &o)) {
            return false;
        }
        if (o.type == CV_LEN) {
            o.num += size * o.pct / 100;
            o.pct = 0;
        }
        out->v[P_LINE_HEIGHT] = o;
    } else {
        out->v[P_LINE_HEIGHT] = *lh;
    }
    if (out->v[P_LINE_HEIGHT].type == CV_LEN) {
        lc.line_height = out->v[P_LINE_HEIGHT].num;
    } else if (out->v[P_LINE_HEIGHT].type == CV_NUM) {
        lc.line_height = out->v[P_LINE_HEIGHT].num * size;
    }
    if (ctx->root_line_height <= 0) {
        lc.root_line_height = lc.line_height;
    }
    for (int p = 0; p < P_COUNT; p++) {
        if (p == P_FONT_FAMILY || p == P_FONT_SIZE || p == P_LINE_HEIGHT) {
            continue;
        }
        const css_value* v = &spec[p];
        if (inherited[p]) {
            out->v[p] = *v;
            continue;
        }
        css_value o = *v;
        switch (g_css_prop_kind[p]) {
        case PK_LEN:
            if (v->type == CV_LEN || v->type == CV_CALC) {
                if (!css_compute_length(mem, v, &lc, &o)) {
                    return false;
                }
                if (!(g_css_prop_flags[p] & PF_NEG) && o.type == CV_LEN && o.num < 0 && o.pct == 0) {
                    o.num = 0;  // a math function out of range clamps
                }
            }
            break;
        case PK_BWIDTH:
            o = (css_value){0};
            o.type = CV_LEN;
            o.num = snap_width(bwidth_px(v, &lc));
            break;
        case PK_BSPACING: {
            o.num = css_unit_to_px(v->num, v->unit, &lc);
            o.pct = css_unit_to_px(v->pct, (uint8_t) v->kw, &lc);
            o.unit = U_PX;
            o.kw = U_PX;
            break;
        }
        case PK_BG:
            if (!compute_bg(mem, v, &lc, &o)) {
                return false;
            }
            break;
        case PK_TRANSFORM:
            if (!css_compute_transform(mem, v, &lc, &o)) {
                return false;
            }
            break;
        case PK_TORIGIN:
            if (!css_compute_transform_origin(mem, v, &lc, &o)) {
                return false;
            }
            break;
        case PK_FILTER:
            if (!css_compute_filter(mem, v, &lc, &o)) {
                return false;
            }
            break;
        case PK_GTRACKS:
        case PK_GAUTO:
            if (!css_compute_grid_tracks(mem, v, &lc, &o)) {
                return false;
            }
            break;
        case PK_FWEIGHT:
            if (v->type == CV_KW) {
                float pw = par != NULL ? par->v[P_FONT_WEIGHT].num : 400;
                o = (css_value){0};
                o.type = CV_NUM;
                o.num = v->kw == K_BOLD      ? 700
                        : v->kw == K_BOLDER  ? weight_bolder(pw)
                        : v->kw == K_LIGHTER ? weight_lighter(pw)
                                             : 400;
            }
            break;
        case PK_KW:
            if (p == P_TEXT_ALIGN && v->kw == K_MATCH_PARENT) {
                o = par != NULL ? par->v[P_TEXT_ALIGN] : kw_value(K_START);  // as Chromium: the parent's value
            } else if (p == P_TEXT_ALIGN && v->kw == K_INTERNAL_CENTER) {
                // Chromium's th default: center, unless an alignment was inherited (tr align=right).
                bool start = par == NULL || par->v[P_TEXT_ALIGN].kw == K_START;
                o = start ? kw_value(K_CENTER) : par->v[P_TEXT_ALIGN];
            }
            break;
        case PK_ALIGN:
            if (p == P_JUSTIFY_ITEMS && v->kw == K_LEGACY) {
                // legacy alone: the parent's legacy <position>, else normal.
                bool inh = par != NULL && (par->v[P_JUSTIFY_ITEMS].n & CSS_ALIGN_LEGACY);
                o = inh ? par->v[P_JUSTIFY_ITEMS] : kw_value(K_NORMAL);
            }
            break;
        case PK_OPACITY:
            o.num = o.num < 0 ? 0 : o.num > 1 ? 1 : o.num;
            break;
        case PK_COLOR:
            if (p == P_COLOR && v->kw == K_CURRENTCOLOR) {
                o = par != NULL ? par->v[P_COLOR] : *css_initial_value(P_COLOR);
            }
            break;
        default:
            break;
        }
        out->v[p] = o;
    }
    // Border widths are zero without a border style.
    for (int side = 0; side < 4; side++) {
        uint16_t st = out->v[P_BORDER_TOP_STYLE + side].kw;
        if (st == K_NONE || st == K_HIDDEN) {
            out->v[P_BORDER_TOP_WIDTH + side].num = 0;
        }
    }
    // overflow: visible next to a scrolling value becomes auto (clip stays,
    // as in Chromium).
    uint16_t ox = out->v[P_OVERFLOW_X].kw;
    uint16_t oy = out->v[P_OVERFLOW_Y].kw;
    bool xs = ox != K_VISIBLE && ox != K_CLIP;
    bool ys = oy != K_VISIBLE && oy != K_CLIP;
    if (xs && oy == K_VISIBLE) {
        out->v[P_OVERFLOW_Y].kw = K_AUTO;
    } else if (ys && ox == K_VISIBLE) {
        out->v[P_OVERFLOW_X].kw = K_AUTO;
    }
    // float: none for absolutely positioned boxes.
    uint16_t pos = out->v[P_POSITION].kw;
    if (pos == K_ABSOLUTE || pos == K_FIXED) {
        out->v[P_FLOAT] = kw_value(K_NONE);
    }
    return true;
}

static uint16_t blockified(uint16_t d) {
    switch (d) {
    case K_INLINE:
    case K_INLINE_BLOCK:
    case K_TABLE_ROW_GROUP:
    case K_TABLE_HEADER_GROUP:
    case K_TABLE_FOOTER_GROUP:
    case K_TABLE_ROW:
    case K_TABLE_CELL:
    case K_TABLE_COLUMN_GROUP:
    case K_TABLE_COLUMN:
    case K_TABLE_CAPTION:
    case K_RUBY:
    case K_RUBY_TEXT:
        return K_BLOCK;
    case K_INLINE_TABLE:
        return K_TABLE;
    case K_INLINE_FLEX:
        return K_FLEX;
    case K_INLINE_GRID:
        return K_GRID;
    case K_INLINE_GRID_LANES:
        return K_GRID_LANES;
    case K_MATH:
        return K_BLOCK;
    }
    return d;
}

void css_blockify(css_style* s, bool root, const css_style* parent) {
    uint16_t d = s->v[P_DISPLAY].kw;
    uint16_t pd = parent != NULL ? parent->v[P_DISPLAY].kw : K_BLOCK;
    s->item = (uint8_t) ((pd == K_FLEX || pd == K_INLINE_FLEX || pd == K_GRID || pd == K_INLINE_GRID
                          || pd == K_GRID_LANES || pd == K_INLINE_GRID_LANES)
                         && d != K_CONTENTS && d != K_NONE);
    uint16_t pos = s->v[P_POSITION].kw;
    bool b = root || s->v[P_FLOAT].kw != K_NONE || pos == K_ABSOLUTE || pos == K_FIXED || s->item;
    if (root && d == K_CONTENTS) {
        d = K_BLOCK;
    }
    s->orig_inline = (uint8_t) (d == K_INLINE || d == K_INLINE_BLOCK || d == K_INLINE_TABLE || d == K_INLINE_FLEX
                                || d == K_INLINE_GRID || d == K_INLINE_GRID_LANES || d == K_RUBY || d == K_MATH);
    if (b && d != K_NONE && d != K_CONTENTS) {
        d = blockified(d);
    }
    s->v[P_DISPLAY].kw = d;
}

// ---- serialization ----

static void put_s(hbuf* out, const char* s) {
    hbuf_push(out, s, slen(s));
}

static void put_px(hbuf* out, double v) {
    css_fmt_number(out, v);
    put_s(out, "px");
}

static bool ident_char(uint8_t c, bool first) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80 || c == '-'
           || (!first && c >= '0' && c <= '9');
}

// One identifier, as the serializer would write it unquoted?
static bool is_plain_ident(const char* s, uint32_t n) {
    if (n == 0 || (s[0] >= '0' && s[0] <= '9') || (n >= 2 && s[0] == '-' && s[1] >= '0' && s[1] <= '9')
        || (n == 1 && s[0] == '-')) {
        return false;
    }
    for (uint32_t k = 0; k < n; k++) {
        if (!ident_char((uint8_t) s[k], k == 0)) {
            return false;
        }
    }
    return true;
}

static void put_string(hbuf* out, const char* s, uint32_t n) {
    hbuf_putc(out, '"');
    for (uint32_t k = 0; k < n; k++) {
        uint8_t c = (uint8_t) s[k];
        if (c == '"' || c == '\\') {
            hbuf_putc(out, '\\');
            hbuf_putc(out, c);
        } else if (c < 0x20 || c == 0x7F) {
            static const char hex[] = "0123456789abcdef";
            hbuf_putc(out, '\\');
            if (c >= 16) {
                hbuf_putc(out, (uint8_t) hex[c >> 4]);
            }
            hbuf_putc(out, (uint8_t) hex[c & 15]);
            hbuf_putc(out, ' ');
        } else {
            hbuf_putc(out, c);
        }
    }
    hbuf_putc(out, '"');
}

static void put_color(hbuf* out, const css_style* s, const css_value* v) {
    if (v->type == CV_COLOR && v->kw == K_CURRENTCOLOR) {
        v = &s->v[P_COLOR];
    }
    css_fmt_color(out, v->u.rgb, v->num);
}

static void put_len(hbuf* out, const css_value* v) {
    if (v->type == CV_KW) {
        put_s(out, g_css_keywords[v->kw]);
    } else if (v->type == CV_CALC) {
        put_s(out, "calc(?)");  // nonlinear math with percentages: resolved at layout
    } else if (v->pct != 0 && v->num != 0) {
        put_s(out, "calc(");
        css_fmt_number(out, v->pct);
        put_s(out, v->num < 0 ? "% - " : "% + ");
        put_px(out, v->num < 0 ? -v->num : v->num);
        hbuf_putc(out, ')');
    } else if (v->pct != 0 || v->kw == 1) {
        css_fmt_number(out, v->pct);
        hbuf_putc(out, '%');
    } else {
        put_px(out, v->num);
    }
}

static void put_bg_layer(hbuf* out, uint16_t p, const css_value* v) {
    switch (p) {
    case P_BACKGROUND_IMAGE:
        if (v->type == CV_URL) {
            put_s(out, "url(");
            put_string(out, (const char*) v->u.p, v->n);
            hbuf_putc(out, ')');
        } else {
            put_s(out, "none");
        }
        return;
    case P_BACKGROUND_POSITION_X:
    case P_BACKGROUND_POSITION_Y:
        put_len(out, v);
        return;
    case P_BACKGROUND_SIZE:
        if (v->type == CV_LIST) {
            const css_value* a = (const css_value*) v->u.p;
            put_len(out, &a[0]);
            // Chrome drops the second value only from "auto auto".
            if (!(a[0].type == CV_KW && a[1].type == CV_KW)) {
                hbuf_putc(out, ' ');
                put_len(out, &a[1]);
            }
        } else {
            put_s(out, g_css_keywords[v->kw]);
        }
        return;
    case P_BACKGROUND_REPEAT:
        if (v->kw == v->n) {
            put_s(out, g_css_keywords[v->kw]);
        } else if (v->kw == K_REPEAT && v->n == K_NO_REPEAT) {
            put_s(out, "repeat-x");
        } else if (v->kw == K_NO_REPEAT && v->n == K_REPEAT) {
            put_s(out, "repeat-y");
        } else {
            put_s(out, g_css_keywords[v->kw]);
            hbuf_putc(out, ' ');
            put_s(out, g_css_keywords[v->n]);
        }
        return;
    default:
        put_s(out, g_css_keywords[v->kw]);
        return;
    }
}

void css_serialize(const css_style* s, uint16_t p, hbuf* out) {
    const css_value* v = &s->v[p];
    switch (g_css_prop_kind[p]) {
    case PK_BG: {
        // As many layers as background-image has; shorter lists repeat.
        const css_value* img = &s->v[P_BACKGROUND_IMAGE];
        uint32_t layers = img->type == CV_LIST && img->n ? img->n : 1;
        const css_value* items = (const css_value*) v->u.p;
        for (uint32_t k = 0; v->type == CV_LIST && v->n && k < layers; k++) {
            if (k > 0) {
                put_s(out, ", ");
            }
            put_bg_layer(out, p, &items[k % v->n]);
        }
        return;
    }
    case PK_KW:
    case PK_CURSOR:
        put_s(out, g_css_keywords[v->kw]);
        return;
    case PK_TRANSFORM:
        css_put_transform(out, v);
        return;
    case PK_TORIGIN:
        css_put_transform_origin(out, v);
        return;
    case PK_FILTER:
        css_put_filter(out, v, s->v[P_COLOR].u.rgb, s->v[P_COLOR].num);
        return;
    case PK_GTRACKS:
    case PK_GAUTO:
        css_put_grid_tracks(out, v);
        return;
    case PK_GAREAS:
        css_put_grid_areas(out, v);
        return;
    case PK_GFLOW:
        css_put_grid_flow(out, v);
        return;
    case PK_LDIR:
        put_s(out, g_css_keywords[v->kw]);
        put_s(out, v->n & CSS_LANES_FILL_REVERSE ? " fill-reverse" : "");
        put_s(out, v->n & CSS_LANES_TRACK_REVERSE ? " track-reverse" : "");
        return;
    case PK_GLINE:
        css_put_grid_line(out, v);
        return;
    case PK_ALIGN:
        put_s(out, v->n & CSS_ALIGN_LAST     ? "last "
                   : v->n & CSS_ALIGN_SAFE   ? "safe "
                   : v->n & CSS_ALIGN_UNSAFE ? "unsafe "
                   : v->n & CSS_ALIGN_LEGACY ? "legacy "
                                             : "");
        // Chrome computes flex-start/-end with an overflow position as
        // flow-start/-end.
        if ((v->n & (CSS_ALIGN_SAFE | CSS_ALIGN_UNSAFE)) && (v->kw == K_FLEX_START || v->kw == K_FLEX_END)) {
            put_s(out, v->kw == K_FLEX_START ? "flow-start" : "flow-end");
            return;
        }
        put_s(out, g_css_keywords[v->kw]);
        return;
    case PK_LEN:
        if ((p == P_MIN_WIDTH || p == P_MIN_HEIGHT) && v->type == CV_KW && v->kw == K_AUTO && !s->item) {
            put_s(out, "0px");
        } else if ((p == P_WORD_SPACING) && v->type == CV_KW) {
            put_s(out, "0px");
        } else {
            put_len(out, v);
        }
        return;
    case PK_BWIDTH:
    case PK_FSIZE:
        put_px(out, v->num);
        return;
    case PK_COLOR:
        put_color(out, s, v);
        return;
    case PK_NUM:
    case PK_OPACITY:
    case PK_FWEIGHT:
        css_fmt_number(out, v->num);
        return;
    case PK_INT:
        if (v->type == CV_KW) {
            put_s(out, g_css_keywords[v->kw]);
        } else {
            css_fmt_number(out, v->num);
        }
        return;
    case PK_LHEIGHT:
        if (v->type == CV_KW) {
            put_s(out, "normal");
        } else if (v->type == CV_NUM) {
            put_px(out, v->num * s->v[P_FONT_SIZE].num);
        } else {
            put_len(out, v);
        }
        return;
    case PK_FFAMILY: {
        const css_value* items = (const css_value*) v->u.p;
        for (uint32_t k = 0; k < v->n; k++) {
            if (k > 0) {
                put_s(out, ", ");
            }
            if (items[k].type == CV_KW) {
                put_s(out, g_css_keywords[items[k].kw]);
            } else if (is_plain_ident((const char*) items[k].u.p, items[k].n)) {
                hbuf_push(out, items[k].u.p, items[k].n);
            } else {
                put_string(out, (const char*) items[k].u.p, items[k].n);
            }
        }
        return;
    }
    case PK_TDLINE:
        if (v->kw == K_NONE || v->n == 0) {
            put_s(out, "none");
        } else {
            static const char names[4][14] = {"underline", "overline", "line-through", "blink"};
            bool first = true;
            for (int b = 0; b < 4; b++) {
                if (v->n & (1u << b)) {
                    if (!first) {
                        hbuf_putc(out, ' ');
                    }
                    put_s(out, names[b]);
                    first = false;
                }
            }
        }
        return;
    case PK_BSPACING:
        put_px(out, v->num);
        if (v->pct != v->num) {
            hbuf_putc(out, ' ');
            put_px(out, v->pct);
        }
        return;
    case PK_LSTYPE:
        if (v->type == CV_KW) {
            put_s(out, g_css_keywords[v->kw]);
        } else if (v->unit == 1) {
            hbuf_push(out, v->u.p, v->n);
        } else {
            put_string(out, (const char*) v->u.p, v->n);
        }
        return;
    case PK_CONTENT: {
        if (v->type == CV_KW) {
            put_s(out, g_css_keywords[v->kw]);
            return;
        }
        const css_value* items = (const css_value*) v->u.p;
        for (uint32_t k = 0; k < v->n; k++) {
            const css_value* it = &items[k];
            if (k > 0) {
                hbuf_putc(out, ' ');
            }
            if (it->type == CV_STR) {
                put_string(out, (const char*) it->u.p, it->n);
            } else if (it->type == CV_URL) {
                put_s(out, "url(");
                put_string(out, (const char*) it->u.p, it->n);
                hbuf_putc(out, ')');
            } else if (it->type == CV_ATTR) {
                put_s(out, "attr(");
                hbuf_push(out, it->u.p, it->n);
                hbuf_putc(out, ')');
            } else if (it->type == CV_COUNTER) {
                const css_value* a = (const css_value*) it->u.p;
                put_s(out, it->unit ? "counters(" : "counter(");
                hbuf_push(out, a[0].u.p, a[0].n);
                if (it->unit) {
                    put_s(out, ", ");
                    put_string(out, (const char*) a[1].u.p, a[1].n);
                }
                if (!(a[2].type == CV_KW && a[2].kw == K_DECIMAL)) {
                    put_s(out, ", ");
                    if (a[2].type == CV_KW) {
                        put_s(out, g_css_keywords[a[2].kw]);
                    } else {
                        hbuf_push(out, a[2].u.p, a[2].n);
                    }
                }
                hbuf_putc(out, ')');
            } else if (it->type == CV_KW) {
                put_s(out, g_css_keywords[it->kw]);
            }
        }
        return;
    }
    }
}
