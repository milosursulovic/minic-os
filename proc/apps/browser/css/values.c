// CSS values (values.h): CSS Values 4 lengths and math functions, CSS
// Color 4 colors, and their serialization.

#include "values.h"
#include "css_colors.h"

const char g_css_keywords[K_COUNT][24] = {
    "",
#define CSS_KW_TEXT(id, text) text,
    CSS_KEYWORDS(CSS_KW_TEXT)
#undef CSS_KW_TEXT
};

// ---- small helpers ----

static uint32_t trim_end(const css_tokens* ts, uint32_t i, uint32_t end) {
    while (end > i && ts->t[end - 1].type == CT_WS) {
        end--;
    }
    return end;
}

static double clampd(double v, double lo, double hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

static double round_half_up(double v) {
    double f = (double) (int64_t) v;
    if (v < 0 && f != v) {
        f -= 1;  // floor for negatives
    }
    return v - f >= 0.5 ? f + 1 : f;
}

uint16_t css_keyword_of(const css_token* t, const uint16_t* list) {
    if (t->type != CT_IDENT) {
        return K_INVALID;
    }
    for (; *list != 0; list++) {
        if (css_ieq(t->s, t->len, g_css_keywords[*list])) {
            return *list;
        }
    }
    return K_INVALID;
}

uint16_t css_parse_keyword(const css_tokens* ts, uint32_t i, uint32_t end, const uint16_t* list) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (end != i + 1) {
        return K_INVALID;
    }
    return css_keyword_of(&ts->t[i], list);
}

// ---- units ----

static const char g_units[U_COUNT][5] = {"px", "em", "rem", "ex", "ch", "vw", "vh", "vmin", "vmax",
                                          "pt", "pc", "in", "cm", "mm", "q", "lh", "rlh"};

static int length_unit(const css_token* t) {
    for (int u = 0; u < U_COUNT; u++) {
        if (css_ieq(t->u, t->ulen, g_units[u])) {
            return u;
        }
    }
    // Dynamic/small/large viewport units resolve like vw/vh here (no
    // collapsing browser chrome).
    if (css_ieq(t->u, t->ulen, "svw") || css_ieq(t->u, t->ulen, "lvw") || css_ieq(t->u, t->ulen, "dvw")) {
        return U_VW;
    }
    if (css_ieq(t->u, t->ulen, "svh") || css_ieq(t->u, t->ulen, "lvh") || css_ieq(t->u, t->ulen, "dvh")) {
        return U_VH;
    }
    return -1;
}

// Degrees for an angle dimension, false if t is none.
static bool angle_deg(const css_token* t, double* deg) {
    if (t->type == CT_NUMBER && t->num == 0) {
        *deg = 0;
        return true;
    }
    if (t->type != CT_DIMENSION) {
        return false;
    }
    if (css_ieq(t->u, t->ulen, "deg")) {
        *deg = t->num;
    } else if (css_ieq(t->u, t->ulen, "rad")) {
        *deg = t->num * 57.29577951308232;
    } else if (css_ieq(t->u, t->ulen, "grad")) {
        *deg = t->num * 0.9;
    } else if (css_ieq(t->u, t->ulen, "turn")) {
        *deg = t->num * 360;
    } else {
        return false;
    }
    return true;
}

float css_unit_to_px(float v, uint8_t unit, const css_len_ctx* c) {
    switch (unit) {
    case U_PX:
        return v;
    case U_EM:
        return v * c->font_size;
    case U_REM:
        return v * c->root_font_size;
    case U_EX:
    case U_CH:
        return v * c->font_size * 0.5f;  // no font metrics: the fallback ratio
    case U_VW:
        return v * c->vw / 100;
    case U_VH:
        return v * c->vh / 100;
    case U_VMIN:
        return v * (c->vw < c->vh ? c->vw : c->vh) / 100;
    case U_VMAX:
        return v * (c->vw > c->vh ? c->vw : c->vh) / 100;
    case U_PT:
        return v * 4.0f / 3.0f;
    case U_PC:
        return v * 16;
    case U_IN:
        return v * 96;
    case U_CM:
        return v * 96.0f / 2.54f;
    case U_MM:
        return v * 96.0f / 25.4f;
    case U_Q:
        return v * 96.0f / 101.6f;
    case U_LH:
        return v * c->line_height;
    case U_RLH:
        return v * c->root_line_height;
    default:
        return v;
    }
}

// ---- math functions ----

enum { T_BAD = 0, T_NUMBER = 1, T_LENGTH = 2 };  // percentages count as lengths here

typedef struct {
    arena* mem;
    const css_tokens* ts;
    bool percent_ok;   // the context takes percentages
    bool saw_percent;
    uint32_t depth;    // nested parentheses/functions, at most CALC_MAX_DEPTH
} calc_parser;

// Deeper math is refused: it bounds this parser's recursion and
// css_calc_eval()'s, whatever the input.
#define CALC_MAX_DEPTH 64

static css_calc* calc_node(calc_parser* cp, uint8_t op, uint32_t n) {
    css_calc* c = (css_calc*) arena_alloc(cp->mem, sizeof(css_calc));
    if (c == NULL) {
        return NULL;
    }
    c->op = op;
    c->n = n;
    if (n > 0) {
        c->kids = (css_calc**) arena_alloc(cp->mem, sizeof(css_calc*) * n);
        if (c->kids == NULL) {
            return NULL;
        }
    }
    return c;
}

static css_calc* parse_sum(calc_parser* cp, uint32_t i, uint32_t end, int* type);

static bool is_math_function(const css_token* t) {
    return t->type == CT_FUNCTION
           && (css_ieq(t->s, t->len, "calc") || css_ieq(t->s, t->len, "-webkit-calc") || css_ieq(t->s, t->len, "min")
               || css_ieq(t->s, t->len, "max") || css_ieq(t->s, t->len, "clamp"));
}

// A comma-separated argument list of a math function: [i, end) is inside the parens.
static css_calc* parse_args(calc_parser* cp, uint32_t i, uint32_t end, uint8_t op, uint32_t want, int* type) {
    css_calc* kids[32];
    uint32_t n = 0;
    int t = T_BAD;
    uint32_t start = i;
    for (uint32_t k = i; k <= end; k = k < end ? css_next(cp->ts, k) : end + 1) {
        if (k == end || cp->ts->t[k].type == CT_COMMA) {
            int kt;
            if (n == 32) {
                return NULL;
            }
            css_calc* a = parse_sum(cp, start, k, &kt);
            if (a == NULL || (t != T_BAD && kt != t)) {
                return NULL;
            }
            t = kt;
            kids[n++] = a;
            start = k + 1;
        }
    }
    if ((want && n != want) || n == 0) {
        return NULL;
    }
    css_calc* c = calc_node(cp, op, n);
    if (c == NULL) {
        return NULL;
    }
    for (uint32_t k = 0; k < n; k++) {
        c->kids[k] = kids[k];
    }
    *type = t;
    return c;
}

static css_calc* parse_value_in(calc_parser* cp, uint32_t i, uint32_t end, int* type);

