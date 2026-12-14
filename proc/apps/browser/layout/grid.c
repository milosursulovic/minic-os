// Grid layout (CSS Grid 1, sections 7-12) for display: grid and
// inline-grid.
//
// A grid may have millions of tracks (repeat(1000000, 10px), an item at
// line 5000000), so tracks are never kept one by one: each axis is cut into
// ranges at every item edge and every boundary of the track definitions,
// and a range is a few sets of identical tracks - one set with a count for
// a run of one definition, or the k tracks of a repeat() body, each set
// counted once per repetition. No item starts or ends inside a range, so
// the sizing algorithm (section 12) works on sets, and memory is linear in
// the items and the definitions.
//
// Everything lives in lctx.flex (a stack shared with flex.c: nested
// containers push above and pop), addressed by offsets: pointers into it
// are fetched again after anything that may lay out another box.

#include "lbox.h"
#include "../css/grid.h"

#define LU_BIG (INT32_MAX / 4)
#define INF INT64_MAX
// Overlap checks while placing items: a hostile page can make placement
// quadratic (dense packing, thousands of items locked to one row); once
// spent, items go where the cursor is without checking.
#define PLACE_BUDGET (16u << 20)
// Name entries examined while resolving named lines, per container; once
// spent, every name is missing (its lines are the implicit ones).
#define NAME_BUDGET (16u << 20)
// Sets visited while sizing tracks, per container (items spanning many
// ranges make it quadratic); once spent, the rest of the items don't count.
#define SIZE_BUDGET (64u << 20)

enum { COL = 0, ROW = 1 };

// A track sizing function's kinds (min and max).
enum { TK_FIXED, TK_AUTO, TK_MINC, TK_MAXC, TK_FLEX, TK_FIT };

typedef struct {
    lbox* box;
    int64_t line[2][2];   // [axis][start, end): grid lines (0: the explicit grid's first, then the grid's)
    uint32_t rng[2][2];   // the ranges it spans
    int32_t order;
    uint16_t jself, aself;
    uint8_t aut[2];       // no definite position in the axis
    uint8_t flex_span[2]; // spans a flexible track
    uint8_t pad[2];
    int64_t span[2];      // auto-placed: its span
    int64_t contrib[3];   // the axis being sized: minimum, min-content, max-content contributions (outer)
    int64_t bshift;       // baseline-aligned in its row: the offset that aligns it
} gitem;

typedef struct {
    int64_t count;          // tracks
    // Sizes are the set's tracks together, in LayoutUnits (the remainder of
    // base / count goes to its first tracks); limit INF: infinite.
    int64_t base, limit;
    int64_t plan, incurred; // distributing space
    int64_t fixed_min, fixed_max, fit;  // per track
    const css_gtrack* def;  // its sizing function (NULL: auto)
    float flex;
    uint8_t mink, maxk;
    uint8_t collapsed, growable, frozen, touched;
    uint8_t pad[2];
} gset;

typedef struct {
    int64_t t0, len;        // tracks [t0, t0 + len)
    uint32_t set0, nsets;
    uint32_t cyclic;        // the sets repeat in turn (a repeat() body); else one after another
    uint32_t items;         // items spanning it
    int64_t off;            // its first track's start, after sizing
} grange;

typedef struct {
    int64_t t0, t1;         // tracks [t0, t1)
    int64_t origin;         // track t is defs[(t - origin) mod k]
    uint32_t def0, k;
    uint32_t auto_rep;      // the auto repeat (auto-fit collapses its empty tracks)
    uint32_t pad;
} gseg;

// Line names: a line, or a run of lines of a repeat() body.
typedef struct {
    int64_t l0, n;           // lines [l0, l0 + n)
    int64_t rep0;            // run: the repetition's first line (residue 0)
    const css_gitem* body;   // run: the repeat()'s body items, nb of them
    uint32_t nb, k;
    const css_gitem* g[4];   // a single line: its names blocks
} gnames;

typedef struct {
    uint32_t items, n;      // gitem array
    struct {
        uint32_t segs, nseg;
        uint32_t defs, ndefs;    // const css_gtrack* pool
        uint32_t names, nnames;
        uint32_t ranges, nr;
        uint32_t sets, ns;
        int64_t explicit_n;      // explicit tracks
        int64_t tmpl_n;          // ... sized by the template
        int64_t lo, hi;          // the grid's tracks, before shifting: [lo, hi)
        lu gap;
        lu avail;                // the content size, -1 indefinite
        lu min_avail, max_avail; // indefinite: the content box's min / max size, -1 none
        int64_t size;            // tracks and gaps, after sizing
    } ax[2];
    const css_gareas* areas;
    uint32_t budget, nbudget, sbudget;
    int mode;  // size_tracks: 0 an available size, 1 min-content, 2 max-content
    bool dense, col_flow;
} grid;

#define AT(l, off, type) ((type*) ((l)->flex.p + (off)))

static uint32_t push(lctx* l, uint64_t bytes) {
    bytes = (bytes + 7) & ~7ull;
    if (l->oom || bytes > 0x7FFFFFFF || !hbuf_reserve(&l->flex, (uint32_t) bytes)) {
        l->oom = true;
        return 0;
    }
    uint32_t off = l->flex.len;
    __builtin_memset(l->flex.p + off, 0, bytes);
    l->flex.len += (uint32_t) bytes;
    return off;
}

