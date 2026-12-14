// transform, transform-origin, filter: see transform.h.

#include "transform.h"

// Fixed-size arrays, not pointers: a pointer table would need relocation
// in the ASLR'd, unrelocated ring3 image.
static const char g_tf_names[CSS_TF_COUNT][12] = {
    "",           "matrix",  "matrix3d", "translate", "translatex", "translatey", "translatez",
    "translate3d", "scale",  "scalex",   "scaley",    "scalez",     "scale3d",    "rotate",
    "rotatex",    "rotatey", "rotatez",  "rotate3d",  "skew",       "skewx",      "skewy",
    "perspective"};
// As getComputedStyle spells them (the specified form, with percentages).
static const char g_tf_spelled[CSS_TF_COUNT][12] = {
    "",           "matrix",  "matrix3d", "translate", "translateX", "translateY", "translateZ",
    "translate3d", "scale",  "scaleX",   "scaleY",    "scaleZ",     "scale3d",    "rotate",
    "rotateX",    "rotateY", "rotateZ",  "rotate3d",  "skew",       "skewX",      "skewY",
    "perspective"};
static const char g_ff_names[CSS_FF_COUNT][12] = {
    "", "blur", "brightness", "contrast", "drop-shadow", "grayscale", "hue-rotate", "invert", "opacity",
    "saturate", "sepia", "url"};

// Argument kinds: L length-percentage, Z length, N number, S number or
// percentage (scale), A angle (or 0).
// Per function: the kinds of its arguments, the number required.
static const struct {
    char kinds[17];
    uint8_t min;
} g_tf_args[CSS_TF_COUNT] = {
    {"", 0},           {"NNNNNN", 6},     {"NNNNNNNNNNNNNNNN", 16}, {"LL", 1}, {"L", 1}, {"L", 1}, {"Z", 1},
    {"LLZ", 3},        {"SS", 1},         {"S", 1},                 {"S", 1},  {"S", 1}, {"SSS", 3}, {"A", 1},
    {"A", 1},          {"A", 1},          {"A", 1},                 {"NNNA", 4}, {"AA", 1}, {"A", 1}, {"A", 1},
    {"Z", 1}};

static void put_s(hbuf* out, const char* s) {
    uint32_t n = 0;
    while (s[n]) {
        n++;
    }
    hbuf_push(out, s, n);
}

static uint32_t trim(const css_tokens* ts, uint32_t i, uint32_t end) {
    while (end > i && ts->t[end - 1].type == CT_WS) {
        end--;
    }
    return end;
}

static int lookup(const char (*names)[12], int count, const css_token* t) {
    for (int k = 1; k < count; k++) {
        if (css_ieq(t->s, t->len, names[k])) {
            return k;
        }
    }
    return 0;
}

static bool parse_angle(const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    i = css_skip_ws(ts, i, end);
    end = trim(ts, i, end);
    if (i >= end || css_next(ts, i) != end) {
        return false;
    }
    const css_token* t = &ts->t[i];
    double deg;
    if (t->type == CT_NUMBER && t->num == 0) {
        deg = 0;
    } else if (t->type != CT_DIMENSION) {
        return false;
    } else if (css_ieq(t->u, t->ulen, "deg")) {
        deg = t->num;
    } else if (css_ieq(t->u, t->ulen, "rad")) {
        deg = t->num * 57.29577951308232;
    } else if (css_ieq(t->u, t->ulen, "grad")) {
        deg = t->num * 0.9;
    } else if (css_ieq(t->u, t->ulen, "turn")) {
        deg = t->num * 360;
    } else {
        return false;
    }
    *out = (css_value){0};
    out->type = CV_NUM;
    out->num = (float) deg;
    return true;
}

// A number, or a percentage as a fraction when pct_ok.
static bool parse_amount(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, bool pct_ok, bool negative,
                         css_value* out) {
    uint32_t a = css_skip_ws(ts, i, end);
    uint32_t e = trim(ts, a, end);
    if (pct_ok && a < e && css_next(ts, a) == e && ts->t[a].type == CT_PERCENT) {
        if (!negative && ts->t[a].num < 0) {
            return false;
        }
        *out = (css_value){0};
        out->type = CV_NUM;
        out->num = (float) (ts->t[a].num / 100);
        return true;
    }
    return css_parse_number(mem, ts, i, end, negative, out);
}