static css_calc* parse_value(calc_parser* cp, uint32_t i, uint32_t end, int* type) {
    if (cp->depth == CALC_MAX_DEPTH) {
        return NULL;
    }
    cp->depth++;
    css_calc* c = parse_value_in(cp, i, end, type);
    cp->depth--;
    return c;
}

static css_calc* parse_value_in(calc_parser* cp, uint32_t i, uint32_t end, int* type) {
    i = css_skip_ws(cp->ts, i, end);
    end = trim_end(cp->ts, i, end);
    if (i >= end) {
        return NULL;
    }
    const css_token* t = &cp->ts->t[i];
    if (css_next(cp->ts, i) != end) {
        return NULL;
    }
    if (t->type == CT_NUMBER || t->type == CT_PERCENT || t->type == CT_DIMENSION) {
        css_calc* c = calc_node(cp, CALC_LEAF, 0);
        if (c == NULL) {
            return NULL;
        }
        c->num = t->num;
        if (t->type == CT_NUMBER) {
            c->kind = 0;
            *type = T_NUMBER;
        } else if (t->type == CT_PERCENT) {
            if (!cp->percent_ok) {
                return NULL;
            }
            cp->saw_percent = true;
            c->kind = 2;
            *type = T_LENGTH;
        } else {
            int u = length_unit(t);
            if (u < 0) {
                return NULL;
            }
            c->kind = 1;
            c->unit = (uint8_t) u;
            *type = T_LENGTH;
        }
        return c;
    }
    if (t->type == CT_IDENT) {
        double v;
        if (css_ieq(t->s, t->len, "pi")) {
            v = 3.141592653589793;
        } else if (css_ieq(t->s, t->len, "e")) {
            v = 2.718281828459045;
        } else {
            return NULL;
        }
        css_calc* c = calc_node(cp, CALC_LEAF, 0);
        if (c != NULL) {
            c->num = v;
        }
        *type = T_NUMBER;
        return c;
    }
    if (t->type == CT_LPAREN) {
        return parse_sum(cp, i + 1, t->end, type);
    }
    if (t->type == CT_FUNCTION) {
        if (css_ieq(t->s, t->len, "calc") || css_ieq(t->s, t->len, "-webkit-calc")) {
            return parse_sum(cp, i + 1, t->end, type);
        }
        if (css_ieq(t->s, t->len, "min")) {
            return parse_args(cp, i + 1, t->end, CALC_MIN, 0, type);
        }
        if (css_ieq(t->s, t->len, "max")) {
            return parse_args(cp, i + 1, t->end, CALC_MAX, 0, type);
        }
        if (css_ieq(t->s, t->len, "clamp")) {
            return parse_args(cp, i + 1, t->end, CALC_CLAMP, 3, type);
        }
    }
    return NULL;
}

static css_calc* parse_product(calc_parser* cp, uint32_t i, uint32_t end, int* type) {
    css_calc* factors[32];
    uint32_t n = 0;
    int t = T_NUMBER;
    bool divide = false;
    uint32_t start = i;
    for (uint32_t k = i; k <= end; k = k < end ? css_next(cp->ts, k) : end + 1) {
        bool op = k < end && (css_is_delim(&cp->ts->t[k], '*') || css_is_delim(&cp->ts->t[k], '/'));
        if (k == end || op) {
            int ft;
            if (n == 32) {
                return NULL;
            }
            css_calc* f = parse_value(cp, start, k, &ft);
            if (f == NULL) {
                return NULL;
            }
            if (divide) {
                if (ft != T_NUMBER) {
                    return NULL;  // only division by a number
                }
                css_calc* inv = calc_node(cp, CALC_INVERT, 1);
                if (inv == NULL) {
                    return NULL;
                }
                inv->kids[0] = f;
                f = inv;
            } else if (ft == T_LENGTH) {
                if (t == T_LENGTH) {
                    return NULL;  // length * length
                }
                t = T_LENGTH;
            }
            factors[n++] = f;
            if (op) {
                divide = css_is_delim(&cp->ts->t[k], '/');
            }
            start = k + 1;
        }
    }
    *type = t;
    if (n == 1) {
        return factors[0];
    }
    css_calc* c = calc_node(cp, CALC_PRODUCT, n);
    if (c == NULL) {
        return NULL;
    }
    for (uint32_t k = 0; k < n; k++) {
        c->kids[k] = factors[k];
    }
    return c;
}

// calc-sum: products joined by " + " / " - " (whitespace required around them).
static css_calc* parse_sum(calc_parser* cp, uint32_t i, uint32_t end, int* type) {
    const css_tokens* ts = cp->ts;
    css_calc* terms[32];
    uint32_t n = 0;
    int t = T_BAD;
    uint32_t start = i;
    bool negate = false;
    for (uint32_t k = i; k <= end; k = k < end ? css_next(ts, k) : end + 1) {
        bool op = false;
        if (k < end && (css_is_delim(&ts->t[k], '+') || css_is_delim(&ts->t[k], '-'))) {
            // Must be surrounded by whitespace.
            if (k == i || ts->t[k - 1].type != CT_WS || k + 1 >= end || ts->t[k + 1].type != CT_WS) {
                return NULL;
            }
            op = true;
        }
        if (k == end || op) {
            int pt;
            if (n == 32) {
                return NULL;
            }
            css_calc* p = parse_product(cp, start, k, &pt);
            if (p == NULL || (t != T_BAD && pt != t)) {
                return NULL;
            }
            t = pt;
            if (negate) {
                css_calc* neg = calc_node(cp, CALC_NEGATE, 1);
                if (neg == NULL) {
                    return NULL;
                }
                neg->kids[0] = p;
                p = neg;
            }
            terms[n++] = p;
            if (op) {
                negate = css_is_delim(&ts->t[k], '-');
            }
            start = k + 1;
        }
    }
    *type = t;
    if (n == 1) {
        return terms[0];
    }
    css_calc* c = calc_node(cp, CALC_SUM, n);
    if (c == NULL) {
        return NULL;
    }
    for (uint32_t k = 0; k < n; k++) {
        c->kids[k] = terms[k];
    }
    return c;
}

// A linear form px + pct% (+ number for dimensionless terms), or false if
// min/max/clamp mixes in percentages (resolved only at layout).
typedef struct {
    double px;
    double pct;
} lin;