static int64_t clamp64(int64_t v, int64_t lo, int64_t hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

static lu to_lu(int64_t v) {
    return (lu) clamp64(v, -LU_BIG, LU_BIG);
}

static lu gap_of(const lbox* b, int p, lu basis) {
    const css_value* v = &b->st->v[p];
    if (v->type != CV_LEN && v->type != CV_CALC) {
        return 0;  // normal
    }
    if ((v->type == CV_CALC || v->pct != 0) && basis < 0) {
        return 0;
    }
    return lmax(llen(v, b->st, basis, NULL), 0);
}

// ---- track definitions ----

static bool pct_of(const css_value* v) {
    return v->type == CV_CALC || (v->type == CV_LEN && v->pct != 0);
}

// A breadth's kind; a length (or a percentage of a definite avail) in *px.
static uint8_t breadth_kind(const css_value* v, const css_style* st, lu avail, int64_t* px) {
    if (v->type == CV_NUM) {
        return TK_FLEX;
    }
    if (v->type == CV_KW) {
        return v->kw == K_MIN_CONTENT ? TK_MINC : v->kw == K_MAX_CONTENT ? TK_MAXC : TK_AUTO;
    }
    if (pct_of(v) && avail < 0) {
        return TK_AUTO;  // a percentage of an indefinite size: auto
    }
    *px = lmax(llen(v, st, avail, NULL), 0);
    return TK_FIXED;
}

static void set_kinds(gset* s, const css_gtrack* t, const css_style* st, lu avail) {
    s->mink = breadth_kind(&t->min, st, avail, &s->fixed_min);
    s->maxk = breadth_kind(&t->max, st, avail, &s->fixed_max);
    if (t->form == CSS_GT_FIT) {
        if (s->maxk == TK_FIXED) {
            s->fit = s->fixed_max;
            s->maxk = TK_FIT;
        } else {
            s->maxk = TK_MAXC;  // fit-content(<percentage>) of an indefinite size
        }
        s->mink = TK_AUTO;
    }
    if (s->maxk == TK_FLEX) {
        s->flex = t->max.num;
    }
    if (s->mink == TK_FLEX) {
        s->mink = TK_AUTO;
    }
}

// The size an auto-repeat computation takes for track t: its max sizing
// function if definite, else its min.
static int64_t repeat_size(const css_gtrack* t, const css_style* st, lu avail) {
    int64_t px = 0;
    if (t->form != CSS_GT_FIT && breadth_kind(&t->max, st, avail, &px) == TK_FIXED) {
        return px;
    }
    px = 0;
    breadth_kind(&t->min, st, avail, &px);
    return px;
}

// The explicit tracks of an axis: segments (and their definitions), the
// auto-repeat count resolved against the content size avail (or min/max).
static void build_explicit(lctx* l, grid* g, lbox* b, int axis, lu avail, lu min_avail, lu max_avail) {
    const css_value* tv = &b->st->v[axis == COL ? P_GRID_TEMPLATE_COLUMNS : P_GRID_TEMPLATE_ROWS];
    const css_value* av = &b->st->v[axis == COL ? P_GRID_AUTO_COLUMNS : P_GRID_AUTO_ROWS];
    const css_gitem* it = tv->type == CV_GRID_TRACKS ? (const css_gitem*) tv->u.p : NULL;
    uint32_t n = it ? tv->n : 0;
    lu gap = g->ax[axis].gap;
    // The auto repeat's count.
    int64_t reps = 1;
    int64_t fixed = 0, nfixed = 0, body = 0, nbody = 0;
    bool has_auto = false;
    for (uint32_t k = 0; k < n; k++) {
        if (it[k].kind == CSS_GI_TRACK) {
            fixed += repeat_size(&it[k].t, b->st, avail >= 0 ? avail : max_avail);
            nfixed++;
        } else if (it[k].kind == CSS_GI_REPEAT) {
            int64_t sum = 0, cnt = 0;
            for (uint32_t j = k + 1; j <= k + it[k].n; j++) {
                if (it[j].kind == CSS_GI_TRACK) {
                    sum += repeat_size(&it[j].t, b->st, avail >= 0 ? avail : max_avail);
                    cnt++;
                }
            }
            if (it[k].rep == CSS_GR_COUNT) {
                fixed += sum * it[k].count;
                nfixed += cnt * it[k].count;
            } else {
                has_auto = true;
                body = sum;
                nbody = cnt;
            }
            k += it[k].n;
        }
    }
    if (has_auto) {
        lu room = avail >= 0 ? avail : max_avail >= 0 ? max_avail : min_avail;
        int64_t per = body + nbody * (int64_t) gap;
        if (room >= 0 && per > 0) {
            // total(r) = fixed + r * body + gap * (nfixed + r * nbody - 1)
            int64_t used = fixed + (int64_t) gap * (nfixed - 1);
            if (avail >= 0 || max_avail >= 0) {
                reps = (room - used) / per;  // the most that fit
                reps = reps < 1 ? 1 : reps;
            } else {
                reps = (room - used + per - 1) / per;  // the fewest that reach the minimum
                reps = reps < 1 ? 1 : reps;
            }
        }
        int64_t cap = (CSS_GRID_MAX_LINES - nfixed) / (nbody ? nbody : 1);
        reps = clamp64(reps, 1, cap < 1 ? 1 : cap);
    }
    // Definitions: the template's tracks, then the auto tracks.
    uint32_t ntr = 0, nauto = av->type == CV_GRID_TRACKS ? av->n : 0;
    for (uint32_t k = 0; k < n; k++) {
        ntr += it[k].kind == CSS_GI_TRACK;
    }
    g->ax[axis].defs = push(l, sizeof(const css_gtrack*) * (ntr + nauto + 1));
    g->ax[axis].segs = push(l, sizeof(gseg) * (n + 3));
    g->ax[axis].names = push(l, sizeof(gnames) * (3 * n + 2));
    if (l->oom) {
        return;
    }
    const css_gtrack** defs = AT(l, g->ax[axis].defs, const css_gtrack*);
    gseg* segs = AT(l, g->ax[axis].segs, gseg);
    gnames* names = AT(l, g->ax[axis].names, gnames);
    uint32_t nd = 0, ns = 0, nn = 0;
    int64_t line = 0;
    const css_gitem* pend[4];
    uint32_t np = 0;
    for (uint32_t k = 0; k < n; k++) {
        if (it[k].kind == CSS_GI_NAMES) {
            if (np < 4) {
                pend[np++] = &it[k];
            }
        } else if (it[k].kind == CSS_GI_TRACK) {
            gnames* nm = &names[nn++];
            *nm = (gnames){0};
            nm->l0 = line;
            nm->n = 1;
            for (uint32_t j = 0; j < np; j++) {
                nm->g[j] = pend[j];
            }
            np = 0;
            defs[nd] = &it[k].t;
            segs[ns++] = (gseg){line, line + 1, line, nd, 1, 0, 0};
            nd++;
            line++;
        } else {
            int64_t r = it[k].rep == CSS_GR_COUNT ? it[k].count : reps;
            const css_gitem* bd = &it[k + 1];
            uint32_t nb = it[k].n, kk = 0;
            uint32_t d0 = nd;
            for (uint32_t j = 0; j < nb; j++) {
                if (bd[j].kind == CSS_GI_TRACK) {
                    defs[nd++] = &bd[j].t;
                    kk++;
                }
            }
            // Line names: the first line, the inside lines, the last line.
            const css_gitem* first = nb && bd[0].kind == CSS_GI_NAMES ? &bd[0] : NULL;
            const css_gitem* last = nb && bd[nb - 1].kind == CSS_GI_NAMES ? &bd[nb - 1] : NULL;
            gnames* nm = &names[nn++];
            *nm = (gnames){0};
            nm->l0 = line;
            nm->n = 1;
            for (uint32_t j = 0; j < np && j < 3; j++) {
                nm->g[j] = pend[j];
            }
            nm->g[np < 3 ? np : 3] = first;
            np = 0;
            if (r * kk > 1) {
                nm = &names[nn++];
                *nm = (gnames){0};
                nm->l0 = line + 1;
                nm->n = r * kk - 1;
                nm->rep0 = line;
                nm->body = bd;
                nm->nb = nb;
                nm->k = kk;
            }
            if (last) {
                pend[np++] = last;
            }
            segs[ns++] = (gseg){line, line + r * kk, line, d0, kk, it[k].rep == CSS_GR_FIT, 0};
            line += r * kk;
            k += it[k].n;
        }
    }
    {
        gnames* nm = &names[nn++];
        *nm = (gnames){0};
        nm->l0 = line;
        nm->n = 1;
        for (uint32_t j = 0; j < np; j++) {
            nm->g[j] = pend[j];
        }
    }
    g->ax[axis].tmpl_n = line;
    // The areas may make the explicit grid larger.
    int64_t e = line;
    if (g->areas) {
        int64_t an = axis == COL ? g->areas->cols : g->areas->rows;
        e = an > e ? an : e;
    }
    g->ax[axis].explicit_n = e;
    // The auto tracks.
    uint32_t a0 = nd;
    const css_gitem* ai = nauto ? (const css_gitem*) av->u.p : NULL;
    for (uint32_t k = 0; k < nauto; k++) {
        defs[nd++] = &ai[k].t;
    }
    if (nauto == 0) {
        defs[nd++] = NULL;  // can't happen (grid-auto-* is a track list) - auto
        nauto = 1;
    }
    g->ax[axis].ndefs = nd;
    // Before the explicit grid and after it: the auto tracks repeat (track
    // -1 is the last one).
    segs[ns++] = (gseg){-INF / 4, 0, 0, a0, nauto, 0, 0};
    segs[ns++] = (gseg){line, INF / 4, line, a0, nauto, 0, 0};
    g->ax[axis].nseg = ns;
    g->ax[axis].nnames = nn;
}

static const css_gtrack* track_def(lctx* l, const grid* g, int axis, const gseg* s, int64_t t) {
    int64_t r = (t - s->origin) % (int64_t) s->k;
    if (r < 0) {
        r += s->k;
    }
    return AT(l, g->ax[axis].defs, const css_gtrack*)[s->def0 + r];
}

// ---- line names ----

static bool name_in(const css_gitem* g, const char* s, uint32_t n) {
    if (g == NULL) {
        return false;
    }
    for (uint32_t k = 0; k < g->n; k++) {
        if (g->names[k].n == n && __builtin_memcmp(g->names[k].s, s, n) == 0) {
            return true;
        }
    }
    return false;
}

// The names block before body track i of a repeat() (i == k: after the last).
static const css_gitem* body_names(const gnames* r, uint32_t i) {
    uint32_t t = 0;
    for (uint32_t j = 0; j < r->nb; j++) {
        if (r->body[j].kind == CSS_GI_TRACK) {
            t++;
        } else if (t == i) {
            return &r->body[j];
        }
    }
    return NULL;
}

// Whether line `line` of run r has the name.
static bool run_has(const gnames* r, int64_t line, const char* s, uint32_t n) {
    if (r->body == NULL) {
        for (int j = 0; j < 4; j++) {
            if (name_in(r->g[j], s, n)) {
                return true;
            }
        }
        return false;
    }
    int64_t m = (line - r->rep0) % r->k;
    if (m == 0) {
        return name_in(body_names(r, r->k), s, n) || name_in(body_names(r, 0), s, n);
    }
    return name_in(body_names(r, (uint32_t) m), s, n);
}

// The explicit lines named s from line `from` on in direction dir (+1 / -1):
// the count-th one, or how many there are (*found false).
static int64_t nth_named(lctx* l, grid* g, int axis, const char* s, uint32_t n, int64_t from, int dir,
                         int64_t count, bool* found) {
    const gnames* rs = AT(l, g->ax[axis].names, gnames);
    uint32_t nr = g->ax[axis].nnames;
    int64_t seen = 0;
    *found = false;
    for (uint32_t ri = 0; ri < nr && g->nbudget < NAME_BUDGET; ri++, g->nbudget++) {
        const gnames* r = &rs[dir > 0 ? ri : nr - 1 - ri];
        int64_t a = r->l0, z = r->l0 + r->n;  // lines [a, z)
        if (dir > 0) {
            a = a > from ? a : from;
        } else {
            z = z < from + 1 ? z : from + 1;
        }
        if (a >= z) {
            continue;
        }
        if (r->body == NULL) {
            if (run_has(r, a, s, n) && ++seen == count) {
                *found = true;
                return a;
            }
            continue;
        }
        // A run: count the residues with the name, then whole turns.
        uint32_t k = r->k;
        int64_t len = z - a;
        if (g->nbudget > NAME_BUDGET || (uint64_t) k > NAME_BUDGET - g->nbudget) {
            continue;
        }
        g->nbudget += k;
        int64_t per = 0;
        for (uint32_t i = 0; i < k; i++) {
            per += run_has(r, r->rep0 + i, s, n);
        }
        if (per == 0) {
            continue;
        }
        int64_t turns = len / k;
        if (seen + turns * per < count) {
            seen += turns * per;
            // the partial turn
            int64_t start = dir > 0 ? a + turns * k : a;
            int64_t end = dir > 0 ? z : z - turns * k;
            for (int64_t ln = dir > 0 ? start : end - 1; dir > 0 ? ln < end : ln >= start; ln += dir) {
                if (run_has(r, ln, s, n) && ++seen == count) {
                    *found = true;
                    return ln;
                }
            }
            continue;
        }
        // The answer is in this run: skip whole turns.
        int64_t need = count - seen;
        int64_t skip = (need - 1) / per;
        seen += skip * per;
        int64_t ln = dir > 0 ? a + skip * k : z - 1 - skip * k;
        for (;; ln += dir) {
            if (run_has(r, ln, s, n) && ++seen == count) {
                *found = true;
                return ln;
            }
        }
    }
    return seen;
}

// The line of named area `s` + suffix (-start / -end), or -1.
static int64_t area_line(const grid* g, int axis, const char* s, uint32_t n) {
    if (g->areas == NULL) {
        return -1;
    }
    bool start = n > 6 && __builtin_memcmp(s + n - 6, "-start", 6) == 0;
    bool end = n > 4 && __builtin_memcmp(s + n - 4, "-end", 4) == 0;
    if (!start && !end) {
        return -1;
    }
    uint32_t an = n - (start ? 6 : 4);
    for (uint32_t k = 0; k < g->areas->nareas; k++) {
        const css_garea* a = &g->areas->areas[k];
        if (a->name.n == an && __builtin_memcmp(a->name.s, s, an) == 0) {
            if (axis == COL) {
                return start ? a->c0 : a->c1;
            }
            return start ? a->r0 : a->r1;
        }
    }
    return -1;
}

static bool any_named(lctx* l, grid* g, int axis, const char* s, uint32_t n) {
    bool found;
    nth_named(l, g, axis, s, n, 0, 1, 1, &found);
    return found || area_line(g, axis, s, n) >= 0;
}

// The count-th explicit line named s from `from` on, or past the explicit
// grid: every implicit line on that side has every name.
static int64_t nth_or_implicit(lctx* l, grid* g, int axis, const char* s, uint32_t n, int64_t from, int dir,
                               int64_t count) {
    bool found;
    int64_t r = nth_named(l, g, axis, s, n, from, dir, count, &found);
    if (found) {
        return r;
    }
    int64_t e = g->ax[axis].explicit_n;
    if (dir > 0) {
        return (from > e + 1 ? from : e + 1) + (count - r - 1);
    }
    return (from < -1 ? from : -1) - (count - r - 1);
}

// The same, with the line a named area gives the name (name-start /
// name-end) counted too.
static int64_t find_named(lctx* l, grid* g, int axis, const char* s, uint32_t n, int64_t from, int dir,
                          int64_t count) {
    int64_t al = area_line(g, axis, s, n);
    if (al < 0 || (dir > 0 ? al < from : al > from)) {
        return nth_or_implicit(l, g, axis, s, n, from, dir, count);
    }
    // k0: the explicit matches before al.
    int64_t lo = 0, hi = count;
    bool found;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo + 1) / 2;
        int64_t r = nth_named(l, g, axis, s, n, from, dir, mid, &found);
        if (found && (dir > 0 ? r < al : r > al)) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    if (count <= lo) {
        return nth_or_implicit(l, g, axis, s, n, from, dir, count);
    }
    int64_t r = nth_named(l, g, axis, s, n, from, dir, lo + 1, &found);
    if (found && r == al) {
        return nth_or_implicit(l, g, axis, s, n, from, dir, count);  // named so explicitly too
    }
    if (count == lo + 1) {
        return al;
    }
    return nth_or_implicit(l, g, axis, s, n, from, dir, count - 1);
}

static void sort64(int64_t* a, int64_t* tmp, uint32_t n) {
    for (uint32_t w = 1; w < n; w *= 2) {
        for (uint32_t lo = 0; lo < n; lo += 2 * w) {
            uint32_t mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n;
            uint32_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                tmp[k++] = a[j] < a[i] ? a[j++] : a[i++];
            }
            while (i < mid) {
                tmp[k++] = a[i++];
            }
            while (j < hi) {
                tmp[k++] = a[j++];
            }
        }
        for (uint32_t k = 0; k < n; k++) {
            a[k] = tmp[k];
        }
    }
}