static bool parse_tfn(arena* mem, const css_tokens* ts, uint32_t f, css_tfn* out) {
    const css_token* t = &ts->t[f];
    int fn = lookup(g_tf_names, CSS_TF_COUNT, t);
    if (fn == 0) {
        return false;
    }
    out->fn = (uint8_t) fn;
    out->n = 0;
    const char* kinds = g_tf_args[fn].kinds;
    uint32_t i = f + 1, end = t->end;
    if (css_skip_ws(ts, i, end) >= end) {
        return false;  // no arguments
    }
    while (i < end) {
        uint32_t e = i;
        while (e < end && ts->t[e].type != CT_COMMA) {
            e = css_next(ts, e);
        }
        if (kinds[out->n] == 0) {
            return false;  // too many
        }
        css_value* a = &out->a[out->n];
        char k = kinds[out->n];
        bool ok;
        if (k == 'L' || k == 'Z') {
            unsigned flags = CSS_LP_LENGTH | CSS_LP_NEGATIVE | CSS_LP_UNITLESS_ZERO | (k == 'L' ? CSS_LP_PERCENT : 0);
            if (fn == CSS_TF_PERSPECTIVE) {
                uint32_t a0 = css_skip_ws(ts, i, e);
                if (a0 < e && css_next(ts, a0) == trim(ts, a0, e) && css_is_ident(&ts->t[a0], "none")) {
                    *a = (css_value){0};
                    a->type = CV_KW;
                    a->kw = K_NONE;
                    ok = true;
                } else {
                    ok = css_parse_length(mem, ts, i, e, flags & ~(unsigned) CSS_LP_NEGATIVE, a);
                }
            } else {
                ok = css_parse_length(mem, ts, i, e, flags, a);
            }
        } else if (k == 'A') {
            ok = parse_angle(ts, i, e, a);
        } else {
            ok = parse_amount(mem, ts, i, e, k == 'S', true, a);
        }
        if (!ok) {
            return false;
        }
        out->n++;
        i = e < end ? e + 1 : e;
        if (e < end && css_skip_ws(ts, i, end) >= end) {
            return false;  // a trailing comma
        }
    }
    return out->n >= g_tf_args[fn].min;
}

bool css_parse_transform(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    i = css_skip_ws(ts, i, end);
    end = trim(ts, i, end);
    if (i < end && css_next(ts, i) == end && css_is_ident(&ts->t[i], "none")) {
        *out = (css_value){0};
        out->type = CV_KW;
        out->kw = K_NONE;
        return true;
    }
    uint32_t n = 0;
    for (uint32_t k = i; k < end; k = css_skip_ws(ts, css_next(ts, k), end)) {
        if (ts->t[k].type != CT_FUNCTION) {
            return false;
        }
        n++;
    }
    if (n == 0) {
        return false;
    }
    css_tfn* fns = (css_tfn*) arena_alloc(mem, sizeof(css_tfn) * n);
    if (fns == NULL) {
        return false;
    }
    uint32_t k = 0;
    for (uint32_t f = i; f < end; f = css_skip_ws(ts, css_next(ts, f), end)) {
        if (!parse_tfn(mem, ts, f, &fns[k++])) {
            return false;
        }
    }
    *out = (css_value){0};
    out->type = CV_TRANSFORM;
    out->u.p = fns;
    out->n = n;
    return true;
}