static bool calc_linear(const css_calc* c, const css_len_ctx* ctx, lin* out) {
    switch (c->op) {
    case CALC_LEAF:
        out->px = c->kind == 0 ? c->num : c->kind == 1 ? css_unit_to_px((float) c->num, c->unit, ctx) : 0;
        if (c->kind == 1 && c->unit == U_PX) {
            out->px = c->num;  // keep double precision
        }
        out->pct = c->kind == 2 ? c->num : 0;
        return true;
    case CALC_NEGATE:
        if (!calc_linear(c->kids[0], ctx, out)) {
            return false;
        }
        out->px = -out->px;
        out->pct = -out->pct;
        return true;
    case CALC_INVERT:
        if (!calc_linear(c->kids[0], ctx, out)) {
            return false;
        }
        out->px = out->px == 0 ? 1e30 : 1 / out->px;
        return true;
    case CALC_SUM: {
        lin acc = {0, 0};
        for (uint32_t k = 0; k < c->n; k++) {
            lin v;
            if (!calc_linear(c->kids[k], ctx, &v)) {
                return false;
            }
            acc.px += v.px;
            acc.pct += v.pct;
        }
        *out = acc;
        return true;
    }
    case CALC_PRODUCT: {
        // At most one factor has a dimension; the rest are numbers.
        lin acc = {1, 0};
        bool dim = false;
        for (uint32_t k = 0; k < c->n; k++) {
            lin v;
            if (!calc_linear(c->kids[k], ctx, &v)) {
                return false;
            }
            if (v.pct != 0 || (c->kids[k]->op == CALC_LEAF && c->kids[k]->kind != 0)) {
                if (dim) {
                    return false;
                }
                dim = true;
                acc.pct = acc.px * v.pct;
                acc.px = acc.px * v.px;
            } else if (dim) {
                acc.px *= v.px;
                acc.pct *= v.px;
            } else {
                acc.px *= v.px;
            }
        }
        *out = acc;
        return true;
    }
    case CALC_MIN:
    case CALC_MAX:
    case CALC_CLAMP: {
        double vals[32];
        if (c->n == 0 || c->n > 32 || (c->op == CALC_CLAMP && c->n != 3)) {
            return false;
        }
        for (uint32_t k = 0; k < c->n; k++) {
            lin v;
            if (!calc_linear(c->kids[k], ctx, &v) || v.pct != 0) {
                return false;
            }
            vals[k] = v.px;
        }
        double r = vals[0];
        if (c->op == CALC_CLAMP) {
            r = vals[1] < vals[0] ? vals[0] : vals[1] > vals[2] ? vals[2] : vals[1];
            if (vals[0] > vals[2]) {
                r = vals[0];
            }
        } else {
            for (uint32_t k = 1; k < c->n; k++) {
                r = c->op == CALC_MIN ? (vals[k] < r ? vals[k] : r) : (vals[k] > r ? vals[k] : r);
            }
        }
        out->px = r;
        out->pct = 0;
        return true;
    }
    }
    return false;
}

double css_calc_eval(const css_calc* c, const css_len_ctx* ctx, double basis, int* kind) {
    (void) kind;
    switch (c->op) {
    case CALC_LEAF:
        if (c->kind == 2) {
            return c->num * basis / 100;
        }
        return c->kind == 1 ? css_unit_to_px((float) c->num, c->unit, ctx) : c->num;
    case CALC_NEGATE:
        return -css_calc_eval(c->kids[0], ctx, basis, kind);
    case CALC_INVERT: {
        double v = css_calc_eval(c->kids[0], ctx, basis, kind);
        return v == 0 ? 1e30 : 1 / v;
    }
    case CALC_SUM: {
        double s = 0;
        for (uint32_t k = 0; k < c->n; k++) {
            s += css_calc_eval(c->kids[k], ctx, basis, kind);
        }
        return s;
    }
    case CALC_PRODUCT: {
        double s = 1;
        for (uint32_t k = 0; k < c->n; k++) {
            s *= css_calc_eval(c->kids[k], ctx, basis, kind);
        }
        return s;
    }
    case CALC_MIN:
    case CALC_MAX: {
        double r = css_calc_eval(c->kids[0], ctx, basis, kind);
        for (uint32_t k = 1; k < c->n; k++) {
            double v = css_calc_eval(c->kids[k], ctx, basis, kind);
            r = c->op == CALC_MIN ? (v < r ? v : r) : (v > r ? v : r);
        }
        return r;
    }
    case CALC_CLAMP: {
        double lo = css_calc_eval(c->kids[0], ctx, basis, kind);
        double v = css_calc_eval(c->kids[1], ctx, basis, kind);
        double hi = css_calc_eval(c->kids[2], ctx, basis, kind);
        v = v > hi ? hi : v;
        return v < lo ? lo : v;
    }
    }
    return 0;
}

// Copies c with every length leaf turned into px (font/viewport units resolved).
static css_calc* calc_absolutize(arena* mem, const css_calc* c, const css_len_ctx* ctx) {
    css_calc* o = (css_calc*) arena_alloc(mem, sizeof(css_calc));
    if (o == NULL) {
        return NULL;
    }
    *o = *c;
    if (c->op == CALC_LEAF) {
        if (c->kind == 1) {
            o->num = css_unit_to_px((float) c->num, c->unit, ctx);
            o->unit = U_PX;
        }
        return o;
    }
    o->kids = (css_calc**) arena_alloc(mem, sizeof(css_calc*) * c->n);
    if (o->kids == NULL) {
        return NULL;
    }
    for (uint32_t k = 0; k < c->n; k++) {
        o->kids[k] = calc_absolutize(mem, c->kids[k], ctx);
        if (o->kids[k] == NULL) {
            return NULL;
        }
    }
    return o;
}

static bool parse_math(arena* mem, const css_tokens* ts, uint32_t i, bool percent_ok, int want, css_calc** out,
                       bool* saw_percent) {
    calc_parser cp = {mem, ts, percent_ok, false, 0};
    int type;
    css_calc* c = parse_value(&cp, i, css_next(ts, i), &type);
    if (c == NULL || type != want) {
        return false;
    }
    *out = c;
    if (saw_percent != NULL) {
        *saw_percent = cp.saw_percent;
    }
    return true;
}

// ---- lengths, numbers ----

bool css_parse_length(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, unsigned flags, css_value* out) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (i >= end || css_next(ts, i) != end) {
        return false;
    }
    const css_token* t = &ts->t[i];
    css_value v = {0};
    v.type = CV_LEN;
    v.unit = U_PX;
    if (t->type == CT_DIMENSION && (flags & CSS_LP_LENGTH)) {
        int u = length_unit(t);
        if (u < 0) {
            return false;
        }
        v.unit = (uint8_t) u;
        v.num = (float) t->num;
    } else if (t->type == CT_PERCENT && (flags & CSS_LP_PERCENT)) {
        v.pct = (float) t->num;
    } else if (t->type == CT_NUMBER && (flags & CSS_LP_LENGTH)
               && ((t->num == 0 && (flags & CSS_LP_UNITLESS_ZERO)) || (flags & CSS_LP_QUIRKY))) {
        v.num = (float) t->num;
    } else if (is_math_function(t)) {
        css_calc* c;
        if (!parse_math(mem, ts, i, (flags & CSS_LP_PERCENT) != 0, T_LENGTH, &c, NULL)) {
            return false;
        }
        v.type = CV_CALC;
        v.u.p = c;
        *out = v;
        return true;
    } else {
        return false;
    }
    if (!(flags & CSS_LP_NEGATIVE) && (v.num < 0 || v.pct < 0)) {
        return false;
    }
    *out = v;
    return true;
}

