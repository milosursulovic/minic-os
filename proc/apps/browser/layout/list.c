// List markers: their text (counter styles) and, for the symbols (disc,
// circle, square), Blink's sizes - an inside marker is an inline box in
// the item's first line, an outside one is painted beside it.

#include "lbox.h"

static void put(char* out, uint32_t cap, uint32_t* n, const char* s) {
    while (*s && *n + 1 < cap) {
        out[(*n)++] = *s++;
    }
    out[*n] = 0;
}

static void put_cp(char* out, uint32_t cap, uint32_t* n, uint32_t c) {
    if (*n + 5 >= cap) {
        return;
    }
    if (c < 0x80) {
        out[(*n)++] = (char) c;
    } else if (c < 0x800) {
        out[(*n)++] = (char) (0xC0 | (c >> 6));
        out[(*n)++] = (char) (0x80 | (c & 0x3F));
    } else {
        out[(*n)++] = (char) (0xE0 | (c >> 12));
        out[(*n)++] = (char) (0x80 | ((c >> 6) & 0x3F));
        out[(*n)++] = (char) (0x80 | (c & 0x3F));
    }
    out[*n] = 0;
}

static void decimal(char* out, uint32_t cap, uint32_t* n, int64_t v, bool leading_zero) {
    char tmp[24];
    int k = 0;
    bool neg = v < 0;
    uint64_t u = neg ? (uint64_t) -v : (uint64_t) v;
    do {
        tmp[k++] = (char) ('0' + u % 10);
        u /= 10;
    } while (u);
    if (neg) {
        put(out, cap, n, "-");
    }
    if (leading_zero && k == 1) {
        put(out, cap, n, "0");
    }
    while (k && *n + 1 < cap) {
        out[(*n)++] = tmp[--k];
    }
    out[*n] = 0;
}

static void roman(char* out, uint32_t cap, uint32_t* n, int32_t v, bool upper) {
    static const uint16_t values[13] = {1000, 900, 500, 400, 100, 90, 50, 40, 10, 9, 5, 4, 1};
    static const char upper_s[13][3] = {"M", "CM", "D", "CD", "C", "XC", "L", "XL", "X", "IX", "V", "IV", "I"};
    static const char lower_s[13][3] = {"m", "cm", "d", "cd", "c", "xc", "l", "xl", "x", "ix", "v", "iv", "i"};
    for (int k = 0; k < 13; k++) {
        while (v >= values[k]) {
            put(out, cap, n, upper ? upper_s[k] : lower_s[k]);
            v -= values[k];
        }
    }
}

static void alphabetic(char* out, uint32_t cap, uint32_t* n, int32_t v, uint32_t first, uint32_t count) {
    uint32_t digits[16];
    int k = 0;
    while (v > 0 && k < 16) {
        v--;
        digits[k++] = (uint32_t) (v % (int32_t) count);
        v /= (int32_t) count;
    }
    while (k) {
        uint32_t d = digits[--k];
        uint32_t c = first + d;
        if (first == 0x3B1 && c >= 0x3C2) {
            c++;  // lower-greek skips final sigma
        }
        put_cp(out, cap, n, c);
    }
}

uint16_t lmarker_text(const lbox* li, char* out, uint32_t cap, uint32_t* len) {
    *len = 0;
    out[0] = 0;
    const css_value* v = &li->st->v[P_LIST_STYLE_TYPE];
    if (v->type == CV_STR && v->unit != 1) {
        uint32_t n = v->n < cap - 1 ? v->n : cap - 1;
        for (uint32_t k = 0; k < n; k++) {
            out[k] = ((const char*) v->u.p)[k];
        }
        out[n] = 0;
        *len = n;
        return K_INVALID;
    }
    uint16_t kw = v->type == CV_KW ? v->kw : K_DECIMAL;
    if (kw == K_NONE) {
        return K_NONE;
    }
    if (kw == K_DISC || kw == K_CIRCLE || kw == K_SQUARE) {
        return kw;
    }
    uint32_t n = 0;
    int32_t ord = li->ordinal;
    if (kw == K_DISCLOSURE_OPEN || kw == K_DISCLOSURE_CLOSED) {
        put_cp(out, cap, &n, kw == K_DISCLOSURE_OPEN ? 0x25BE : 0x25B8);
        put(out, cap, &n, " ");
        *len = n;
        return K_INVALID;
    }
    if ((kw == K_LOWER_ROMAN || kw == K_UPPER_ROMAN) && ord >= 1 && ord <= 3999) {
        roman(out, cap, &n, ord, kw == K_UPPER_ROMAN);
    } else if ((kw == K_LOWER_ALPHA || kw == K_LOWER_LATIN) && ord >= 1) {
        alphabetic(out, cap, &n, ord, 'a', 26);
    } else if ((kw == K_UPPER_ALPHA || kw == K_UPPER_LATIN) && ord >= 1) {
        alphabetic(out, cap, &n, ord, 'A', 26);
    } else if (kw == K_LOWER_GREEK && ord >= 1) {
        alphabetic(out, cap, &n, ord, 0x3B1, 24);
    } else {
        decimal(out, cap, &n, ord, kw == K_DECIMAL_LEADING_ZERO);
    }
    put(out, cap, &n, ". ");
    *len = n;
    return K_INVALID;
}

// Blink's ListMarker::WidthOfSymbol and the bullet inside it.
static int32_t ascent_px(const lfont* f) {
    return f->ascent / LU_ONE;
}

lu lmarker_symbol_width(const lfont* f) {
    return (lu) ((ascent_px(f) * 2 / 3 + 1) / 2 + 2) * LU_ONE;
}

void lmarker_bullet(const lfont* f, lu* dx, lu* dy, lu* size) {
    int32_t a = ascent_px(f);
    int32_t w = (a * 2 / 3 + 1) / 2;
    *dx = LU_ONE;
    *dy = (lu) (3 * (a - a * 2 / 3) / 2) * LU_ONE;
    *size = (lu) w * LU_ONE;
}

lu lmarker_outside_offset(const lfont* f, lu width, bool symbol) {
    if (!symbol) {
        return -width;
    }
    int32_t offset = ascent_px(f) * 2 / 3;
    return (lu) (-offset - 7 - 1) * LU_ONE;
}

void lmarker_layout(lctx* l, lbox* m) {
    lfont f;
    lfont_get(l->t->fonts, m, &f);
    lbox* li = m->parent;
    while (li && !(li->flags & LBF_LIST_ITEM)) {
        li = li->parent;
    }
    char text[64];
    uint32_t len;
    uint16_t sym = li ? lmarker_text(li, text, sizeof text, &len) : K_NONE;
    for (int s = 0; s < 4; s++) {
        m->m[s] = m->b[s] = m->p[s] = 0;
    }
    if (sym == K_DISC || sym == K_CIRCLE || sym == K_SQUARE) {
        m->w = lmarker_symbol_width(&f);
        m->m[3] = -LU_ONE;
        m->m[1] = lu_from_px(m->st->v[P_FONT_SIZE].num);
    } else if (sym == K_NONE) {
        m->w = 0;
    } else {
        int64_t hu = 0;
        uint32_t i = 0;
        while (i < len) {
            hu += lfont_advance(&f, lfont_utf8(text, len, &i));
        }
        m->w = lu_from_hu_ceil(hu);
    }
    m->h = f.ascent + f.descent;
    m->base_first = f.ascent;
    m->base_last = f.ascent;
    m->min_w = m->max_w = m->w + m->m[1] + m->m[3];
    m->flags |= LBF_INTRINSIC;
}