// ---- placement (8.3, 8.5) ----

static bool line_definite(const css_value* v) {
    return v->type == CV_GRID_LINE && !v->unit;
}

static bool line_span(const css_value* v) {
    return v->type == CV_GRID_LINE && v->unit;
}

static int64_t clamp_line(int64_t v) {
    return clamp64(v, -CSS_GRID_MAX_LINES, CSS_GRID_MAX_LINES);
}

// A definite line value as a line index (0: the explicit grid's first).
static int64_t resolve_line(lctx* l, grid* g, int axis, const css_value* v, bool start) {
    int64_t e = g->ax[axis].explicit_n;
    int64_t num = (int64_t) v->num;
    const char* s = (const char*) v->u.p;
    uint32_t n = v->n;
    if (n == 0) {
        return clamp_line(num > 0 ? num - 1 : e + 1 + num);
    }
    if (num == 0) {
        // A lone name: name-start / name-end first, else the first line named so.
        char buf[256];
        if (n + 6 < sizeof buf) {
            __builtin_memcpy(buf, s, n);
            __builtin_memcpy(buf + n, start ? "-start" : "-end", start ? 6 : 4);
            uint32_t bn = n + (start ? 6 : 4);
            if (any_named(l, g, axis, buf, bn)) {
                return clamp_line(find_named(l, g, axis, buf, bn, 0, 1, 1));
            }
        }
        num = 1;
    }
    if (num > 0) {
        return clamp_line(find_named(l, g, axis, s, n, 0, 1, num));
    }
    return clamp_line(find_named(l, g, axis, s, n, e, -1, -num));
}

// An item's position in one axis: lines if definite (*aut false), else its span.
static void resolve_axis(lctx* l, grid* g, int axis, gitem* it) {
    const css_style* st = it->box->st;
    bool anon = (it->box->flags & LBF_ANON) != 0;
    css_value sv = anon ? (css_value){0} : st->v[axis == COL ? P_GRID_COLUMN_START : P_GRID_ROW_START];
    css_value ev = anon ? (css_value){0} : st->v[axis == COL ? P_GRID_COLUMN_END : P_GRID_ROW_END];
    if (line_span(&sv) && line_span(&ev)) {
        ev = (css_value){0};  // two spans: the end one is auto
    }
    bool sd = line_definite(&sv), ed = line_definite(&ev);
    it->aut[axis] = 0;
    if (sd) {
        int64_t a = resolve_line(l, g, axis, &sv, true), z;
        if (ed) {
            z = resolve_line(l, g, axis, &ev, false);
        } else if (line_span(&ev)) {
            int64_t cnt = ev.num > 0 ? (int64_t) ev.num : 1;
            z = ev.n ? find_named(l, g, axis, (const char*) ev.u.p, ev.n, a + 1, 1, cnt) : a + cnt;
        } else {
            z = a + 1;
        }
        z = clamp_line(z);
        if (z == a) {
            z = a + 1;
        } else if (z < a) {
            int64_t t = a;
            a = z;
            z = t;
        }
        it->line[axis][0] = a;
        it->line[axis][1] = z;
        return;
    }
    if (ed) {
        int64_t z = resolve_line(l, g, axis, &ev, false), a;
        if (line_span(&sv)) {
            int64_t cnt = sv.num > 0 ? (int64_t) sv.num : 1;
            a = sv.n ? find_named(l, g, axis, (const char*) sv.u.p, sv.n, z - 1, -1, cnt) : z - cnt;
        } else {
            a = z - 1;
        }
        a = clamp_line(a);
        if (a == z) {
            a = z - 1;
        }
        it->line[axis][0] = a < z ? a : z;
        it->line[axis][1] = a < z ? z : a;
        return;
    }
    // Auto: a span (a named span is 1).
    int64_t sp = 1;
    if (line_span(&sv) && sv.n == 0) {
        sp = sv.num > 0 ? (int64_t) sv.num : 1;
    } else if (line_span(&ev) && ev.n == 0) {
        sp = ev.num > 0 ? (int64_t) ev.num : 1;
    }
    it->aut[axis] = 1;
    it->span[axis] = clamp64(sp, 1, CSS_GRID_MAX_LINES);
}

// Placed items, for overlap checks: those placed in steps 1 and 2 (sorted by
// their major start before step 4) and the ones step 4 may still overlap.
// A sparse cursor never goes back, so items ending above it are dropped.
typedef struct {
    uint32_t fixed, nfixed, next;  // uint32_t item indexes
    uint32_t act, nact;
} occ;

static bool overlaps_one(const gitem* it, int ma, int64_t m0, int64_t m1, int64_t n0, int64_t n1) {
    int na = 1 - ma;
    return it->line[ma][0] < m1 && it->line[ma][1] > m0 && it->line[na][0] < n1 && it->line[na][1] > n0;
}

// Whether [m0, m1) x [n0, n1) (major, minor axis) overlaps an item in list;
// if so the smallest major and minor ends among those it overlaps. Past the
// budget nothing overlaps.
static bool overlaps(lctx* l, grid* g, uint32_t list, uint32_t n, int ma, int64_t m0, int64_t m1, int64_t n0,
                     int64_t n1, int64_t* mend, int64_t* nend) {
    const uint32_t* idx = AT(l, list, uint32_t);
    const gitem* items = AT(l, g->items, gitem);
    bool hit = false;
    *mend = *nend = INF;
    if (g->budget >= PLACE_BUDGET) {
        return false;
    }
    g->budget += n;
    for (uint32_t k = 0; k < n; k++) {
        const gitem* it = &items[idx[k]];
        if (overlaps_one(it, ma, m0, m1, n0, n1)) {
            hit = true;
            *mend = it->line[ma][1] < *mend ? it->line[ma][1] : *mend;
            *nend = it->line[1 - ma][1] < *nend ? it->line[1 - ma][1] : *nend;
        }
    }
    return hit;
}

// Step 4's check: the fixed items starting above m1 join the active list.
static bool overlaps4(lctx* l, grid* g, occ* o, int ma, int64_t m0, int64_t m1, int64_t n0, int64_t n1,
                      int64_t* mend, int64_t* nend) {
    while (o->next < o->nfixed) {
        uint32_t k = AT(l, o->fixed, uint32_t)[o->next];
        if (AT(l, g->items, gitem)[k].line[ma][0] >= m1) {
            break;
        }
        AT(l, o->act, uint32_t)[o->nact++] = k;
        o->next++;
    }
    return overlaps(l, g, o->act, o->nact, ma, m0, m1, n0, n1, mend, nend);
}

// Sparse: drop the active items ending at or above major line cm.
static void prune(lctx* l, grid* g, occ* o, int ma, int64_t cm) {
    uint32_t* a = AT(l, o->act, uint32_t);
    const gitem* items = AT(l, g->items, gitem);
    uint32_t w = 0;
    for (uint32_t k = 0; k < o->nact; k++) {
        if (items[a[k]].line[ma][1] > cm) {
            a[w++] = a[k];
        }
    }
    o->nact = w;
}

// Section 8.5. Lines may be negative until the grid is shifted at the end.
static void place_items(lctx* l, grid* g) {
    int ma = g->col_flow ? COL : ROW;  // the axis the cursor moves along slowly ("rows" for row flow)
    int na = 1 - ma;
    uint32_t base = l->flex.len;
    occ o = {0};
    o.fixed = push(l, sizeof(uint32_t) * (g->n + 1));
    o.act = push(l, sizeof(uint32_t) * (g->n + 1));
    uint32_t keys = push(l, sizeof(int64_t) * 2 * (g->n + 1));
    if (l->oom) {
        return;
    }
    int64_t nlo = 0, nhi = g->ax[na].explicit_n;  // the minor axis' lines
    // Step 1: items with definite positions in both axes.
    for (uint32_t k = 0; k < g->n; k++) {
        gitem* it = &AT(l, g->items, gitem)[k];
        if (!it->aut[ROW] && !it->aut[COL]) {
            AT(l, o.fixed, uint32_t)[o.nfixed++] = k;
        }
        if (!it->aut[na]) {
            nlo = it->line[na][0] < nlo ? it->line[na][0] : nlo;
            nhi = it->line[na][1] > nhi ? it->line[na][1] : nhi;
        }
    }
    // Step 3, which step 2 needs: auto items wider than the grid widen it.
    for (uint32_t k = 0; k < g->n; k++) {
        const gitem* it = &AT(l, g->items, gitem)[k];
        if (it->aut[na] && nlo + it->span[na] > nhi) {
            nhi = clamp_line(nlo + it->span[na]);
        }
    }
    // Step 2: items locked to a major line (definite there, auto in the
    // minor axis); sparse, past the ones this step put in that line before.
    for (uint32_t k = 0; k < g->n; k++) {
        gitem* it = &AT(l, g->items, gitem)[k];
        if (it->aut[ma] || !it->aut[na]) {
            continue;
        }
        int64_t m0 = it->line[ma][0], m1 = it->line[ma][1], sp = it->span[na];
        int64_t c = nlo;
        if (!g->dense) {
            const uint32_t* f = AT(l, o.fixed, uint32_t);
            const gitem* items = AT(l, g->items, gitem);
            for (uint32_t j = 0; j < o.nfixed && g->budget < PLACE_BUDGET; j++, g->budget++) {
                const gitem* p = &items[f[j]];
                if (p->pad[0] && p->line[ma][0] == m0 && p->line[na][1] > c) {
                    c = p->line[na][1];
                }
            }
        }
        int64_t me, ne;
        while (overlaps(l, g, o.fixed, o.nfixed, ma, m0, m1, c, c + sp, &me, &ne)) {
            c = ne;
        }
        it = &AT(l, g->items, gitem)[k];
        it->line[na][0] = c;
        it->line[na][1] = clamp_line(c + sp);
        it->aut[na] = 0;
        it->pad[0] = 1;  // placed by step 2
        nhi = it->line[na][1] > nhi ? it->line[na][1] : nhi;
        AT(l, o.fixed, uint32_t)[o.nfixed++] = k;
    }
    // Sort the fixed items by major start.
    {
        int64_t* kv = AT(l, keys, int64_t);
        const uint32_t* f = AT(l, o.fixed, uint32_t);
        const gitem* items = AT(l, g->items, gitem);
        for (uint32_t j = 0; j < o.nfixed; j++) {
            kv[j] = ((items[f[j]].line[ma][0] + (1ll << 25)) << 32) | f[j];
        }
        sort64(kv, kv + o.nfixed, o.nfixed);
        uint32_t* fw = AT(l, o.fixed, uint32_t);
        for (uint32_t j = 0; j < o.nfixed; j++) {
            fw[j] = (uint32_t) kv[j];
        }
    }
    // Step 4: the rest, with the cursor.
    int64_t mlo = 0;
    for (uint32_t k = 0; k < g->n; k++) {
        const gitem* it = &AT(l, g->items, gitem)[k];
        if (!it->aut[ma]) {
            mlo = it->line[ma][0] < mlo ? it->line[ma][0] : mlo;
        }
    }
    int64_t cm = mlo, cn = nlo;  // the cursor (major, minor)
    int64_t pruned = cm;
    for (uint32_t k = 0; k < g->n; k++) {
        gitem* it = &AT(l, g->items, gitem)[k];
        if (!it->aut[ma] && !it->aut[na]) {
            continue;
        }
        int64_t me, ne;
        int64_t spm = it->span[ma];
        if (!it->aut[na]) {
            // A definite minor position: move down to where it fits.
            int64_t n0 = it->line[na][0], n1 = it->line[na][1];
            if (g->dense) {
                cm = mlo;
            } else if (n0 < cn) {
                cm++;
            }
            while (cm <= CSS_GRID_MAX_LINES && overlaps4(l, g, &o, ma, cm, cm + spm, n0, n1, &me, &ne)) {
                cm = me;
            }
            cn = n1;
        } else {
            int64_t spn = it->span[na];
            if (g->dense) {
                cm = mlo;
                cn = nlo;
            }
            for (;;) {
                bool fit = false;
                while (cn + spn <= nhi) {
                    if (!overlaps4(l, g, &o, ma, cm, cm + spm, cn, cn + spn, &me, &ne)) {
                        fit = true;
                        break;
                    }
                    cn = ne;
                }
                if (fit || cm > CSS_GRID_MAX_LINES) {
                    break;
                }
                cm++;
                cn = nlo;
                if (!g->dense && cm > pruned) {
                    prune(l, g, &o, ma, cm);
                    pruned = cm;
                }
            }
            it = &AT(l, g->items, gitem)[k];
            it->line[na][0] = cn;
            it->line[na][1] = cn + spn;
            cn += spn;
        }
        it = &AT(l, g->items, gitem)[k];
        cm = clamp_line(cm);
        it->line[ma][0] = cm;
        it->line[ma][1] = clamp_line(cm + spm);
        if (it->line[ma][1] == cm) {
            it->line[ma][0] = cm - 1;
        }
        it->aut[ma] = it->aut[na] = 0;
        AT(l, o.act, uint32_t)[o.nact++] = k;
        if (!g->dense && cm > pruned) {
            prune(l, g, &o, ma, cm);
            pruned = cm;
        }
    }
    for (uint32_t k = 0; k < g->n; k++) {
        AT(l, g->items, gitem)[k].pad[0] = 0;
    }
    l->flex.len = base;
}