bool css_parse_number(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, bool negative, css_value* out) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (i >= end || css_next(ts, i) != end) {
        return false;
    }
    const css_token* t = &ts->t[i];
    double v;
    if (t->type == CT_NUMBER) {
        v = t->num;
        if (!negative && v < 0) {
            return false;
        }
    } else if (is_math_function(t)) {
        css_calc* c;
        if (!parse_math(mem, ts, i, false, T_NUMBER, &c, NULL)) {
            return false;
        }
        css_len_ctx none = {16, 16, 16, 16, 0, 0};
        v = css_calc_eval(c, &none, 0, NULL);
        if (!negative && v < 0) {
            v = 0;  // math functions clamp to the allowed range
        }
    } else {
        return false;
    }
    out->type = CV_NUM;
    out->num = (float) v;
    return true;
}

bool css_parse_integer(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (i >= end || css_next(ts, i) != end) {
        return false;
    }
    const css_token* t = &ts->t[i];
    if (t->type == CT_NUMBER && (t->flags & CTF_INTEGER)) {
        out->type = CV_INT;
        out->num = (float) t->num;
        return true;
    }
    if (is_math_function(t)) {
        css_value v;
        if (!css_parse_number(mem, ts, i, end, true, &v)) {
            return false;
        }
        out->type = CV_INT;
        out->num = (float) round_half_up(v.num);
        return true;
    }
    return false;
}

bool css_compute_length(arena* mem, const css_value* in, const css_len_ctx* ctx, css_value* out) {
    *out = *in;
    if (in->type == CV_LEN) {
        out->num = css_unit_to_px(in->num, in->unit, ctx);
        out->unit = U_PX;
        return true;
    }
    if (in->type == CV_CALC) {
        lin l;
        if (calc_linear((const css_calc*) in->u.p, ctx, &l)) {
            out->type = CV_LEN;
            out->unit = U_PX;
            out->num = (float) l.px;
            out->pct = (float) l.pct;
            return true;
        }
        css_calc* c = calc_absolutize(mem, (const css_calc*) in->u.p, ctx);
        if (c == NULL) {
            return false;
        }
        out->u.p = c;
        return true;
    }
    return true;
}

// ---- colors ----

typedef struct {
    char name[20];
    uint32_t rgb;
} system_color;

// CSS Color 4 system colors (light scheme), as Chromium paints them, and
// the deprecated ones mapped per CSS Color 4 6.2.1.
static const system_color g_system_colors[] = {
    {"accentcolor", 0x0075ff},      {"accentcolortext", 0xffffff}, {"activeborder", 0x767676},
    {"activecaption", 0xffffff},    {"activetext", 0xff0000},      {"appworkspace", 0xffffff},
    {"background", 0xffffff},       {"buttonborder", 0x767676},    {"buttonface", 0xefefef},
    {"buttonhighlight", 0x767676},  {"buttonshadow", 0x767676},    {"buttontext", 0x000000},
    {"canvas", 0xffffff},           {"canvastext", 0x000000},      {"captiontext", 0x000000},
    {"field", 0xffffff},            {"fieldtext", 0x000000},       {"graytext", 0x6d6d6d},
    {"highlight", 0xb5d5ff},        {"highlighttext", 0x000000},   {"inactiveborder", 0x767676},
    {"inactivecaption", 0xffffff},  {"inactivecaptiontext", 0x6d6d6d}, {"infobackground", 0xffffff},
    {"infotext", 0x000000},         {"linktext", 0x0066cc},        {"mark", 0xffff00},
    {"marktext", 0x000000},         {"menu", 0xffffff},            {"menutext", 0x000000},
    {"scrollbar", 0xffffff},        {"selecteditem", 0x0075ff},    {"selecteditemtext", 0xffffff},
    {"threeddarkshadow", 0x767676}, {"threedface", 0xf0f0f0},      {"threedhighlight", 0x767676},
    {"threedlightshadow", 0x767676}, {"threedshadow", 0x767676},   {"visitedtext", 0x551a8b},
    {"window", 0xffffff},           {"windowframe", 0x767676},     {"windowtext", 0x000000},
};

bool css_named_color(const char* s, uint32_t len, uint32_t* rgb) {
    int lo = 0;
    int hi = CSS_NAMED_COLOR_COUNT - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        const char* name = g_css_color_names[mid];
        // Compare s (case-insensitively) with the lowercase name.
        int cmp = 0;
        uint32_t k = 0;
        for (;; k++) {
            uint8_t a = k < len ? (uint8_t) s[k] : 0;
            if (a >= 'A' && a <= 'Z') {
                a = (uint8_t) (a + 32);
            }
            uint8_t b = (uint8_t) name[k];
            if (a != b || a == 0) {
                cmp = (int) a - (int) b;
                break;
            }
        }
        if (cmp == 0) {
            *rgb = g_css_color_rgb[mid];
            return true;
        }
        if (cmp < 0) {
            hi = mid - 1;
        } else {
            lo = mid + 1;
        }
    }
    for (uint32_t k = 0; k < sizeof(g_system_colors) / sizeof(g_system_colors[0]); k++) {
        if (css_ieq(s, len, g_system_colors[k].name)) {
            *rgb = g_system_colors[k].rgb;
            return true;
        }
    }
    return false;
}

static uint32_t pack(double r, double g, double b) {
    uint32_t R = (uint32_t) clampd(round_half_up(r), 0, 255);
    uint32_t G = (uint32_t) clampd(round_half_up(g), 0, 255);
    uint32_t B = (uint32_t) clampd(round_half_up(b), 0, 255);
    return (R << 16) | (G << 8) | B;
}

static double hue_to_rgb(double m1, double m2, double h) {
    if (h < 0) {
        h += 1;
    }
    if (h > 1) {
        h -= 1;
    }
    if (h * 6 < 1) {
        return m1 + (m2 - m1) * h * 6;
    }
    if (h * 2 < 1) {
        return m2;
    }
    if (h * 3 < 2) {
        return m1 + (m2 - m1) * (2.0 / 3 - h) * 6;
    }
    return m1;
}

static void hsl_to_rgb(double h, double s, double l, double* r, double* g, double* b) {
    h = h - 360.0 * (double) (int64_t) (h / 360.0);
    if (h < 0) {
        h += 360;
    }
    h /= 360;
    s = clampd(s, 0, 1);
    l = clampd(l, 0, 1);
    double m2 = l <= 0.5 ? l * (s + 1) : l + s - l * s;
    double m1 = l * 2 - m2;
    *r = hue_to_rgb(m1, m2, h + 1.0 / 3) * 255;
    *g = hue_to_rgb(m1, m2, h) * 255;
    *b = hue_to_rgb(m1, m2, h - 1.0 / 3) * 255;
}