// transform-origin: [left|center|right|top|bottom|<lp>] | [left|center|right|<lp>]
// [top|center|bottom|<lp>] <length>? | [[center|left|right] && [center|top|bottom]] <length>?
bool css_parse_transform_origin(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    uint32_t at[4];
    uint32_t n = 0;
    for (uint32_t k = css_skip_ws(ts, i, end); k < end; k = css_skip_ws(ts, css_next(ts, k), end)) {
        if (n == 3) {
            return false;
        }
        at[n++] = k;
    }
    if (n == 0) {
        return false;
    }
    css_value v[3] = {{0}, {0}, {0}};
    int axis[3];  // 0 x, 1 y, 2 either (center), -1 a length
    for (uint32_t k = 0; k < n; k++) {
        const css_token* t = &ts->t[at[k]];
        uint32_t e = css_next(ts, at[k]);
        v[k].type = CV_LEN;
        v[k].unit = U_PX;
        axis[k] = -1;
        if (k < 2 && t->type == CT_IDENT) {
            if (css_ieq(t->s, t->len, "left") || css_ieq(t->s, t->len, "right")) {
                axis[k] = 0;
                v[k].pct = css_ieq(t->s, t->len, "left") ? 0 : 100;
            } else if (css_ieq(t->s, t->len, "top") || css_ieq(t->s, t->len, "bottom")) {
                axis[k] = 1;
                v[k].pct = css_ieq(t->s, t->len, "top") ? 0 : 100;
            } else if (css_ieq(t->s, t->len, "center")) {
                axis[k] = 2;
                v[k].pct = 50;
            } else {
                return false;
            }
            continue;
        }
        unsigned flags = CSS_LP_LENGTH | CSS_LP_NEGATIVE | CSS_LP_UNITLESS_ZERO | (k < 2 ? CSS_LP_PERCENT : 0);
        if (!css_parse_length(mem, ts, at[k], e, flags, &v[k])) {
            return false;
        }
    }
    css_value* r = (css_value*) arena_alloc(mem, sizeof(css_value) * 3);
    if (r == NULL) {
        return false;
    }
    r[0] = r[1] = (css_value){0};
    r[0].type = r[1].type = r[2].type = CV_LEN;
    r[0].unit = r[1].unit = r[2].unit = U_PX;
    r[0].pct = r[1].pct = 50;
    r[2] = (css_value){0};
    r[2].type = CV_LEN;
    r[2].unit = U_PX;
    if (n == 1) {
        if (axis[0] == 1) {
            r[1] = v[0];
        } else {
            r[0] = v[0];
        }
    } else {
        // Two keywords may come in either order; a length fixes its axis.
        int a0 = axis[0], a1 = axis[1];
        bool swap = a0 == 1 || a1 == 0;
        if ((a0 == 1 && a1 == 1) || (a0 == 0 && a1 == 0) || (swap && (a0 == -1 || a1 == -1))) {
            return false;
        }
        r[0] = swap ? v[1] : v[0];
        r[1] = swap ? v[0] : v[1];
        if (n == 3) {
            r[2] = v[2];
        }
    }
    *out = (css_value){0};
    out->type = CV_LIST;
    out->u.p = r;
    out->n = 3;
    return true;
}

static bool parse_ffn(arena* mem, const css_tokens* ts, uint32_t f, css_ffn* out) {
    const css_token* t = &ts->t[f];
    *out = (css_ffn){0};
    if (t->type == CT_URL) {
        out->fn = CSS_FF_URL;
        out->a[0].type = CV_URL;
        out->a[0].u.p = t->s;
        out->a[0].n = t->len;
        return true;
    }
    if (t->type != CT_FUNCTION) {
        return false;
    }
    int fn = lookup(g_ff_names, CSS_FF_COUNT, t);
    if (fn == 0) {
        return false;
    }
    out->fn = (uint8_t) fn;
    uint32_t i = css_skip_ws(ts, f + 1, t->end), end = trim(ts, i, t->end);
    bool empty = i >= end;
    switch (fn) {
    case CSS_FF_URL: {
        if (empty || ts->t[i].type != CT_STRING || css_next(ts, i) != end) {
            return false;
        }
        out->a[0].type = CV_URL;
        out->a[0].u.p = ts->t[i].s;
        out->a[0].n = ts->t[i].len;
        return true;
    }
    case CSS_FF_BLUR:
        out->a[0].type = CV_LEN;
        out->a[0].unit = U_PX;
        return empty || css_parse_length(mem, ts, i, end, CSS_LP_LENGTH | CSS_LP_UNITLESS_ZERO, &out->a[0]);
    case CSS_FF_HUE_ROTATE:
        out->a[0].type = CV_NUM;
        return empty || parse_angle(ts, i, end, &out->a[0]);
    case CSS_FF_DROP_SHADOW: {
        // <color>? && <length>{2,3}
        uint32_t nl = 0;
        bool color = false, color_after = false;
        for (uint32_t k = i; k < end; k = css_skip_ws(ts, css_next(ts, k), end)) {
            uint32_t e = css_next(ts, k);
            css_value tmp;
            // The lengths are together: no length after a color that followed them.
            if (nl < 3 && !color_after
                && css_parse_length(mem, ts, k, e, CSS_LP_LENGTH | CSS_LP_NEGATIVE | CSS_LP_UNITLESS_ZERO, &tmp)) {
                nl++;
                out->a[nl] = tmp;
            } else if (!color && (nl == 0 || nl >= 2) && css_parse_color(mem, ts, k, e, &tmp)) {
                color = true;
                color_after = nl > 0;
                out->a[0] = tmp;
            } else {
                return false;
            }
        }
        if (nl < 2 || (nl == 3 && out->a[3].type == CV_LEN && out->a[3].num < 0)) {
            return false;
        }
        if (nl == 2) {
            out->a[3].type = CV_LEN;
            out->a[3].unit = U_PX;
        }
        return true;
    }
    default:
        out->a[0].type = CV_NUM;
        out->a[0].num = 1;
        if (!empty && !parse_amount(mem, ts, i, end, true, false, &out->a[0])) {
            return false;
        }
        if ((fn == CSS_FF_GRAYSCALE || fn == CSS_FF_INVERT || fn == CSS_FF_OPACITY || fn == CSS_FF_SEPIA)
            && out->a[0].num > 1) {
            out->a[0].num = 1;  // these clamp to 100%
        }
        return true;
    }
}