// ---- ranges and sets ----

// The range holding track t (ranges sorted by t0).
static uint32_t range_of(const grange* r, uint32_t nr, int64_t t) {
    uint32_t lo = 0, hi = nr;
    while (hi - lo > 1) {
        uint32_t mid = (lo + hi) / 2;
        if (r[mid].t0 <= t) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return lo;
}

// The segment holding explicit-grid track t: the template's are in order
// and cover [0, tmpl_n), then the ones before and after it.
static const gseg* seg_of(const gseg* segs, uint32_t nseg, int64_t t) {
    if (t < 0) {
        return &segs[nseg - 2];
    }
    if (nseg == 2 || t >= segs[nseg - 3].t1) {
        return &segs[nseg - 1];
    }
    uint32_t lo = 0, hi = nseg - 2;
    while (hi - lo > 1) {
        uint32_t mid = (lo + hi) / 2;
        if (segs[mid].t0 <= t) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return &segs[lo];
}

// Cuts axis `axis` into ranges and sets over the grid's tracks [lo, hi)
// (lines already shifted: the grid's first line is 0; explicit line 0 is
// at `shift`).
static void build_ranges(lctx* l, grid* g, lbox* b, int axis, int64_t shift) {
    int64_t ntr = g->ax[axis].hi - g->ax[axis].lo;
    uint32_t nseg = g->ax[axis].nseg;
    // Boundaries: 0, ntr, every item edge, every segment edge inside.
    uint32_t cap = 2 * g->n + 2 * nseg + 2;
    uint32_t bo = push(l, sizeof(int64_t) * cap * 2);
    if (l->oom) {
        return;
    }
    int64_t* bs = AT(l, bo, int64_t);
    uint32_t nb = 0;
    bs[nb++] = 0;
    bs[nb++] = ntr;
    const gitem* items = AT(l, g->items, gitem);
    for (uint32_t k = 0; k < g->n; k++) {
        bs[nb++] = items[k].line[axis][0];
        bs[nb++] = items[k].line[axis][1];
    }
    const gseg* segs = AT(l, g->ax[axis].segs, gseg);
    for (uint32_t k = 0; k < nseg; k++) {
        int64_t t0 = segs[k].t0 + shift, t1 = segs[k].t1 + shift;
        if (t0 > 0 && t0 < ntr) {
            bs[nb++] = t0;
        }
        if (t1 > 0 && t1 < ntr) {
            bs[nb++] = t1;
        }
    }
    sort64(bs, bs + cap, nb);
    uint32_t u = 0;
    for (uint32_t k = 0; k < nb; k++) {
        if (bs[k] >= 0 && bs[k] <= ntr && (u == 0 || bs[k] != bs[u - 1])) {
            bs[u++] = bs[k];
        }
    }
    // Ranges and their sets (a range of a k-track body longer than 2k tracks
    // is cyclic: k sets; else one set per run of one definition).
    uint32_t nr = u > 0 ? u - 1 : 0;
    uint32_t ro = push(l, sizeof(grange) * (nr + 1));
    if (l->oom) {
        return;
    }
    uint32_t max_sets = 0;
    for (uint32_t k = 0; k < nr; k++) {
        bs = AT(l, bo, int64_t);
        segs = AT(l, g->ax[axis].segs, gseg);
        const gseg* sg = seg_of(segs, nseg, bs[k] - shift);
        int64_t len = bs[k + 1] - bs[k];
        max_sets += sg->k == 1 ? 1 : (len > 2 * (int64_t) sg->k ? sg->k : (uint32_t) len);
    }
    uint32_t so = push(l, sizeof(gset) * (max_sets + 1));
    if (l->oom) {
        return;
    }
    uint32_t ns = 0;
    lu avail = g->ax[axis].avail;
    for (uint32_t k = 0; k < nr; k++) {
        bs = AT(l, bo, int64_t);
        segs = AT(l, g->ax[axis].segs, gseg);
        grange* r = &AT(l, ro, grange)[k];
        r->t0 = bs[k];
        r->len = bs[k + 1] - bs[k];
        r->set0 = ns;
        int64_t t0 = r->t0 - shift;
        const gseg* sg = seg_of(segs, nseg, t0);
        gset* sets = AT(l, so, gset);
        uint32_t cnt = sg->k == 1 ? 1 : (r->len > 2 * (int64_t) sg->k ? sg->k : (uint32_t) r->len);
        r->cyclic = sg->k > 1 && r->len > 2 * (int64_t) sg->k;
        for (uint32_t j = 0; j < cnt; j++) {
            gset* s = &sets[ns + j];
            const css_gtrack* d = track_def(l, g, axis, sg, t0 + j);
            s->def = d;
            if (d) {
                set_kinds(s, d, b->st, avail);
            } else {
                s->mink = s->maxk = TK_AUTO;
            }
            if (sg->k == 1) {
                s->count = r->len;
            } else if (r->cyclic) {
                s->count = (r->len - 1 - j) / sg->k + 1;
            } else {
                s->count = 1;
            }
            s->collapsed = (uint8_t) sg->auto_rep;  // auto-fit: until an item is found in it
        }
        r->nsets = cnt;
        ns += cnt;
    }
    g->ax[axis].ranges = ro;
    g->ax[axis].nr = nr;
    g->ax[axis].sets = so;
    g->ax[axis].ns = ns;
    // Each item's ranges; auto-fit tracks with an item aren't collapsed.
    for (uint32_t k = 0; k < g->n; k++) {
        gitem* it = &AT(l, g->items, gitem)[k];
        grange* rs = AT(l, ro, grange);
        gset* sets = AT(l, so, gset);
        uint32_t a = range_of(rs, nr, it->line[axis][0]);
        uint32_t z = range_of(rs, nr, it->line[axis][1] - 1) + 1;
        it->rng[axis][0] = a;
        it->rng[axis][1] = z;
        it->flex_span[axis] = 0;
        for (uint32_t ri = a; ri < z; ri++) {
            rs[ri].items++;
            for (uint32_t s = rs[ri].set0; s < rs[ri].set0 + rs[ri].nsets; s++) {
                sets[s].collapsed = 0;
                it->flex_span[axis] |= sets[s].maxk == TK_FLEX;
            }
        }
    }
    // The boundaries go: move the ranges and sets down over them.
    uint32_t rbytes = (uint32_t) (sizeof(grange) * (nr + 1)), sbytes = (uint32_t) (sizeof(gset) * (max_sets + 1));
    __builtin_memmove(l->flex.p + bo, l->flex.p + ro, rbytes);
    __builtin_memmove(l->flex.p + bo + rbytes, l->flex.p + so, sbytes);
    g->ax[axis].ranges = bo;
    g->ax[axis].sets = bo + rbytes;
    l->flex.len = bo + rbytes + sbytes;
}

// ---- track sizing (section 12) ----

static bool intrinsic_min(const gset* s) {
    return s->mink == TK_AUTO || s->mink == TK_MINC || s->mink == TK_MAXC;
}

static bool intrinsic_max(const gset* s) {
    return s->maxk == TK_AUTO || s->maxk == TK_MINC || s->maxk == TK_MAXC || s->maxk == TK_FIT;
}

// Tracks an item spans (with their count) and the gaps between them.
static int64_t spanned_tracks(lctx* l, const grid* g, int axis, const gitem* it) {
    const grange* rs = AT(l, g->ax[axis].ranges, grange);
    return rs[it->rng[axis][1] - 1].t0 + rs[it->rng[axis][1] - 1].len - rs[it->rng[axis][0]].t0;
}

enum { FOR_MIN, FOR_MINC, FOR_MAXC };  // an item's contributions

// The sets a phase of 12.5 grows: 0 intrinsic minimums, 1 content-based
// minimums, 2 max-content minimums (base sizes), 3 intrinsic maximums,
// 4 max-content maximums (growth limits).
static bool affected(const grid* g, const gset* s, int phase) {
    switch (phase) {
    case 0:
        return intrinsic_min(s);
    case 1:
        return s->mink == TK_MINC || s->mink == TK_MAXC;
    case 2:
        return s->mink == TK_MAXC || (g->mode == 2 && s->mink == TK_AUTO);
    case 3:
        return intrinsic_max(s);
    default:
        return s->maxk == TK_MAXC || s->maxk == TK_AUTO || s->maxk == TK_FIT;
    }
}

// Space left once every affected set is at its limit goes to these.
static bool beyond(const gset* s, int phase) {
    if (phase <= 1) {
        return intrinsic_max(s);
    }
    if (phase == 2) {
        return s->maxk == TK_MAXC || s->maxk == TK_AUTO;
    }
    return true;
}

static int64_t affected_size(const gset* s, int phase) {
    if (phase <= 2) {
        return s->base;
    }
    return s->limit == INF ? s->base : s->limit;
}

// How far a set may grow in the first round of a distribution.
static int64_t room_of(const gset* s, int phase) {
    if (phase <= 2) {
        return s->limit == INF ? INF : (s->limit > s->base ? s->limit - s->base : 0);
    }
    if (s->maxk == TK_FIT) {
        int64_t cap = s->fit * s->count > s->base ? s->fit * s->count : s->base;
        int64_t a = affected_size(s, phase);
        return cap > a ? cap - a : 0;
    }
    return s->limit == INF || s->growable ? INF : 0;
}

// Gives `space` to the sets listed in idx (n of them, tracks of them in all)
// equally per track, each up to its room (INF: none), smallest room first
// (Blink's order): into incurred. Returns what is left.
static int64_t share_out(gset* sets, int64_t* keys, uint32_t n, int64_t tracks, int64_t space, int phase,
                         bool limited) {
    if (limited) {
        // Sort by room: key = room (capped) << 25 | set index.
        for (uint32_t i = 0; i < n; i++) {
            int64_t r = room_of(&sets[keys[i]], phase);
            r = r > (1ll << 37) ? (1ll << 37) : r;
            keys[i] = (r << 25) | keys[i];
        }
        sort64(keys, keys + n, n);
        for (uint32_t i = 0; i < n; i++) {
            keys[i] &= (1 << 25) - 1;
        }
    }
    for (uint32_t i = 0; i < n && tracks > 0; i++) {
        gset* s = &sets[keys[i]];
        int64_t give = space / tracks * s->count + space % tracks * s->count / tracks;
        if (limited) {
            int64_t r = room_of(s, phase) - s->incurred;
            give = r < give ? (r > 0 ? r : 0) : give;
        }
        s->incurred += give;
        space -= give;
        tracks -= s->count;
    }
    return space;
}

// 12.5.1: an item's extra space over the sets it spans (ranges [a, z)).
// flex: into its flexible tracks, by flex factor.
static void distribute(lctx* l, grid* g, int axis, const gitem* it, int phase, int64_t space, bool flex) {
    grange* rs = AT(l, g->ax[axis].ranges, grange);
    uint32_t nsets = 0;
    for (uint32_t ri = it->rng[axis][0]; ri < it->rng[axis][1]; ri++) {
        nsets += rs[ri].nsets;
    }
    uint32_t ko = push(l, sizeof(int64_t) * 2 * ((uint64_t) nsets + 1));
    if (l->oom) {
        return;
    }
    rs = AT(l, g->ax[axis].ranges, grange);
    gset* sets = AT(l, g->ax[axis].sets, gset);
    int64_t* keys = AT(l, ko, int64_t);
    uint32_t n = 0;
    int64_t tracks = 0;
    double fsum = 0;
    for (uint32_t ri = it->rng[axis][0]; ri < it->rng[axis][1]; ri++) {
        for (uint32_t si = rs[ri].set0; si < rs[ri].set0 + rs[ri].nsets; si++) {
            gset* s = &sets[si];
            s->incurred = 0;
            bool aff = !s->collapsed && affected(g, s, phase) && (!flex || s->maxk == TK_FLEX);
            if (aff) {
                keys[n++] = si;
                tracks += s->count;
                fsum += (double) s->flex * (double) s->count;
            }
        }
    }
    if (flex) {
        if (fsum > 0) {
            // By flex factor, the running total rounded down.
            double done = 0;
            int64_t given = 0;
            for (uint32_t i = 0; i < n; i++) {
                gset* s = &sets[keys[i]];
                done += (double) s->flex * (double) s->count;
                int64_t upto = (int64_t) ((double) space * done / fsum);
                s->incurred = upto - given;
                given = upto;
            }
        } else {
            share_out(sets, keys, n, tracks, space, phase, false);
        }
        l->flex.len = ko;
        return;
    }
    space = share_out(sets, keys, n, tracks, space, phase, true);
    if (space > 0) {
        // Past the limits.
        uint32_t m = 0;
        int64_t t2 = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (beyond(&sets[keys[i] & ((1 << 25) - 1)], phase)) {
                keys[n + m++] = keys[i];
                t2 += sets[keys[i]].count;
            }
        }
        if (m == 0) {
            for (uint32_t i = 0; i < n; i++) {
                keys[n + i] = keys[i];
            }
            m = n;
            t2 = tracks;
        }
        share_out(sets, keys + n, m, t2, space, phase, false);
    }
    l->flex.len = ko;
}

// An item's contributions in the axis being sized (outer sizes).
static void item_contributions(lctx* l, grid* g, int axis, uint32_t k) {
    gitem* it = &AT(l, g->items, gitem)[k];
    lbox* c = it->box;
    bool anon = (c->flags & LBF_ANON) != 0;
    bool auto_min = false, all_fixed = true;
    int64_t fixed_max = 0;
    {
        const grange* rs = AT(l, g->ax[axis].ranges, grange);
        const gset* sets = AT(l, g->ax[axis].sets, gset);
        for (uint32_t ri = it->rng[axis][0]; ri < it->rng[axis][1]; ri++) {
            for (uint32_t si = rs[ri].set0; si < rs[ri].set0 + rs[ri].nsets; si++) {
                auto_min |= sets[si].mink == TK_AUTO;
                if (sets[si].maxk == TK_FIXED) {
                    fixed_max += sets[si].fixed_max * sets[si].count;
                } else {
                    all_fixed = false;
                }
            }
        }
    }
    int64_t spanned = spanned_tracks(l, g, axis, it);
    // The automatic minimum (6.6) applies to an item with an auto min size
    // and size, spanning an auto-min track and (spanning several) no
    // flexible one, overflow visible.
    bool use_auto = auto_min && !(spanned > 1 && it->flex_span[axis]) && !(c->flags & LBF_CLIP);
    if (axis == COL) {
        lu mn, mx;
        lcontribution(l, c, &mn, &mx);  // may lay out other boxes
        it = &AT(l, g->items, gitem)[k];
        it->contrib[FOR_MINC] = mn;
        it->contrib[FOR_MAXC] = mx;
        lu m = mx - c->max_w;  // the margins
        const css_value* wv = &c->st->v[P_WIDTH];
        const css_value* mv = &c->st->v[P_MIN_WIDTH];
        if (!anon && !lis_auto(wv) && !pct_of(wv)) {
            it->contrib[FOR_MIN] = mn;
        } else if (!anon && !(mv->type == CV_KW && mv->kw == K_AUTO)) {
            lu v = lwidth_value(l, c, P_MIN_WIDTH, -1);
            it->contrib[FOR_MIN] = (v == LU_NONE ? 0 : v) + m;
        } else if (!use_auto) {
            it->contrib[FOR_MIN] = 0;
        } else {
            lu cm = c->kind == LB_BLOCK ? c->cmin_w : c->min_w;
            lu mxw = anon ? LU_NONE : lwidth_value(l, c, P_MAX_WIDTH, -1);
            if (mxw != LU_NONE) {
                cm = lmin(cm, mxw);
            }
            if (all_fixed) {
                // Clamped by the fixed tracks it spans.
                int64_t lim = fixed_max + (int64_t) g->ax[axis].gap * (spanned - 1) - m;
                cm = lim < cm ? to_lu(lim > 0 ? lim : 0) : cm;
            }
            it->contrib[FOR_MIN] = cm + m;
        }
        return;
    }
    // Rows: the item has been laid out at its width.
    lu mh = c->m[0] + c->m[2] + it->bshift;
    it->contrib[FOR_MINC] = it->contrib[FOR_MAXC] = c->h + mh;
    const css_value* hv = &c->st->v[P_HEIGHT];
    const css_value* mv = &c->st->v[P_MIN_HEIGHT];
    if (!anon && !lis_auto(hv) && !pct_of(hv)) {
        it->contrib[FOR_MIN] = it->contrib[FOR_MINC];
    } else if (!anon && !(mv->type == CV_KW && mv->kw == K_AUTO)) {
        lu v = lheight_limit(c, P_MIN_HEIGHT, -1);
        it->contrib[FOR_MIN] = (v == LU_NONE ? 0 : v) + mh;
    } else if (!use_auto) {
        it->contrib[FOR_MIN] = 0;
    } else {
        int64_t cm = it->contrib[FOR_MINC];
        if (all_fixed) {
            int64_t lim = fixed_max + (int64_t) g->ax[axis].gap * (spanned - 1);
            cm = lim < cm ? (lim > 0 ? lim : 0) : cm;
        }
        it->contrib[FOR_MIN] = cm;
    }
}

// What phase `phase` asks of an item.
static int64_t contribution(const grid* g, const gitem* it, int phase) {
    if (phase == 0) {
        // Under a min- or max-content constraint, the limited contributions.
        return g->mode == 1 ? it->contrib[FOR_MINC] : g->mode == 2 ? it->contrib[FOR_MAXC] : it->contrib[FOR_MIN];
    }
    return phase == 1 || phase == 3 ? it->contrib[FOR_MINC] : it->contrib[FOR_MAXC];
}

// Grows the sets for one item and one phase: the planned increase.
static void accommodate(lctx* l, grid* g, int axis, uint32_t idx, int phase, bool flex) {
    const gitem* it = &AT(l, g->items, gitem)[idx];
    const grange* rs = AT(l, g->ax[axis].ranges, grange);
    gset* sets = AT(l, g->ax[axis].sets, gset);
    int64_t space = contribution(g, it, phase);
    int64_t ntracks = 0;
    bool any = false;
    uint32_t visits = 0;
    for (uint32_t ri = it->rng[axis][0]; ri < it->rng[axis][1]; ri++) {
        for (uint32_t si = rs[ri].set0; si < rs[ri].set0 + rs[ri].nsets; si++) {
            const gset* s = &sets[si];
            space -= flex ? s->base : affected_size(s, phase);
            ntracks += s->collapsed ? 0 : s->count;
            any |= !s->collapsed && affected(g, s, phase) && (!flex || s->maxk == TK_FLEX);
            visits++;
        }
    }
    g->sbudget = visits > SIZE_BUDGET - g->sbudget ? SIZE_BUDGET : g->sbudget + visits;
    space -= (int64_t) g->ax[axis].gap * (ntracks > 0 ? ntracks - 1 : 0);
    if (!any || space <= 0) {
        return;
    }
    distribute(l, g, axis, it, phase, space, flex);
    it = &AT(l, g->items, gitem)[idx];
    rs = AT(l, g->ax[axis].ranges, grange);
    sets = AT(l, g->ax[axis].sets, gset);
    for (uint32_t ri = it->rng[axis][0]; ri < it->rng[axis][1]; ri++) {
        for (uint32_t si = rs[ri].set0; si < rs[ri].set0 + rs[ri].nsets; si++) {
            if (sets[si].incurred > sets[si].plan) {
                sets[si].plan = sets[si].incurred;
            }
            sets[si].touched |= affected(g, &sets[si], phase) && !sets[si].collapsed;
        }
    }
}

static void apply_plan(lctx* l, grid* g, int axis, int phase) {
    gset* sets = AT(l, g->ax[axis].sets, gset);
    for (uint32_t i = 0; i < g->ax[axis].ns; i++) {
        gset* s = &sets[i];
        if (phase <= 2) {
            s->base += s->plan;
            if (phase == 2 && s->limit < s->base) {
                s->limit = s->base;
            }
        } else if (s->touched) {
            if (s->limit == INF) {
                s->limit = s->base + s->plan;  // an infinite limit becomes the base plus the plan
                s->growable |= phase == 3;
            } else {
                s->limit += s->plan;
            }
        }
        s->plan = 0;
        s->touched = 0;
    }
}

// Gives `free` to all sets but the flexible ones, equally, up to their limits.
static void maximize(lctx* l, grid* g, int axis, int64_t free) {
    uint32_t ns = g->ax[axis].ns;
    uint32_t ko = push(l, sizeof(int64_t) * 2 * ((uint64_t) ns + 1));
    if (l->oom) {
        return;
    }
    gset* sets = AT(l, g->ax[axis].sets, gset);
    int64_t* keys = AT(l, ko, int64_t);
    uint32_t n = 0;
    int64_t tracks = 0;
    for (uint32_t i = 0; i < ns; i++) {
        gset* s = &sets[i];
        s->incurred = 0;
        if (!s->collapsed && s->maxk != TK_FLEX && s->limit > s->base) {
            keys[n++] = i;
            tracks += s->count;
        }
    }
    share_out(sets, keys, n, tracks, free, 0, true);
    for (uint32_t i = 0; i < ns; i++) {
        sets[i].base += sets[i].incurred;
        sets[i].incurred = 0;
    }
    l->flex.len = ko;
}

// 12.7.1: the size of an fr filling `space` with the sets in the item's
// ranges (it NULL: every set), flexible tracks whose base is larger than
// their share treated as inflexible.
static double fr_size(lctx* l, grid* g, int axis, const gitem* it, int64_t space) {
    gset* sets = AT(l, g->ax[axis].sets, gset);
    const grange* rs = AT(l, g->ax[axis].ranges, grange);
    uint32_t r0 = it ? it->rng[axis][0] : 0, r1 = it ? it->rng[axis][1] : g->ax[axis].nr;
    for (uint32_t ri = r0; ri < r1; ri++) {
        for (uint32_t si = rs[ri].set0; si < rs[ri].set0 + rs[ri].nsets; si++) {
            sets[si].frozen = sets[si].maxk != TK_FLEX || sets[si].collapsed;
        }
    }
    double fr = 0;
    for (int round = 0; round < 64; round++) {
        int64_t left = space, n = 0;
        double fs = 0;
        for (uint32_t ri = r0; ri < r1; ri++) {
            for (uint32_t si = rs[ri].set0; si < rs[ri].set0 + rs[ri].nsets; si++) {
                const gset* s = &sets[si];
                if (s->collapsed) {
                    continue;
                }
                n += s->count;
                if (s->frozen) {
                    left -= s->base;
                } else {
                    fs += (double) s->flex * (double) s->count;
                }
            }
        }
        left -= (int64_t) g->ax[axis].gap * (n > 0 ? n - 1 : 0);
        fr = (double) (left > 0 ? left : 0) / (fs < 1 ? 1 : fs);
        bool again = false;
        for (uint32_t ri = r0; ri < r1; ri++) {
            for (uint32_t si = rs[ri].set0; si < rs[ri].set0 + rs[ri].nsets; si++) {
                gset* s = &sets[si];
                if (!s->frozen && (double) s->flex * fr * (double) s->count < (double) s->base) {
                    s->frozen = 1;
                    again = true;
                }
            }
        }
        if (!again) {
            break;
        }
    }
    return fr;
}

// Section 12.3-12.7 for one axis. mode 0: against g->ax[axis].avail
// (-1 indefinite), 1 under a min-content constraint, 2 under a max-content
// constraint.
static void size_tracks(lctx* l, grid* g, int axis, int mode) {
    g->mode = mode;
    g->sbudget = 0;
    lu avail = mode ? -1 : g->ax[axis].avail;
    uint32_t ns = g->ax[axis].ns, n = g->n;
    lu gap = g->ax[axis].gap;
    // 12.4: initialize.
    {
        gset* sets = AT(l, g->ax[axis].sets, gset);
        for (uint32_t i = 0; i < ns; i++) {
            gset* s = &sets[i];
            s->base = s->mink == TK_FIXED ? s->fixed_min * s->count : 0;
            s->limit = s->maxk == TK_FIXED ? s->fixed_max * s->count : INF;
            if (s->limit < s->base) {
                s->limit = s->base;
            }
            s->growable = 0;
            s->plan = 0;
            if (s->collapsed) {
                s->base = s->limit = 0;
            }
        }
    }
    // 12.5: intrinsic sizes, items by span; items spanning a flexible track last.
    for (uint32_t k = 0; k < n && !l->oom; k++) {
        item_contributions(l, g, axis, k);
    }
    uint32_t io = push(l, sizeof(int64_t) * 2 * ((uint64_t) n + 1));
    if (l->oom) {
        return;
    }
    {
        int64_t* keys = AT(l, io, int64_t);
        for (uint32_t k = 0; k < n; k++) {
            const gitem* it = &AT(l, g->items, gitem)[k];
            int64_t sp = spanned_tracks(l, g, axis, it);
            sp = sp > (1ll << 28) ? (1ll << 28) : sp;
            keys[k] = ((int64_t) it->flex_span[axis] << 61) | (sp << 32) | k;
        }
        sort64(keys, keys + n, n);
    }
    uint32_t k = 0;
    while (k < n && !l->oom) {
        int64_t key0 = AT(l, io, int64_t)[k];
        if (key0 >> 61) {
            break;
        }
        uint32_t z = k;
        while (z < n && (AT(l, io, int64_t)[z] >> 32) == (key0 >> 32)) {
            z++;
        }
        for (int phase = 0; phase <= 4; phase++) {
            for (uint32_t j = k; j < z && g->sbudget < SIZE_BUDGET; j++) {
                accommodate(l, g, axis, (uint32_t) AT(l, io, int64_t)[j], phase, false);
            }
            apply_plan(l, g, axis, phase);
        }
        k = z;
    }
    // Items spanning flexible tracks: base sizes, by flex factor.
    for (int phase = 0; phase <= 2 && k < n; phase++) {
        for (uint32_t j = k; j < n && g->sbudget < SIZE_BUDGET; j++) {
            accommodate(l, g, axis, (uint32_t) AT(l, io, int64_t)[j], phase, true);
        }
        apply_plan(l, g, axis, phase);
        gset* sets = AT(l, g->ax[axis].sets, gset);
        for (uint32_t i = 0; i < ns; i++) {
            if (sets[i].limit != INF && sets[i].limit < sets[i].base) {
                sets[i].limit = sets[i].base;
            }
        }
    }
    l->flex.len = io;
    if (l->oom) {
        return;
    }
    gset* sets = AT(l, g->ax[axis].sets, gset);
    int64_t used = 0, ntracks = 0;
    for (uint32_t i = 0; i < ns; i++) {
        if (sets[i].limit == INF) {
            sets[i].limit = sets[i].base;
        }
        int64_t fit = sets[i].fit * sets[i].count;
        if (sets[i].maxk == TK_FIT && sets[i].limit > (fit > sets[i].base ? fit : sets[i].base)) {
            sets[i].limit = fit > sets[i].base ? fit : sets[i].base;
        }
        if (!sets[i].collapsed) {
            used += sets[i].base;
            ntracks += sets[i].count;
        }
    }
    used += (int64_t) gap * (ntracks > 0 ? ntracks - 1 : 0);
    // 12.6: maximize tracks (a max-content constraint or an indefinite
    // size: free space is infinite; a min-content constraint: none).
    if (mode == 2 || (mode == 0 && avail < 0)) {
        for (uint32_t i = 0; i < ns; i++) {
            if (sets[i].maxk != TK_FLEX) {
                sets[i].base = sets[i].limit;
            }
        }
    } else if (mode == 0 && avail > used) {
        maximize(l, g, axis, avail - used);
        sets = AT(l, g->ax[axis].sets, gset);
    }
    // 12.7: flexible tracks.
    bool any_flex = false;
    for (uint32_t i = 0; i < ns; i++) {
        any_flex |= sets[i].maxk == TK_FLEX && !sets[i].collapsed;
    }
    if (!any_flex || mode == 1) {
        return;
    }
    double fr = 0;
    if (mode == 0 && avail >= 0) {
        fr = fr_size(l, g, axis, NULL, avail);
    } else {
        // The largest of each flexible track's base / flex and each
        // flexible-spanning item's fr filling its max-content contribution.
        for (uint32_t i = 0; i < ns; i++) {
            if (sets[i].maxk == TK_FLEX && !sets[i].collapsed) {
                double one = (double) sets[i].base / (double) sets[i].count;
                double f = sets[i].flex > 1 ? one / sets[i].flex : one;
                fr = f > fr ? f : fr;
            }
        }
        for (uint32_t j = 0; j < n && g->sbudget < SIZE_BUDGET; j++) {
            const gitem* it = &AT(l, g->items, gitem)[j];
            if (it->flex_span[axis]) {
                double f = fr_size(l, g, axis, it, it->contrib[FOR_MAXC]);
                fr = f > fr ? f : fr;
                g->sbudget += it->rng[axis][1] - it->rng[axis][0];
            }
        }
        // A grid smaller than its min size or larger than its max: the fr
        // that fills that size instead.
        if (mode == 0) {
            int64_t total = 0;
            for (uint32_t i = 0; i < ns; i++) {
                if (!sets[i].collapsed) {
                    double v = sets[i].maxk == TK_FLEX ? (double) sets[i].flex * fr * (double) sets[i].count : 0;
                    total += v > (double) sets[i].base ? (int64_t) v : sets[i].base;
                }
            }
            total += (int64_t) gap * (ntracks > 0 ? ntracks - 1 : 0);
            lu mn = g->ax[axis].min_avail, mx = g->ax[axis].max_avail;
            if (mn >= 0 && total < mn) {
                fr = fr_size(l, g, axis, NULL, mn);
            } else if (mx >= 0 && total > mx) {
                fr = fr_size(l, g, axis, NULL, mx);
            }
        }
    }
    // Blink's rounding: each size floored, the fraction carried to the next.
    double carry = 0;
    for (uint32_t i = 0; i < ns; i++) {
        gset* s = &sets[i];
        if (s->maxk == TK_FLEX && !s->collapsed) {
            double v = (double) s->flex * fr * (double) s->count + carry;
            int64_t sz = v > (double) LU_BIG * 64 ? (int64_t) LU_BIG * 64 : (int64_t) v;
            carry = v - (double) sz;
            s->base = sz > s->base ? sz : s->base;
        }
    }
}

// Percentages of a size that was indefinite while sizing resolve against
// the size that came out (CSS Grid 7.2.1): whether there were any.
static bool rekind(lctx* l, grid* g, int axis, const css_style* st, lu avail) {
    gset* sets = AT(l, g->ax[axis].sets, gset);
    bool any = false;
    for (uint32_t i = 0; i < g->ax[axis].ns && !any; i++) {
        const css_gtrack* d = sets[i].def;
        any = d && (pct_of(&d->min) || pct_of(&d->max));
    }
    if (!any) {
        return false;
    }
    g->ax[axis].avail = avail;
    for (uint32_t i = 0; i < g->ax[axis].ns; i++) {
        if (sets[i].def) {
            set_kinds(&sets[i], sets[i].def, st, avail);
        }
    }
    return true;
}

// Items aligned to the baseline share it with the others starting in their
// row (laid out at their widths already): each one's shift.
static void baselines(lctx* l, grid* g) {
    uint32_t ko = push(l, sizeof(int64_t) * 2 * ((uint64_t) g->n + 1));
    if (l->oom) {
        return;
    }
    int64_t* keys = AT(l, ko, int64_t);
    gitem* items = AT(l, g->items, gitem);
    uint32_t n = 0;
    for (uint32_t k = 0; k < g->n; k++) {
        items[k].bshift = 0;
        if (items[k].aself == K_BASELINE) {
            keys[n++] = (items[k].line[ROW][0] << 32) | k;
        }
    }
    sort64(keys, keys + n, n);
    for (uint32_t a = 0; a < n;) {
        uint32_t z = a;
        int64_t top = 0;
        while (z < n && keys[z] >> 32 == keys[a] >> 32) {
            const lbox* c = items[(uint32_t) keys[z]].box;
            int64_t bl = c->m[0] + (c->base_first != LU_NONE ? c->base_first : c->h);
            top = bl > top ? bl : top;
            z++;
        }
        for (uint32_t j = a; j < z; j++) {
            const lbox* c = items[(uint32_t) keys[j]].box;
            items[(uint32_t) keys[j]].bshift = top - c->m[0] - (c->base_first != LU_NONE ? c->base_first : c->h);
        }
        a = z;
    }
    l->flex.len = ko;
}

// ---- positions ----

// The size of a set's track j, and of its first j tracks together.
static int64_t piece(const gset* s, int64_t j) {
    return s->base / s->count + (j < s->base % s->count);
}

static int64_t first(const gset* s, int64_t j) {
    int64_t r = s->base % s->count;
    return j * (s->base / s->count) + (j < r ? j : r);
}

// The start of track t (shifted) and its size.
static void track_span(lctx* l, const grid* g, int axis, int64_t t, int64_t* start, int64_t* size) {
    const grange* rs = AT(l, g->ax[axis].ranges, grange);
    const gset* sets = AT(l, g->ax[axis].sets, gset);
    uint32_t nr = g->ax[axis].nr;
    *start = *size = 0;
    if (nr == 0) {
        return;
    }
    const grange* r = &rs[range_of(rs, nr, t)];
    lu gap = g->ax[axis].gap;
    int64_t j = t - r->t0, off = r->off;
    if (r->cyclic) {
        // Set i of the sets' turn-th turn.
        int64_t turn = j / r->nsets;
        uint32_t i = (uint32_t) (j % r->nsets);
        for (uint32_t k = 0; k < r->nsets; k++) {
            const gset* st = &sets[r->set0 + k];
            int64_t gp = st->collapsed ? 0 : gap;
            off += first(st, turn) + turn * gp;
            if (k < i) {
                off += piece(st, turn) + gp;
            }
        }
        *start = off;
        *size = piece(&sets[r->set0 + i], turn);
        return;
    }
    for (uint32_t k = r->set0; k < r->set0 + r->nsets; k++) {
        const gset* st = &sets[k];
        int64_t gp = st->collapsed ? 0 : gap;
        if (j < st->count) {
            *start = off + first(st, j) + j * gp;
            *size = piece(st, j);
            return;
        }
        j -= st->count;
        off += st->base + st->count * gp;
    }
    *start = off;
}

// Lays out the ranges' offsets (initial offset, gap + distribution between
// tracks); returns the total size (no trailing gap).
static int64_t place_ranges(lctx* l, grid* g, int axis, int64_t initial, int64_t between) {
    grange* rs = AT(l, g->ax[axis].ranges, grange);
    const gset* sets = AT(l, g->ax[axis].sets, gset);
    int64_t gap = g->ax[axis].gap + between;
    int64_t off = initial, last_gap = 0;
    for (uint32_t ri = 0; ri < g->ax[axis].nr; ri++) {
        grange* r = &rs[ri];
        r->off = off;
        for (uint32_t k = r->set0; k < r->set0 + r->nsets; k++) {
            const gset* st = &sets[k];
            off += st->base + (st->collapsed ? 0 : st->count * gap);
            last_gap = st->collapsed ? last_gap : gap;
        }
    }
    return off - last_gap - initial;
}

// ---- the algorithm ----

static uint16_t self_align(const lbox* b, const lbox* c, int axis) {
    uint16_t a = (c->flags & LBF_ANON) ? K_AUTO : lkw(c, axis == COL ? P_JUSTIFY_SELF : P_ALIGN_SELF);
    if (a == K_AUTO || a == 0) {
        a = lkw(b, axis == COL ? P_JUSTIFY_ITEMS : P_ALIGN_ITEMS);
    }
    if (a == K_LEGACY) {
        a = K_NORMAL;
    }
    return a ? a : K_NORMAL;
}

// Sets up the grid: items, explicit tracks, placement, ranges. Returns
// false when there is nothing to lay out (or out of memory).
static bool setup(lctx* l, grid* g, lbox* b, lu cw, lu ch, lu min_h, lu max_h) {
    *g = (grid){0};
    const css_value* areas = &b->st->v[P_GRID_TEMPLATE_AREAS];
    g->areas = areas->type == CV_GRID_AREAS ? (const css_gareas*) areas->u.p : NULL;
    const css_value* flow = &b->st->v[P_GRID_AUTO_FLOW];
    g->col_flow = flow->kw == K_COLUMN;
    g->dense = flow->n != 0;
    g->ax[COL].gap = gap_of(b, P_COLUMN_GAP, cw);
    g->ax[ROW].gap = gap_of(b, P_ROW_GAP, ch);
    g->ax[COL].avail = cw;
    g->ax[ROW].avail = ch;
    g->ax[COL].min_avail = g->ax[COL].max_avail = -1;
    g->ax[ROW].min_avail = min_h;
    g->ax[ROW].max_avail = max_h;
    uint32_t n = 0;
    for (lbox* c = b->first; c; c = c->next) {
        n += !loof(c);
    }
    g->items = push(l, sizeof(gitem) * (n + 1));
    if (l->oom) {
        return false;
    }
    for (lbox* c = b->first; c; c = c->next) {
        if (loof(c)) {
            continue;
        }
        gitem* it = &AT(l, g->items, gitem)[g->n++];
        it->box = c;
        it->order = (c->flags & LBF_ANON) ? 0 : (int32_t) c->st->v[P_ORDER].num;
    }
    // Order-modified document order (a stable sort).
    if (g->n > 1) {
        bool sorted = true;
        for (uint32_t k = 1; k < g->n && sorted; k++) {
            sorted = AT(l, g->items, gitem)[k - 1].order <= AT(l, g->items, gitem)[k].order;
        }
        if (!sorted) {
            uint32_t tmp = push(l, sizeof(gitem) * g->n);
            if (l->oom) {
                return false;
            }
            gitem* a = AT(l, g->items, gitem);
            gitem* t = AT(l, tmp, gitem);
            for (uint32_t w = 1; w < g->n; w *= 2) {
                for (uint32_t lo = 0; lo < g->n; lo += 2 * w) {
                    uint32_t mid = lo + w < g->n ? lo + w : g->n, hi = lo + 2 * w < g->n ? lo + 2 * w : g->n;
                    uint32_t i = lo, j = mid, k = lo;
                    while (i < mid && j < hi) {
                        t[k++] = a[j].order < a[i].order ? a[j++] : a[i++];
                    }
                    while (i < mid) {
                        t[k++] = a[i++];
                    }
                    while (j < hi) {
                        t[k++] = a[j++];
                    }
                }
                __builtin_memcpy(a, t, sizeof(gitem) * g->n);
            }
            l->flex.len = tmp;
        }
    }
    build_explicit(l, g, b, COL, cw, -1, -1);
    build_explicit(l, g, b, ROW, ch, min_h, max_h);
    if (l->oom) {
        return false;
    }
    for (uint32_t k = 0; k < g->n; k++) {
        gitem* it = &AT(l, g->items, gitem)[k];
        resolve_axis(l, g, COL, it);
        it = &AT(l, g->items, gitem)[k];
        resolve_axis(l, g, ROW, it);
    }
    place_items(l, g);
    if (l->oom) {
        return false;
    }
    // The grid's extent, then shift lines so that it starts at 0.
    for (int a = 0; a < 2; a++) {
        int64_t lo = 0, hi = g->ax[a].explicit_n;
        for (uint32_t k = 0; k < g->n; k++) {
            const gitem* it = &AT(l, g->items, gitem)[k];
            lo = it->line[a][0] < lo ? it->line[a][0] : lo;
            hi = it->line[a][1] > hi ? it->line[a][1] : hi;
        }
        g->ax[a].lo = lo;
        g->ax[a].hi = hi;
        for (uint32_t k = 0; k < g->n; k++) {
            gitem* it = &AT(l, g->items, gitem)[k];
            it->line[a][0] -= lo;
            it->line[a][1] -= lo;
        }
        build_ranges(l, g, b, a, -lo);
        if (l->oom) {
            return false;
        }
    }
    for (uint32_t k = 0; k < g->n; k++) {
        gitem* it = &AT(l, g->items, gitem)[k];
        it->jself = self_align(b, it->box, COL);
        it->aself = self_align(b, it->box, ROW);
    }
    return true;
}

// Lays out item c at border-box width w (its area's height cb_h for
// percentages); a table stretched to it fills it.
static void layout_item(lctx* l, lbox* c, lu w, lu cw, lu cb_h, bool stretch) {
    if (c->kind == LB_REPLACED) {
        lu rw, rh;
        lreplaced_box(l, c, cw, cb_h, &rw, &rh);
        ledges(c, cw, NULL, NULL);
        lu t = lspec_height(c, cb_h) == LU_NONE && w != rw ? lreplaced_transfer(c, w, true) : LU_NONE;
        c->w = w;
        c->h = t != LU_NONE ? lclamp_height(c, t, cb_h) : rh;
        c->base_first = c->base_last = LU_NONE;
        return;
    }
    if (c->kind == LB_TABLE) {
        ltable_layout(l, c, w + c->m[1] + c->m[3], cb_h, stretch ? LTABLE_FILL : LTABLE_INLINE);
        ledges(c, cw, NULL, NULL);
        return;
    }
    c->w = w;
    lblock_content(l, c, cb_h);
}

static bool depends_on_height(const lbox* c) {
    if (c->kind == LB_TABLE) {
        return true;
    }
    if (c->kind != LB_BLOCK) {
        return false;
    }
    if (c->flags & (LBF_FLEX | LBF_GRID)) {
        return true;
    }
    for (const lbox* k = c->first; k; k = k->next) {
        if (!(k->flags & LBF_ANON) && k->kind != LB_TEXT) {
            const int props[3] = {P_HEIGHT, P_MIN_HEIGHT, P_MAX_HEIGHT};
            for (int p = 0; p < 3; p++) {
                if (pct_of(&k->st->v[props[p]])) {
                    return true;
                }
            }
        }
    }
    return false;
}

static void set_height(lctx* l, lbox* c, lu h, lu cw, lu cb_h) {
    if (h == c->h) {
        return;
    }
    if (depends_on_height(c) && lmay_relayout(l)) {
        c->flags |= LBF_FIXED_H;
        c->forced_h = h;
        if (c->kind == LB_TABLE) {
            ltable_layout(l, c, c->w + c->m[1] + c->m[3], cb_h, LTABLE_FILL);
            ledges(c, cw, NULL, NULL);
        } else {
            lblock_content(l, c, cb_h);
        }
        c->flags &= (uint32_t) ~LBF_FIXED_H;
    }
    c->h = h;
}

// An item's area in an axis: its start and size.
static void area_of(lctx* l, const grid* g, int axis, const gitem* it, int64_t* start, int64_t* size) {
    int64_t s0, z0, s1, z1;
    track_span(l, g, axis, it->line[axis][0], &s0, &z0);
    track_span(l, g, axis, it->line[axis][1] - 1, &s1, &z1);
    *start = s0;
    *size = s1 + z1 - s0;
}

// Content distribution (justify-content / align-content) over the tracks.
static void content_distribution(lctx* l, grid* g, int axis, uint16_t kw, int64_t free, int64_t* initial,
                                 int64_t* between) {
    *initial = *between = 0;
    int64_t n = 0;
    const gset* sets = AT(l, g->ax[axis].sets, gset);
    for (uint32_t i = 0; i < g->ax[axis].ns; i++) {
        n += sets[i].collapsed ? 0 : sets[i].count;
    }
    switch (kw) {
    case K_END:
    case K_FLEX_END:
    case K_RIGHT:
        *initial = axis == COL || kw != K_RIGHT ? free : 0;
        break;
    case K_CENTER:
        *initial = free / 2;
        break;
    case K_SPACE_BETWEEN:
        if (free > 0 && n > 1) {
            *between = free / (n - 1);
        }
        break;
    case K_SPACE_AROUND:
        if (free > 0 && n > 0) {
            *between = free / n;
            *initial = *between / 2;
        } else {
            *initial = free / 2;
        }
        break;
    case K_SPACE_EVENLY:
        if (free > 0) {
            *initial = *between = free / (n + 1);
        } else {
            *initial = free / 2;
        }
        break;
    default:
        break;
    }
}

// 12.8: free space to the auto-max tracks, equally.
static void stretch_auto(lctx* l, grid* g, int axis, int64_t free) {
    if (free <= 0) {
        return;
    }
    gset* sets = AT(l, g->ax[axis].sets, gset);
    int64_t n = 0;
    for (uint32_t i = 0; i < g->ax[axis].ns; i++) {
        n += sets[i].maxk == TK_AUTO && !sets[i].collapsed ? sets[i].count : 0;
    }
    if (n == 0) {
        return;
    }
    int64_t share = free / n;
    for (uint32_t i = 0; i < g->ax[axis].ns; i++) {
        if (sets[i].maxk == TK_AUTO && !sets[i].collapsed) {
            sets[i].base += share * sets[i].count;
        }
    }
}

static int64_t tracks_total(lctx* l, grid* g, int axis) {
    const gset* sets = AT(l, g->ax[axis].sets, gset);
    int64_t sum = 0, n = 0;
    for (uint32_t i = 0; i < g->ax[axis].ns; i++) {
        if (!sets[i].collapsed) {
            sum += sets[i].base;
            n += sets[i].count;
        }
    }
    return sum + (int64_t) g->ax[axis].gap * (n > 0 ? n - 1 : 0);
}

lu lgrid_layout(lctx* l, lbox* b, lu cw, lu cb_h) {
    lu vbp = lvbp(b);
    lu spec = lspec_height(b, cb_h);
    lu def_h = spec != LU_NONE ? lmax(lclamp_height(b, spec, cb_h) - vbp, 0) : -1;
    lu mnh = lheight_limit(b, P_MIN_HEIGHT, cb_h), mxh = lheight_limit(b, P_MAX_HEIGHT, cb_h);
    lu min_h = mnh == LU_NONE ? -1 : lmax(mnh - vbp, 0), max_h = mxh == LU_NONE ? -1 : lmax(mxh - vbp, 0);
    lu left = b->b[3] + b->p[3], top = b->b[0] + b->p[0];
    b->base_first = b->base_last = LU_NONE;
    for (lbox* c = b->first; c; c = c->next) {
        if (loof(c)) {
            c->x = left;  // static position: the content box's start
            c->y = top;
        }
    }
    uint32_t base = l->flex.len;
    grid g;
    if (!setup(l, &g, b, cw, def_h, min_h, max_h)) {
        l->flex.len = base;
        return def_h >= 0 ? def_h : 0;
    }
    // Columns.
    size_tracks(l, &g, COL, 0);
    uint16_t jc = lkw(b, P_JUSTIFY_CONTENT);
    int64_t cfree = cw - tracks_total(l, &g, COL);
    if (jc == K_NORMAL || jc == K_STRETCH || jc == 0) {
        stretch_auto(l, &g, COL, cfree);
        cfree = cw - tracks_total(l, &g, COL);
    }
    int64_t ci, cb;
    content_distribution(l, &g, COL, jc, cfree, &ci, &cb);
    place_ranges(l, &g, COL, ci, cb);
    g.ax[COL].gap = (lu) (g.ax[COL].gap + cb);
    // Each item at its width: stretched or fit into its area.
    for (uint32_t k = 0; k < g.n && !l->oom; k++) {
        gitem* it = &AT(l, g.items, gitem)[k];
        lbox* c = it->box;
        int64_t as, asz;
        area_of(l, &g, COL, it, &as, &asz);
        lu aw = to_lu(asz);
        lintrinsic(l, c);
        bool aml, amr;
        ledges(c, aw, &aml, &amr);
        bool anon = (c->flags & LBF_ANON) != 0;
        lu wv = anon ? LU_NONE : lwidth_value(l, c, P_WIDTH, aw);
        uint16_t js = AT(l, g.items, gitem)[k].jself;
        lu avail = aw - c->m[1] - c->m[3];
        lu w;
        if (c->kind == LB_REPLACED) {
            lu rw, rh;
            lreplaced_box(l, c, aw, -1, &rw, &rh);
            ledges(c, aw, NULL, NULL);
            w = js == K_STRETCH && wv == LU_NONE && !aml && !amr ? lclamp_width(l, c, avail, aw) : rw;
        } else if (wv != LU_NONE) {
            w = lclamp_width(l, c, wv, aw);
        } else if ((js == K_NORMAL || js == K_STRETCH) && !aml && !amr) {
            w = lclamp_width(l, c, avail, aw);
        } else {
            w = lclamp_width(l, c, lmin(lmax(c->min_w, avail), c->max_w), aw);
        }
        bool fill = c->kind == LB_TABLE && wv == LU_NONE && (js == K_NORMAL || js == K_STRETCH) && !aml && !amr;
        layout_item(l, c, w, aw, -1, fill);
    }
    // Rows.
    baselines(l, &g);
    g.ax[ROW].avail = def_h;
    size_tracks(l, &g, ROW, 0);
    int64_t rows = tracks_total(l, &g, ROW);
    lu content_h = def_h >= 0 ? def_h : to_lu(rows);
    if (def_h < 0) {
        content_h = lmax(lclamp_height(b, content_h + vbp, cb_h) - vbp, 0);
        if (rekind(l, &g, ROW, b->st, content_h)) {
            size_tracks(l, &g, ROW, 0);
            rows = tracks_total(l, &g, ROW);
        }
    }
    uint16_t ac = lkw(b, P_ALIGN_CONTENT);
    int64_t rfree = content_h - rows;
    if (ac == K_NORMAL || ac == K_STRETCH || ac == 0) {
        stretch_auto(l, &g, ROW, rfree);
        rfree = content_h - tracks_total(l, &g, ROW);
    }
    int64_t ri, rb;
    content_distribution(l, &g, ROW, ac, rfree, &ri, &rb);
    place_ranges(l, &g, ROW, ri, rb);
    g.ax[ROW].gap = (lu) (g.ax[ROW].gap + rb);
    // Heights and positions.
    for (uint32_t k = 0; k < g.n && !l->oom; k++) {
        gitem* it = &AT(l, g.items, gitem)[k];
        lbox* c = it->box;
        int64_t xs, xw, ys, yh;
        area_of(l, &g, COL, it, &xs, &xw);
        area_of(l, &g, ROW, it, &ys, &yh);
        uint16_t js = it->jself, as = it->aself;
        bool anon = (c->flags & LBF_ANON) != 0;
        bool amt = !anon && lis_auto(&c->st->v[P_MARGIN_TOP]), amb = !anon && lis_auto(&c->st->v[P_MARGIN_BOTTOM]);
        bool aml = !anon && lis_auto(&c->st->v[P_MARGIN_LEFT]), amr = !anon && lis_auto(&c->st->v[P_MARGIN_RIGHT]);
        lu ah = to_lu(yh);
        if ((as == K_NORMAL || as == K_STRETCH) && !amt && !amb && (anon || lspec_height(c, ah) == LU_NONE)
            && !(c->kind == LB_REPLACED && as == K_NORMAL)) {
            lu h = lclamp_height(c, ah - c->m[0] - c->m[2], ah);
            set_height(l, c, h, to_lu(xw), ah);
        } else if (!anon && c->kind != LB_REPLACED
                   && (pct_of(&c->st->v[P_HEIGHT]) || pct_of(&c->st->v[P_MIN_HEIGHT]) || pct_of(&c->st->v[P_MAX_HEIGHT]))) {
            // Percentages of the area's height (it was indefinite while sizing).
            lu h = lspec_height(c, ah);
            set_height(l, c, lclamp_height(c, h != LU_NONE ? h : c->h, ah), to_lu(xw), ah);
        }
        int64_t bshift = AT(l, g.items, gitem)[k].bshift;  // the stack may have moved
        // Alignment in the area.
        lu xfree = to_lu(xw - c->w - c->m[1] - c->m[3]);
        lu yfree = to_lu(yh - c->h - c->m[0] - c->m[2]);
        lu dx = 0, dy = 0;
        if (aml || amr) {
            if (xfree > 0) {
                dx = aml && amr ? xfree / 2 : aml ? xfree : 0;
            }
        } else if (js == K_CENTER) {
            dx = xfree / 2;
        } else if (js == K_END || js == K_FLEX_END || js == K_SELF_END || js == K_RIGHT) {
            dx = xfree;
        }
        if (amt || amb) {
            if (yfree > 0) {
                dy = amt && amb ? yfree / 2 : amt ? yfree : 0;
            }
        } else if (as == K_CENTER) {
            dy = yfree / 2;
        } else if (as == K_END || as == K_FLEX_END || as == K_SELF_END) {
            dy = yfree;
        } else if (as == K_BASELINE) {
            dy = to_lu(bshift);
        }
        c->x = left + to_lu(xs) + dx + c->m[3];
        c->y = top + to_lu(ys) + dy + c->m[0];
    }
    // The baseline: the first item in the first row (grid order).
    {
        const lbox* pick = NULL;
        int64_t best_col = INF;
        for (uint32_t k = 0; k < g.n; k++) {
            const gitem* it = &AT(l, g.items, gitem)[k];
            if (it->line[ROW][0] == 0 && it->line[COL][0] < best_col) {
                best_col = it->line[COL][0];
                pick = it->box;
            }
        }
        if (pick) {
            b->base_first = pick->y + (pick->base_first != LU_NONE ? pick->base_first : pick->h);
            b->base_last = b->base_first;
        }
    }
    l->flex.len = base;
    return content_h;
}

void lgrid_intrinsic(lctx* l, lbox* b, lu* min, lu* max) {
    uint32_t base = l->flex.len;
    grid g;
    *min = *max = 0;
    for (int mode = 1; mode <= 2; mode++) {
        if (!setup(l, &g, b, -1, -1, -1, -1)) {
            l->flex.len = base;
            return;
        }
        size_tracks(l, &g, COL, mode);
        int64_t t = tracks_total(l, &g, COL);
        *(mode == 1 ? min : max) = to_lu(t);
        l->flex.len = base;
    }
}