static double pow_(double b, double e) {
    // b > 0; exp(e * ln b) by series - only used for sRGB gamma.
    if (b <= 0) {
        return 0;
    }
    int k = 0;
    while (b > 2) {
        b /= 2.718281828459045;
        k++;
    }
    while (b < 0.5) {
        b *= 2.718281828459045;
        k--;
    }
    double t = (b - 1) / (b + 1);
    double t2 = t * t;
    double ln = 0;
    double term = t;
    for (int n = 1; n < 60; n += 2) {
        ln += term / n;
        term *= t2;
    }
    ln = 2 * ln + k;
    double x = e * ln;
    double sum = 1;
    double p = 1;
    for (int n = 1; n < 60; n++) {
        p *= x / n;
        sum += p;
    }
    return sum;
}

static double linear_to_srgb(double c) {
    double a = c < 0 ? -c : c;
    double v = a <= 0.0031308 ? 12.92 * a : 1.055 * pow_(a, 1 / 2.4) - 0.055;
    return c < 0 ? -v : v;
}

// OKLab -> sRGB (0..255, clipped).
static void oklab_to_rgb(double L, double a, double b, double* r, double* g, double* bl) {
    double l_ = L + 0.3963377773761749 * a + 0.2158037573099136 * b;
    double m_ = L - 0.1055613458156586 * a - 0.0638541728258133 * b;
    double s_ = L - 0.0894841775298119 * a - 1.2914855480194092 * b;
    double l = l_ * l_ * l_;
    double m = m_ * m_ * m_;
    double s = s_ * s_ * s_;
    double R = 4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s;
    double G = -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s;
    double B = -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s;
    *r = clampd(linear_to_srgb(R), 0, 1) * 255;
    *g = clampd(linear_to_srgb(G), 0, 1) * 255;
    *bl = clampd(linear_to_srgb(B), 0, 1) * 255;
}

static double srgb_to_linear(double c) {
    double a = c < 0 ? -c : c;
    double v = a <= 0.04045 ? a / 12.92 : pow_((a + 0.055) / 1.055, 2.4);
    return c < 0 ? -v : v;
}

// XYZ (D65) -> sRGB (0..255, clipped).
static void xyz65_to_rgb(double X, double Y, double Z, double* r, double* g, double* bl) {
    double R = 3.2409699419045226 * X - 1.537383177570094 * Y - 0.4986107602930034 * Z;
    double G = -0.9692436362808796 * X + 1.8759675015077202 * Y + 0.04155505740717559 * Z;
    double B = 0.05563007969699366 * X - 0.20397695888897652 * Y + 1.0569715142428786 * Z;
    *r = clampd(linear_to_srgb(R), 0, 1) * 255;
    *g = clampd(linear_to_srgb(G), 0, 1) * 255;
    *bl = clampd(linear_to_srgb(B), 0, 1) * 255;
}

// XYZ (D50) -> sRGB, through the Bradford D50 -> D65 adaptation.
static void xyz50_to_rgb(double x, double y, double z, double* r, double* g, double* bl) {
    double X = 0.9554734527042182 * x - 0.023098536874261423 * y + 0.0632593086610217 * z;
    double Y = -0.028369706963208136 * x + 1.0099954580058226 * y + 0.021041398966943008 * z;
    double Z = 0.012314001688319899 * x - 0.020507696433477912 * y + 1.3303659366080753 * z;
    xyz65_to_rgb(X, Y, Z, r, g, bl);
}

// CIE Lab (D50) -> sRGB.
static void lab_to_rgb(double L, double a, double b, double* r, double* g, double* bl) {
    double fy = (L + 16) / 116;
    double fx = fy + a / 500;
    double fz = fy - b / 200;
    double e = 216.0 / 24389;
    double k = 24389.0 / 27;
    double x = fx * fx * fx > e ? fx * fx * fx : (116 * fx - 16) / k;
    double y = L > k * e ? fy * fy * fy : L / k;
    double z = fz * fz * fz > e ? fz * fz * fz : (116 * fz - 16) / k;
    xyz50_to_rgb(x * 0.3457 / 0.3585, y, z * (1 - 0.3457 - 0.3585) / 0.3585, r, g, bl);
}

// The transfer functions of color()'s RGB spaces (encoded -> linear),
// signed so out-of-range components extend the curve.
static double a98_to_linear(double c) {
    double a = c < 0 ? -c : c;
    double v = pow_(a, 563.0 / 256);
    return c < 0 ? -v : v;
}

static double prophoto_to_linear(double c) {
    double a = c < 0 ? -c : c;
    double v = a <= 16.0 / 512 ? a / 16 : pow_(a, 1.8);
    return c < 0 ? -v : v;
}

static double rec2020_to_linear(double c) {
    double al = 1.09929682680944;
    double be = 0.018053968510807;
    double a = c < 0 ? -c : c;
    double v = a < be * 4.5 ? a / 4.5 : pow_((a + al - 1) / al, 1 / 0.45);
    return c < 0 ? -v : v;
}

// color(<space> c1 c2 c3) -> sRGB. False for an unknown space.
static bool predefined_to_rgb(const char* s, uint32_t n, const double c[3], double* r, double* g, double* b) {
    double l[3];
    double X, Y, Z;
    if (css_ieq(s, n, "srgb") || css_ieq(s, n, "srgb-linear")) {
        bool lin = n == 11;
        for (int k = 0; k < 3; k++) {
            l[k] = lin ? c[k] : srgb_to_linear(c[k]);
        }
        *r = clampd(linear_to_srgb(l[0]), 0, 1) * 255;
        *g = clampd(linear_to_srgb(l[1]), 0, 1) * 255;
        *b = clampd(linear_to_srgb(l[2]), 0, 1) * 255;
        return true;
    }
    if (css_ieq(s, n, "xyz") || css_ieq(s, n, "xyz-d65")) {
        xyz65_to_rgb(c[0], c[1], c[2], r, g, b);
        return true;
    }
    if (css_ieq(s, n, "xyz-d50")) {
        xyz50_to_rgb(c[0], c[1], c[2], r, g, b);
        return true;
    }
    if (css_ieq(s, n, "display-p3")) {
        for (int k = 0; k < 3; k++) {
            l[k] = srgb_to_linear(c[k]);
        }
        X = 0.4865709486482162 * l[0] + 0.26566769316909306 * l[1] + 0.1982172852343625 * l[2];
        Y = 0.2289745640697488 * l[0] + 0.6917385218365064 * l[1] + 0.079286914093745 * l[2];
        Z = 0.04511338185890264 * l[1] + 1.043944368900976 * l[2];
        xyz65_to_rgb(X, Y, Z, r, g, b);
        return true;
    }
    if (css_ieq(s, n, "a98-rgb")) {
        for (int k = 0; k < 3; k++) {
            l[k] = a98_to_linear(c[k]);
        }
        X = 0.5766690429101305 * l[0] + 0.1855582379065463 * l[1] + 0.1882286462349947 * l[2];
        Y = 0.29734497525053605 * l[0] + 0.6273635662554661 * l[1] + 0.0752914584939978 * l[2];
        Z = 0.02703136138641234 * l[0] + 0.07068885253582723 * l[1] + 0.9913375368376388 * l[2];
        xyz65_to_rgb(X, Y, Z, r, g, b);
        return true;
    }
    if (css_ieq(s, n, "prophoto-rgb")) {
        for (int k = 0; k < 3; k++) {
            l[k] = prophoto_to_linear(c[k]);
        }
        X = 0.7977604896723027 * l[0] + 0.13518583717574031 * l[1] + 0.0313493495815248 * l[2];
        Y = 0.2880711282292934 * l[0] + 0.7118432178101014 * l[1] + 0.00008565396060525902 * l[2];
        Z = 0.8251046025104601 * l[2];
        xyz50_to_rgb(X, Y, Z, r, g, b);
        return true;
    }
    if (css_ieq(s, n, "rec2020")) {
        for (int k = 0; k < 3; k++) {
            l[k] = rec2020_to_linear(c[k]);
        }
        X = 0.6369580483012914 * l[0] + 0.14461690358620832 * l[1] + 0.1688809751641721 * l[2];
        Y = 0.2627002120112671 * l[0] + 0.6779980715188708 * l[1] + 0.05930171646986196 * l[2];
        Z = 0.028072693049087428 * l[1] + 1.060985057710791 * l[2];
        xyz65_to_rgb(X, Y, Z, r, g, b);
        return true;
    }
    return false;
}