bool css_parse_filter(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    i = css_skip_ws(ts, i, end);
    end = trim(ts, i, end);
    if (i < end && css_next(ts, i) == end && css_is_ident(&ts->t[i], "none")) {
        *out = (css_value){0};
        out->type = CV_KW;
        out->kw = K_NONE;
        return true;
    }
    uint32_t n = 0;
    for (uint32_t k = i; k < end; k = css_skip_ws(ts, css_next(ts, k), end)) {
        n++;
    }
    if (n == 0) {
        return false;
    }
    css_ffn* fns = (css_ffn*) arena_alloc(mem, sizeof(css_ffn) * n);
    if (fns == NULL) {
        return false;
    }
    uint32_t k = 0;
    for (uint32_t f = i; f < end; f = css_skip_ws(ts, css_next(ts, f), end)) {
        if (!parse_ffn(mem, ts, f, &fns[k++])) {
            return false;
        }
    }
    *out = (css_value){0};
    out->type = CV_FILTER;
    out->u.p = fns;
    out->n = n;
    return true;
}

// ---- computed values ----

static bool compute_len(arena* mem, css_value* v, const css_len_ctx* ctx) {
    if (v->type != CV_LEN && v->type != CV_CALC) {
        return true;
    }
    css_value o;
    if (!css_compute_length(mem, v, ctx, &o)) {
        return false;
    }
    *v = o;
    return true;
}

bool css_compute_transform(arena* mem, const css_value* in, const css_len_ctx* ctx, css_value* out) {
    *out = *in;
    if (in->type != CV_TRANSFORM) {
        return true;
    }
    css_tfn* fns = (css_tfn*) arena_alloc(mem, sizeof(css_tfn) * in->n);
    if (fns == NULL) {
        return false;
    }
    const css_tfn* src = (const css_tfn*) in->u.p;
    for (uint32_t k = 0; k < in->n; k++) {
        fns[k] = src[k];
        for (uint32_t a = 0; a < fns[k].n; a++) {
            if (!compute_len(mem, &fns[k].a[a], ctx)) {
                return false;
            }
        }
    }
    out->u.p = fns;
    return true;
}

bool css_compute_transform_origin(arena* mem, const css_value* in, const css_len_ctx* ctx, css_value* out) {
    *out = *in;
    if (in->type != CV_LIST || in->n != 3) {
        return true;
    }
    css_value* r = (css_value*) arena_alloc(mem, sizeof(css_value) * 3);
    if (r == NULL) {
        return false;
    }
    for (int k = 0; k < 3; k++) {
        r[k] = ((const css_value*) in->u.p)[k];
        if (!compute_len(mem, &r[k], ctx)) {
            return false;
        }
    }
    out->u.p = r;
    return true;
}

bool css_compute_filter(arena* mem, const css_value* in, const css_len_ctx* ctx, css_value* out) {
    *out = *in;
    if (in->type != CV_FILTER) {
        return true;
    }
    css_ffn* fns = (css_ffn*) arena_alloc(mem, sizeof(css_ffn) * in->n);
    if (fns == NULL) {
        return false;
    }
    const css_ffn* src = (const css_ffn*) in->u.p;
    for (uint32_t k = 0; k < in->n; k++) {
        fns[k] = src[k];
        for (int a = 0; a < 4; a++) {
            if (!compute_len(mem, &fns[k].a[a], ctx)) {
                return false;
            }
        }
    }
    out->u.p = fns;
    return true;
}