static double deg_to_rad(double d) {
    return d * 3.141592653589793 / 180;
}

static double sin_(double x) {
    // Range-reduce to [-pi, pi], then Taylor.
    double twopi = 6.283185307179586;
    x = x - twopi * (double) (int64_t) (x / twopi);
    if (x > 3.141592653589793) {
        x -= twopi;
    } else if (x < -3.141592653589793) {
        x += twopi;
    }
    double t = x;
    double s = x;
    for (int n = 1; n < 12; n++) {
        t *= -x * x / ((2 * n) * (2 * n + 1));
        s += t;
    }
    return s;
}

static double cos_(double x) {
    return sin_(x + 1.5707963267948966);
}

// The arguments of a color function: up to 3 components and an alpha.
typedef struct {
    double v[4];
    uint8_t kind[4];  // 0 number, 1 percentage, 2 angle, 3 none
    uint32_t count;
    bool alpha;
    bool commas;
} color_args;

static bool color_arg(const css_tokens* ts, uint32_t i, uint32_t end, arena* mem, double* v, uint8_t* kind) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (i >= end || css_next(ts, i) != end) {
        return false;
    }
    const css_token* t = &ts->t[i];
    if (t->type == CT_NUMBER) {
        *v = t->num;
        *kind = 0;
        return true;
    }
    if (t->type == CT_PERCENT) {
        *v = t->num;
        *kind = 1;
        return true;
    }
    if (css_is_ident(t, "none")) {
        *v = 0;
        *kind = 3;
        return true;
    }
    if (angle_deg(t, v)) {
        *kind = 2;
        return true;
    }
    if (is_math_function(t)) {
        css_calc* c;
        bool pct = false;
        if (parse_math(mem, ts, i, true, T_NUMBER, &c, &pct)) {
            css_len_ctx none = {16, 16, 16, 16, 0, 0};
            *v = css_calc_eval(c, &none, 0, NULL);
            *kind = 0;
            return true;
        }
        if (parse_math(mem, ts, i, true, T_LENGTH, &c, &pct) && pct) {
            // A pure percentage expression (calc(50%)).
            css_len_ctx none = {16, 16, 16, 16, 0, 0};
            *v = css_calc_eval(c, &none, 100, NULL);
            *kind = 1;
            return true;
        }
    }
    return false;
}

static bool split_color_args(const css_tokens* ts, uint32_t i, uint32_t end, arena* mem, color_args* a) {
    a->count = 0;
    a->alpha = false;
    a->commas = false;
    // Comma syntax?
    for (uint32_t k = i; k < end; k = css_next(ts, k)) {
        if (ts->t[k].type == CT_COMMA) {
            a->commas = true;
        }
    }
    uint32_t start = i;
    if (a->commas) {
        for (uint32_t k = i; k <= end; k = k < end ? css_next(ts, k) : end + 1) {
            if (k == end || ts->t[k].type == CT_COMMA) {
                if (a->count == 4 || !color_arg(ts, start, k, mem, &a->v[a->count], &a->kind[a->count])
                    || a->kind[a->count] == 3) {
                    return false;
                }
                a->count++;
                start = k + 1;
            }
        }
        if (a->count == 4) {
            a->alpha = true;
            a->count = 3;
        }
        return a->count == 3;
    }
    // Space syntax: three components, then optionally "/ alpha".
    uint32_t k = css_skip_ws(ts, i, end);
    while (k < end) {
        const css_token* t = &ts->t[k];
        if (css_is_delim(t, '/')) {
            if (a->count != 3 || a->alpha) {
                return false;
            }
            uint32_t s = css_skip_ws(ts, k + 1, end);
            if (s >= end || !color_arg(ts, s, css_next(ts, s), mem, &a->v[3], &a->kind[3])) {
                return false;
            }
            a->alpha = true;
            k = css_skip_ws(ts, css_next(ts, s), end);
            continue;
        }
        if (a->count == 3 || a->alpha) {
            return false;
        }
        uint32_t next = css_next(ts, k);
        if (!color_arg(ts, k, next, mem, &a->v[a->count], &a->kind[a->count])) {
            return false;
        }
        a->count++;
        k = css_skip_ws(ts, next, end);
    }
    return a->count == 3;
}

static double alpha_of(const color_args* a) {
    if (!a->alpha || a->kind[3] == 3) {
        return a->kind[3] == 3 && a->alpha ? 0 : 1;
    }
    return clampd(a->kind[3] == 1 ? a->v[3] / 100 : a->v[3], 0, 1);
}

static bool parse_color_function(arena* mem, const css_tokens* ts, uint32_t i, css_value* out) {
    const css_token* f = &ts->t[i];
    color_args a;
    bool predefined = css_ieq(f->s, f->len, "color");
    uint32_t space = css_skip_ws(ts, i + 1, f->end);
    if (predefined && (space >= f->end || ts->t[space].type != CT_IDENT)) {
        return false;
    }
    if (!split_color_args(ts, predefined ? space + 1 : i + 1, f->end, mem, &a)) {
        return false;
    }
    if (a.alpha && a.kind[3] == 2) {
        return false;
    }
    double r, g, b;
    if (predefined) {
        // color(<space> c1 c2 c3 [/ alpha]): numbers or percentages (100% = 1).
        double c[3];
        if (a.commas) {
            return false;
        }
        for (int k = 0; k < 3; k++) {
            if (a.kind[k] == 2) {
                return false;
            }
            c[k] = a.kind[k] == 1 ? a.v[k] / 100 : a.v[k];
        }
        if (!predefined_to_rgb(ts->t[space].s, ts->t[space].len, c, &r, &g, &b)) {
            return false;
        }
    } else if (css_ieq(f->s, f->len, "rgb") || css_ieq(f->s, f->len, "rgba")) {
        if (a.commas && (a.kind[0] != a.kind[1] || a.kind[1] != a.kind[2])) {
            return false;  // legacy syntax: all numbers or all percentages
        }
        double c[3];
        for (int k = 0; k < 3; k++) {
            if (a.kind[k] == 2) {
                return false;
            }
            c[k] = a.kind[k] == 1 ? a.v[k] * 255 / 100 : a.v[k];
        }
        r = c[0];
        g = c[1];
        b = c[2];
    } else if (css_ieq(f->s, f->len, "hsl") || css_ieq(f->s, f->len, "hsla")) {
        if (a.kind[0] == 1 || (a.commas && (a.kind[1] != 1 || a.kind[2] != 1))) {
            return false;
        }
        hsl_to_rgb(a.v[0], a.v[1] / 100, a.v[2] / 100, &r, &g, &b);
    } else if (css_ieq(f->s, f->len, "hwb")) {
        if (a.commas || a.kind[0] == 1) {
            return false;
        }
        double w = a.v[1] / 100;
        double bk = a.v[2] / 100;
        if (w + bk >= 1) {
            r = g = b = w / (w + bk) * 255;
        } else {
            hsl_to_rgb(a.v[0], 1, 0.5, &r, &g, &b);
            r = r * (1 - w - bk) + w * 255;
            g = g * (1 - w - bk) + w * 255;
            b = b * (1 - w - bk) + w * 255;
        }
    } else if (css_ieq(f->s, f->len, "oklab") || css_ieq(f->s, f->len, "lab")) {
        bool ok = css_ieq(f->s, f->len, "oklab");
        if (a.commas) {
            return false;
        }
        double L = a.kind[0] == 1 ? a.v[0] * (ok ? 0.01 : 1) : a.v[0];
        double A = a.kind[1] == 1 ? a.v[1] * (ok ? 0.004 : 1.25) : a.v[1];
        double B = a.kind[2] == 1 ? a.v[2] * (ok ? 0.004 : 1.25) : a.v[2];
        L = clampd(L, 0, ok ? 1 : 100);  // clamped at parse time
        if (ok) {
            oklab_to_rgb(L, A, B, &r, &g, &b);
        } else {
            lab_to_rgb(L, A, B, &r, &g, &b);
        }
    } else if (css_ieq(f->s, f->len, "oklch") || css_ieq(f->s, f->len, "lch")) {
        bool ok = css_ieq(f->s, f->len, "oklch");
        if (a.commas) {
            return false;
        }
        double L = a.kind[0] == 1 ? a.v[0] * (ok ? 0.01 : 1) : a.v[0];
        double C = a.kind[1] == 1 ? a.v[1] * (ok ? 0.004 : 1.5) : a.v[1];
        double H = deg_to_rad(a.v[2]);
        L = clampd(L, 0, ok ? 1 : 100);  // clamped at parse time
        C = C < 0 ? 0 : C;
        if (ok) {
            oklab_to_rgb(L, C * cos_(H), C * sin_(H), &r, &g, &b);
        } else {
            lab_to_rgb(L, C * cos_(H), C * sin_(H), &r, &g, &b);
        }
    } else {
        return false;
    }
    out->type = CV_COLOR;
    out->kw = 0;
    out->u.rgb = pack(r, g, b);
    out->num = (float) alpha_of(&a);
    return true;
}

static int hexv(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    c = (char) (c | 0x20);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

bool css_parse_color(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (i >= end || css_next(ts, i) != end) {
        return false;
    }
    const css_token* t = &ts->t[i];
    css_value v = {0};
    v.type = CV_COLOR;
    v.num = 1;
    if (t->type == CT_IDENT) {
        if (css_ieq(t->s, t->len, "transparent")) {
            v.num = 0;
        } else if (css_ieq(t->s, t->len, "currentcolor")) {
            v.kw = K_CURRENTCOLOR;
        } else if (!css_named_color(t->s, t->len, &v.u.rgb)) {
            return false;
        }
        *out = v;
        return true;
    }
    if (t->type == CT_HASH) {
        int d[8];
        if (t->len != 3 && t->len != 4 && t->len != 6 && t->len != 8) {
            return false;
        }
        for (uint32_t k = 0; k < t->len; k++) {
            d[k] = hexv(t->s[k]);
            if (d[k] < 0) {
                return false;
            }
        }
        uint32_t c[4];
        if (t->len <= 4) {
            for (uint32_t k = 0; k < t->len; k++) {
                c[k] = (uint32_t) (d[k] * 17);
            }
        } else {
            for (uint32_t k = 0; k < t->len / 2; k++) {
                c[k] = (uint32_t) (d[2 * k] * 16 + d[2 * k + 1]);
            }
        }
        v.u.rgb = (c[0] << 16) | (c[1] << 8) | c[2];
        if (t->len == 4 || t->len == 8) {
            v.num = (float) c[3] / 255.0f;
        }
        *out = v;
        return true;
    }
    if (t->type == CT_FUNCTION) {
        return parse_color_function(mem, ts, i, out);
    }
    return false;
}

// HTML's "rules for parsing a legacy color value".
bool css_parse_legacy_color(const char* s, uint32_t len, uint32_t* rgb) {
    while (len > 0 && (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\f' || *s == '\r')) {
        s++;
        len--;
    }
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\n' || s[len - 1] == '\f'
                       || s[len - 1] == '\r')) {
        len--;
    }
    if (len == 0 || css_ieq(s, len, "transparent")) {
        return false;
    }
    if (css_named_color(s, len, rgb)) {
        // (system colors aren't named colors here, but they'd be invalid
        // anyway as legacy values; accept the 148 named ones.)
        return true;
    }
    if (len == 4 && s[0] == '#' && hexv(s[1]) >= 0 && hexv(s[2]) >= 0 && hexv(s[3]) >= 0) {
        *rgb = (uint32_t) (hexv(s[1]) * 17) << 16 | (uint32_t) (hexv(s[2]) * 17) << 8 | (uint32_t) (hexv(s[3]) * 17);
        return true;
    }
    // A leading '#' goes; then non-hex characters become '0' (code points
    // above U+FFFF "00").
    if (s[0] == '#') {
        s++;
        len--;
    }
    char buf[128];
    uint32_t n = 0;
    for (uint32_t k = 0; k < len && n < 128; k++) {
        uint8_t c = (uint8_t) s[k];
        if (c >= 0x80) {
            // A UTF-8 sequence: 4-byte ones (above U+FFFF) become "00", others "0".
            uint32_t extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
            buf[n++] = '0';
            if (extra == 3 && n < 128) {
                buf[n++] = '0';
            }
            k += extra;
            continue;
        }
        buf[n++] = hexv((char) c) >= 0 ? (char) c : '0';
    }
    const char* h = buf;
    uint32_t hl = n;
    if (hl == 0) {
        h = "000";
        hl = 3;
    }
    char pad[132];
    uint32_t pl = hl;
    for (uint32_t k = 0; k < hl; k++) {
        pad[k] = h[k];
    }
    while (pl == 0 || pl % 3 != 0) {
        pad[pl++] = '0';
    }
    uint32_t comp = pl / 3;
    const char* c0 = pad;
    const char* c1 = pad + comp;
    const char* c2 = pad + 2 * comp;
    uint32_t cl = comp;
    if (cl > 8) {
        c0 += cl - 8;
        c1 += cl - 8;
        c2 += cl - 8;
        cl = 8;
    }
    while (cl > 2 && c0[0] == '0' && c1[0] == '0' && c2[0] == '0') {
        c0++;
        c1++;
        c2++;
        cl--;
    }
    if (cl > 2) {
        cl = 2;
    }
    uint32_t r = 0, g = 0, b = 0;
    for (uint32_t k = 0; k < cl; k++) {
        r = r * 16 + (uint32_t) hexv(c0[k]);
        g = g * 16 + (uint32_t) hexv(c1[k]);
        b = b * 16 + (uint32_t) hexv(c2[k]);
    }
    *rgb = (r << 16) | (g << 8) | b;
    return true;
}