// ---- matrices ----

void css_sincos_deg(double deg, double* s, double* c) {
    double q = deg / 90;
    if (q == (double) (int64_t) q && q < 1e15 && q > -1e15) {
        static const double S[4] = {0, 1, 0, -1}, C[4] = {1, 0, -1, 0};
        int64_t k = ((int64_t) q % 4 + 4) % 4;
        *s = S[k];
        *c = C[k];
        return;
    }
    double r = deg * 3.141592653589793 / 180;
    *s = css_sin(r);
    *c = css_cos(r);
}

static double tan_deg(double deg) {
    if (deg == 90 || deg == -90) {
        // tan of the double nearest pi/2, as libm gives it (Chrome)
        return deg > 0 ? 1.633123935319537e16 : -1.633123935319537e16;
    }
    double s, c;
    css_sincos_deg(deg, &s, &c);
    return s / c;
}

static double len_px(const css_value* v, double basis) {
    if (v->type == CV_LEN) {
        return v->num + v->pct * basis / 100;
    }
    if (v->type == CV_CALC) {
        css_len_ctx none = {16, 16, 16, 16, 0, 0};
        return css_calc_eval((const css_calc*) v->u.p, &none, basis, NULL);
    }
    return 0;
}

static void identity(double m[4][4]) {
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            m[r][c] = r == c;
        }
    }
}

void css_matrix_plane(const double* m, double h[9]) {
    h[0] = m[0], h[1] = m[1], h[2] = m[3];
    h[3] = m[4], h[4] = m[5], h[5] = m[7];
    h[6] = m[12], h[7] = m[13], h[8] = m[15];
}

bool css_invert3(const double* m, double* o) {
    double a = m[0], b = m[1], c = m[2], d = m[3], e = m[4], f = m[5], g = m[6], h = m[7], i = m[8];
    double A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
    double det = a * A + b * B + c * C;
    if (!(det > 1e-12 || det < -1e-12)) {
        return false;
    }
    o[0] = A / det, o[1] = -(b * i - c * h) / det, o[2] = (b * f - c * e) / det;
    o[3] = B / det, o[4] = (a * i - c * g) / det, o[5] = -(a * f - c * d) / det;
    o[6] = C / det, o[7] = -(a * h - b * g) / det, o[8] = (a * e - b * d) / det;
    return true;
}

void css_matrix_mul(double m[4][4], const double f[4][4]) {
    double o[4][4];
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            o[r][c] = m[r][0] * f[0][c] + m[r][1] * f[1][c] + m[r][2] * f[2][c] + m[r][3] * f[3][c];
        }
    }
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            m[r][c] = o[r][c];
        }
    }
}

static void fn_matrix(const css_tfn* t, double w, double h, double f[4][4]) {
    identity(f);
    const css_value* a = t->a;
    switch (t->fn) {
    case CSS_TF_MATRIX:
        f[0][0] = a[0].num, f[1][0] = a[1].num, f[0][1] = a[2].num;
        f[1][1] = a[3].num, f[0][3] = a[4].num, f[1][3] = a[5].num;
        break;
    case CSS_TF_MATRIX3D:
        for (int k = 0; k < 16; k++) {
            f[k % 4][k / 4] = a[k].num;
        }
        break;
    case CSS_TF_TRANSLATE:
        f[0][3] = len_px(&a[0], w);
        f[1][3] = t->n > 1 ? len_px(&a[1], h) : 0;
        break;
    case CSS_TF_TRANSLATEX:
        f[0][3] = len_px(&a[0], w);
        break;
    case CSS_TF_TRANSLATEY:
        f[1][3] = len_px(&a[0], h);
        break;
    case CSS_TF_TRANSLATEZ:
        f[2][3] = len_px(&a[0], 0);
        break;
    case CSS_TF_TRANSLATE3D:
        f[0][3] = len_px(&a[0], w);
        f[1][3] = len_px(&a[1], h);
        f[2][3] = len_px(&a[2], 0);
        break;
    case CSS_TF_SCALE:
        f[0][0] = a[0].num;
        f[1][1] = t->n > 1 ? a[1].num : a[0].num;
        break;
    case CSS_TF_SCALEX:
        f[0][0] = a[0].num;
        break;
    case CSS_TF_SCALEY:
        f[1][1] = a[0].num;
        break;
    case CSS_TF_SCALEZ:
        f[2][2] = a[0].num;
        break;
    case CSS_TF_SCALE3D:
        f[0][0] = a[0].num, f[1][1] = a[1].num, f[2][2] = a[2].num;
        break;
    case CSS_TF_ROTATE:
    case CSS_TF_ROTATEZ: {
        double s, c;
        css_sincos_deg(a[0].num, &s, &c);
        f[0][0] = c, f[0][1] = -s, f[1][0] = s, f[1][1] = c;
        break;
    }
    case CSS_TF_ROTATEX: {
        double s, c;
        css_sincos_deg(a[0].num, &s, &c);
        f[1][1] = c, f[1][2] = -s, f[2][1] = s, f[2][2] = c;
        break;
    }
    case CSS_TF_ROTATEY: {
        double s, c;
        css_sincos_deg(a[0].num, &s, &c);
        f[0][0] = c, f[0][2] = s, f[2][0] = -s, f[2][2] = c;
        break;
    }
    case CSS_TF_ROTATE3D: {
        double x = a[0].num, y = a[1].num, z = a[2].num;
        double len = css_sqrt(x * x + y * y + z * z);
        if (len == 0) {
            break;  // no axis: identity
        }
        x /= len, y /= len, z /= len;
        double s, c;
        css_sincos_deg(a[3].num, &s, &c);
        double k = 1 - c;
        f[0][0] = c + x * x * k, f[0][1] = x * y * k - z * s, f[0][2] = x * z * k + y * s;
        f[1][0] = y * x * k + z * s, f[1][1] = c + y * y * k, f[1][2] = y * z * k - x * s;
        f[2][0] = z * x * k - y * s, f[2][1] = z * y * k + x * s, f[2][2] = c + z * z * k;
        break;
    }
    case CSS_TF_SKEW:
        f[0][1] = tan_deg(a[0].num);
        f[1][0] = t->n > 1 ? tan_deg(a[1].num) : 0;
        break;
    case CSS_TF_SKEWX:
        f[0][1] = tan_deg(a[0].num);
        break;
    case CSS_TF_SKEWY:
        f[1][0] = tan_deg(a[0].num);
        break;
    case CSS_TF_PERSPECTIVE:
        if (a[0].type != CV_KW) {
            double d = len_px(&a[0], 0);
            f[3][2] = -1 / (d < 1 ? 1 : d);  // as Chrome: at least 1px
        }
        break;
    default:
        break;
    }
}

void css_transform_matrix(const css_value* v, double w, double h, double m[4][4]) {
    identity(m);
    if (v->type != CV_TRANSFORM) {
        return;
    }
    const css_tfn* fns = (const css_tfn*) v->u.p;
    for (uint32_t k = 0; k < v->n; k++) {
        double f[4][4];
        fn_matrix(&fns[k], w, h, f);
        css_matrix_mul(m, f);
    }
}

void css_transform_origin_px(const css_value* v, double w, double h, double* x, double* y, double* z) {
    if (v->type != CV_LIST || v->n != 3) {
        *x = w / 2, *y = h / 2, *z = 0;
        return;
    }
    const css_value* r = (const css_value*) v->u.p;
    *x = len_px(&r[0], w);
    *y = len_px(&r[1], h);
    *z = len_px(&r[2], 0);
}

// ---- serialization ----

static void put_len(hbuf* out, const css_value* v) {
    if (v->type == CV_CALC) {
        put_s(out, "calc(%)");  // resolved against the box in Chrome
        return;
    }
    if (v->pct != 0 && v->num == 0) {
        css_fmt_number(out, v->pct);
        hbuf_push(out, "%", 1);
        return;
    }
    if (v->pct != 0) {
        put_s(out, "calc(");
        css_fmt_number(out, v->pct);
        put_s(out, "% + ");
        css_fmt_number(out, v->num);
        put_s(out, "px)");
        return;
    }
    css_fmt_number(out, v->num);
    put_s(out, "px");
}

static bool has_percent(const css_value* v) {
    return v->type == CV_CALC || (v->type == CV_LEN && v->pct != 0);
}