// ---- serialization ----

static void put_s(hbuf* out, const char* s) {
    while (*s) {
        hbuf_putc(out, (uint8_t) *s++);
    }
}

static void put_u(hbuf* out, uint64_t v) {
    char tmp[24];
    int i = 23;
    tmp[i] = 0;
    do {
        tmp[--i] = (char) ('0' + v % 10);
        v /= 10;
    } while (v);
    put_s(out, tmp + i);
}

// Up to 6 significant digits, no exponent, trailing zeros trimmed.
void css_fmt_number(hbuf* out, double v) {
    if (v != v) {
        put_s(out, "0");
        return;
    }
    if (v < 0) {
        hbuf_putc(out, '-');
        v = -v;
    }
    if (v >= 1e15) {
        put_u(out, (uint64_t) 1e15);
        return;
    }
    // Scale so the value has 6 significant digits as an integer.
    int digits_before = 1;
    for (double t = v; t >= 10; t /= 10) {
        digits_before++;
    }
    int frac = 6 - digits_before;
    if (frac < 0) {
        frac = 0;
    }
    double scale = 1;
    for (int k = 0; k < frac; k++) {
        scale *= 10;
    }
    uint64_t q = (uint64_t) (v * scale + 0.5);
    uint64_t ip = q / (uint64_t) scale;
    uint64_t fp = q % (uint64_t) scale;
    put_u(out, ip);
    if (fp != 0) {
        char f[8];
        int fl = frac;
        for (int k = frac - 1; k >= 0; k--) {
            f[k] = (char) ('0' + fp % 10);
            fp /= 10;
        }
        while (fl > 0 && f[fl - 1] == '0') {
            fl--;
        }
        hbuf_putc(out, '.');
        for (int k = 0; k < fl; k++) {
            hbuf_putc(out, (uint8_t) f[k]);
        }
    }
    if (out->len >= 2 && out->p[out->len - 1] == '0' && out->p[out->len - 2] == '-') {
        out->len -= 2;  // "-0"
        hbuf_putc(out, '0');
    }
}

void css_fmt_color(hbuf* out, uint32_t rgb, float alpha) {
    put_s(out, alpha >= 1 ? "rgb(" : "rgba(");
    put_u(out, (rgb >> 16) & 255);
    put_s(out, ", ");
    put_u(out, (rgb >> 8) & 255);
    put_s(out, ", ");
    put_u(out, rgb & 255);
    if (alpha < 1) {
        // The shortest of 2 or 3 decimals that survives a round trip
        // through 8 bits (CSS Color 4 15.2).
        uint32_t a8 = (uint32_t) (alpha * 255 + 0.5f);
        double a2 = (double) (uint32_t) (alpha * 100 + 0.5f) / 100;
        double a = (uint32_t) (a2 * 255 + 0.5) == a8 ? a2 : (double) (uint32_t) (alpha * 1000 + 0.5f) / 1000;
        put_s(out, ", ");
        css_fmt_number(out, a);
    }
    put_s(out, ")");
}

// ---- math for painting (no libm here) ----

double css_sqrt(double x) {
    if (!(x > 0)) {
        return 0;
    }
    uint64_t bits;
    __builtin_memcpy(&bits, &x, 8);
    bits = (bits >> 1) + (1023ull << 51);  // halves the exponent: within 6% of the root
    double y;
    __builtin_memcpy(&y, &bits, 8);
    for (int k = 0; k < 5; k++) {
        y = 0.5 * (y + x / y);
    }
    return y;
}

static double ln_(double x) {
    // x = m * 2^e with m in [0.75, 1.5): ln m by the atanh series.
    uint64_t bits;
    __builtin_memcpy(&bits, &x, 8);
    int e = (int) ((bits >> 52) & 0x7FF) - 1023;
    bits = (bits & 0x000FFFFFFFFFFFFFull) | (1023ull << 52);
    double m;
    __builtin_memcpy(&m, &bits, 8);
    if (m > 1.5) {
        m *= 0.5;
        e++;
    }
    double t = (m - 1) / (m + 1), t2 = t * t, sum = 0, term = t;
    for (int n = 1; n < 40; n += 2) {
        sum += term / n;
        term *= t2;
    }
    return 2 * sum + e * 0.6931471805599453;
}

static double exp_(double x) {
    if (x < -700) {
        return 0;
    }
    if (x > 700) {
        x = 700;
    }
    // e^x = 2^k * e^r, |r| <= ln2 / 2.
    double kf = x / 0.6931471805599453;
    int64_t k = (int64_t) (kf < 0 ? kf - 0.5 : kf + 0.5);
    double r = x - (double) k * 0.6931471805599453, sum = 1, term = 1;
    for (int n = 1; n < 20; n++) {
        term *= r / n;
        sum += term;
    }
    uint64_t bits = (uint64_t) (k + 1023) << 52;
    double scale;
    __builtin_memcpy(&scale, &bits, 8);
    return sum * scale;
}

double css_log(double x) {
    return x > 0 ? ln_(x) : -1e300;
}

double css_pow(double b, double e) {
    if (b <= 0) {
        return e == 0 ? 1 : 0;
    }
    return exp_(e * ln_(b));
}

double css_sin(double x) {
    return sin_(x);
}

double css_cos(double x) {
    return cos_(x);
}

// atan for |x| <= 1: reduced below tan(pi/12) by
// atan x = pi/6 + atan((x sqrt3 - 1) / (x + sqrt3)), then the series.
static double atan01(double x) {
    double base = 0;
    if (x > 0.2679491924311227) {
        x = (x * 1.7320508075688772 - 1) / (x + 1.7320508075688772);
        base = 0.5235987755982988;
    }
    double x2 = x * x, term = x, sum = 0;
    for (int n = 1; n < 30; n += 2) {
        sum += term / n;
        term *= -x2;
    }
    return base + sum;
}

double css_atan2(double y, double x) {
    double ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
    if (ax == 0 && ay == 0) {
        return 0;
    }
    double a = ay <= ax ? atan01(ay / ax) : 1.5707963267948966 - atan01(ax / ay);
    if (x < 0) {
        a = 3.141592653589793 - a;
    }
    return y < 0 ? -a : a;
}