void css_put_transform(hbuf* out, const css_value* v) {
    if (v->type != CV_TRANSFORM) {
        put_s(out, "none");
        return;
    }
    const css_tfn* fns = (const css_tfn*) v->u.p;
    bool pct = false;
    for (uint32_t k = 0; k < v->n; k++) {
        for (uint32_t a = 0; a < fns[k].n; a++) {
            pct |= has_percent(&fns[k].a[a]);
        }
    }
    if (pct) {
        for (uint32_t k = 0; k < v->n; k++) {
            if (k > 0) {
                hbuf_push(out, " ", 1);
            }
            put_s(out, g_tf_spelled[fns[k].fn]);
            hbuf_push(out, "(", 1);
            for (uint32_t a = 0; a < fns[k].n; a++) {
                if (a > 0) {
                    put_s(out, ", ");
                }
                const css_value* x = &fns[k].a[a];
                if (x->type == CV_LEN || x->type == CV_CALC) {
                    put_len(out, x);
                } else if (x->type == CV_KW) {
                    put_s(out, "none");
                } else {
                    css_fmt_number(out, x->num);
                }
            }
            hbuf_push(out, ")", 1);
        }
        return;
    }
    double m[4][4];
    css_transform_matrix(v, 0, 0, m);
    bool affine = m[0][2] == 0 && m[1][2] == 0 && m[2][0] == 0 && m[2][1] == 0 && m[2][2] == 1 && m[2][3] == 0
                  && m[3][0] == 0 && m[3][1] == 0 && m[3][2] == 0 && m[3][3] == 1;
    if (affine) {
        double e[6] = {m[0][0], m[1][0], m[0][1], m[1][1], m[0][3], m[1][3]};
        put_s(out, "matrix(");
        for (int k = 0; k < 6; k++) {
            if (k > 0) {
                put_s(out, ", ");
            }
            css_fmt_number(out, e[k]);
        }
    } else {
        put_s(out, "matrix3d(");
        for (int k = 0; k < 16; k++) {
            if (k > 0) {
                put_s(out, ", ");
            }
            css_fmt_number(out, m[k % 4][k / 4]);
        }
    }
    hbuf_push(out, ")", 1);
}

void css_put_transform_origin(hbuf* out, const css_value* v) {
    if (v->type != CV_LIST || v->n != 3) {
        put_s(out, "50% 50%");
        return;
    }
    const css_value* r = (const css_value*) v->u.p;
    put_len(out, &r[0]);
    hbuf_push(out, " ", 1);
    put_len(out, &r[1]);
    if (r[2].type == CV_CALC || r[2].num != 0) {
        hbuf_push(out, " ", 1);
        put_len(out, &r[2]);
    }
}

void css_put_filter(hbuf* out, const css_value* v, uint32_t color_rgb, float color_alpha) {
    if (v->type != CV_FILTER) {
        put_s(out, "none");
        return;
    }
    const css_ffn* fns = (const css_ffn*) v->u.p;
    for (uint32_t k = 0; k < v->n; k++) {
        const css_ffn* f = &fns[k];
        if (k > 0) {
            hbuf_push(out, " ", 1);
        }
        put_s(out, g_ff_names[f->fn]);
        hbuf_push(out, "(", 1);
        switch (f->fn) {
        case CSS_FF_URL:
            hbuf_push(out, "\"", 1);
            hbuf_push(out, f->a[0].u.p, f->a[0].n);
            hbuf_push(out, "\"", 1);
            break;
        case CSS_FF_BLUR:
            put_len(out, &f->a[0]);
            break;
        case CSS_FF_HUE_ROTATE:
            css_fmt_number(out, f->a[0].num);
            put_s(out, "deg");
            break;
        case CSS_FF_DROP_SHADOW:
            if (f->a[0].type == CV_COLOR && f->a[0].kw != K_CURRENTCOLOR) {
                css_fmt_color(out, f->a[0].u.rgb, f->a[0].num);
            } else {
                css_fmt_color(out, color_rgb, color_alpha);
            }
            for (int a = 1; a < 4; a++) {
                hbuf_push(out, " ", 1);
                put_len(out, &f->a[a]);
            }
            break;
        default:
            css_fmt_number(out, f->a[0].num);
            break;
        }
        hbuf_push(out, ")", 1);
    }
}
