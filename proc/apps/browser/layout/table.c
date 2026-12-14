// Tables (CSS 2 17): the grid (colspan, rowspan), the automatic column
// width algorithm from the cells' min-/max-content widths, row heights,
// vertical alignment in cells, captions, border-spacing and collapsing
// borders (cells' and the table's; rows, sections and columns don't take
// part).

#include "lbox.h"

typedef struct {
    lbox** rows;
    uint32_t nrows;
    uint32_t ncols;
    lu* cmin;
    lu* cmax;
    lu* cw;     // used column widths
    lu hs, vs;  // border-spacing
    bool collapse;
} tgrid;

static lbox* first_group(lbox* t, uint16_t kw) {
    for (lbox* g = t->first; g; g = g->next) {
        if (g->kind == LB_TGROUP && !(g->flags & LBF_ANON) && lkw(g, P_DISPLAY) == kw) {
            return g;
        }
    }
    return NULL;
}

static bool grid_build(lctx* l, lbox* t, tgrid* g) {
    g->collapse = lkw(t, P_BORDER_COLLAPSE) == K_COLLAPSE && !(t->flags & LBF_ANON);
    const css_value* sp = &t->st->v[P_BORDER_SPACING];
    g->hs = g->collapse ? 0 : lu_from_px(sp->num);
    g->vs = g->collapse ? 0 : lu_from_px(sp->pct);
    if (t->flags & LBF_ANON) {
        g->hs = g->vs = 0;
    }
    lbox* head = first_group(t, K_TABLE_HEADER_GROUP);
    lbox* foot = first_group(t, K_TABLE_FOOTER_GROUP);
    uint32_t nrows = 0;
    for (lbox* grp = t->first; grp; grp = grp->next) {
        if (grp->kind == LB_TGROUP) {
            for (lbox* r = grp->first; r; r = r->next) {
                nrows++;
            }
        }
    }
    g->nrows = nrows;
    g->rows = (lbox**) lctx_alloc(l, sizeof(lbox*) * (nrows + 1));
    if (g->rows == NULL) {
        return false;
    }
    uint32_t k = 0;
    for (int pass = 0; pass < 3; pass++) {
        for (lbox* grp = t->first; grp; grp = grp->next) {
            if (grp->kind != LB_TGROUP) {
                continue;
            }
            bool take = pass == 0 ? grp == head : pass == 2 ? grp == foot : grp != head && grp != foot;
            if (take) {
                for (lbox* r = grp->first; r; r = r->next) {
                    g->rows[k++] = r;
                }
            }
        }
    }
    // Columns: place every cell in the first free slot of its row.
    uint32_t cap = 16;
    uint32_t* busy = (uint32_t*) lctx_alloc(l, sizeof(uint32_t) * cap);
    if (busy == NULL) {
        return false;
    }
    uint32_t ncols = 0;
    for (uint32_t r = 0; r < nrows; r++) {
        lbox* row = g->rows[r];
        row->row = r;
        // Rows left in this row's group (rowspan=0 and clipping).
        uint32_t left_in_group = 0;
        for (uint32_t q = r; q < nrows && g->rows[q]->parent == row->parent; q++) {
            left_in_group++;
        }
        uint32_t col = 0;
        for (lbox* c = row->first; c; c = c->next) {
            while (col < cap && busy[col] > 0) {
                col++;
            }
            uint32_t span = c->span;
            uint32_t rspan = c->rspan == 0 || c->rspan > left_in_group ? left_in_group : c->rspan;
            if (rspan == 0) {
                rspan = 1;
            }
            c->rspan = rspan;
            c->row = r;
            c->col = col;
            if (col + span > cap) {
                uint32_t ncap = cap;
                while (col + span > ncap) {
                    ncap *= 2;
                }
                uint32_t* nb = (uint32_t*) lctx_alloc(l, sizeof(uint32_t) * ncap);
                if (nb == NULL) {
                    return false;
                }
                for (uint32_t i = 0; i < cap; i++) {
                    nb[i] = busy[i];
                }
                busy = nb;
                cap = ncap;
            }
            for (uint32_t i = 0; i < span; i++) {
                busy[col + i] = lmax((lu) busy[col + i], (lu) rspan);
            }
            col += span;
            ncols = col > ncols ? col : ncols;
        }
        for (uint32_t i = 0; i < cap; i++) {
            if (busy[i] > 0) {
                busy[i]--;
            }
        }
    }
    g->ncols = ncols;
    g->cmin = (lu*) lctx_alloc(l, sizeof(lu) * (ncols + 1) * 3);
    if (g->cmin == NULL) {
        return false;
    }
    g->cmax = g->cmin + ncols + 1;
    g->cw = g->cmax + ncols + 1;
    return true;
}

// A border taking part in a collapsed border conflict.
typedef struct {
    lu w;
    const css_style* st;
    uint8_t side;
} cbcand;

static uint16_t cb_style(cbcand c) {
    return c.st->v[P_BORDER_TOP_STYLE + c.side].kw;
}

static int cb_rank(uint16_t kw) {
    static const uint16_t order[] = {K_INSET, K_GROOVE, K_OUTSET, K_RIDGE, K_DOTTED, K_DASHED, K_SOLID, K_DOUBLE};
    for (int i = 0; i < 8; i++) {
        if (order[i] == kw) {
            return i + 1;
        }
    }
    return 0;
}

// The winner of two borders meeting, CSS 2 17.6.2.1: hidden, then the
// wider, then the style order; on a tie the earlier one - the cell left or
// above, or the cell against the table.
static cbcand cb_pick(cbcand earlier, cbcand later) {
    uint16_t se = cb_style(earlier), sl = cb_style(later);
    if (se == K_HIDDEN || sl == K_HIDDEN) {
        return se == K_HIDDEN ? earlier : later;
    }
    if (earlier.w != later.w) {
        return later.w > earlier.w ? later : earlier;
    }
    return cb_rank(sl) > cb_rank(se) ? later : earlier;
}

// Collapsing borders: the used border of each cell side is half the
// winner of the borders meeting there - the neighbouring cells', or the
// table's at the edges. Neighbours are found row by row with the column
// occupancy of the current and the previous row (O(columns) memory: a
// table of huge spans has no grid to allocate).
static bool collapse_borders(lctx* l, lbox* t, tgrid* g, uint32_t cells) {
    cbcand* orig = (cbcand*) lctx_alloc(l, sizeof(cbcand) * 4 * (cells + 1));
    cbcand* res = (cbcand*) lctx_alloc(l, sizeof(cbcand) * 4 * (cells + 1));
    lbox** box = (lbox**) lctx_alloc(l, sizeof(lbox*) * (cells + 1));
    uint32_t* occ = (uint32_t*) lctx_alloc(l, sizeof(uint32_t) * (g->ncols + 1) * 3);
    if (!orig || !res || !box || !occ) {
        return false;
    }
    uint32_t* until = occ + g->ncols + 1;  // the last row the cell in occ covers
    uint32_t* prev = until + g->ncols + 1;
    const uint32_t NONE = UINT32_MAX;
    for (uint32_t x = 0; x < g->ncols; x++) {
        occ[x] = NONE;
        until[x] = 0;
    }
    uint32_t idx = 0;
    for (uint32_t r = 0; r < g->nrows; r++) {
        for (uint32_t x = 0; x < g->ncols; x++) {
            prev[x] = occ[x];
            if (occ[x] != NONE && until[x] < r) {
                occ[x] = NONE;
            }
        }
        for (lbox* c = g->rows[r]->first; c; c = c->next, idx++) {
            box[idx] = c;
            for (int s = 0; s < 4; s++) {
                orig[idx * 4 + s] = res[idx * 4 + s] = (cbcand){c->b[s], c->st, (uint8_t) s};
            }
            for (uint32_t x = c->col; x < c->col + c->span && x < g->ncols; x++) {
                occ[x] = idx;
                until[x] = r + (c->rspan > 0 ? c->rspan - 1 : 0);
                // The cell above meets this one's top edge here.
                uint32_t a = prev[x];
                if (r > 0 && a != NONE && a != idx) {
                    res[idx * 4 + 0] = cb_pick(orig[a * 4 + 2], res[idx * 4 + 0]);
                    res[a * 4 + 2] = cb_pick(res[a * 4 + 2], orig[idx * 4 + 0]);
                }
            }
        }
        for (uint32_t x = 1; x < g->ncols; x++) {
            uint32_t a = occ[x - 1], b = occ[x];
            if (a != NONE && b != NONE && a != b) {
                res[a * 4 + 1] = cb_pick(res[a * 4 + 1], orig[b * 4 + 3]);
                res[b * 4 + 3] = cb_pick(orig[a * 4 + 1], res[b * 4 + 3]);
            }
        }
    }
    for (uint32_t i = 0; i < idx; i++) {
        lbox* c = box[i];
        if (c->cb == NULL) {
            c->cb = (lcborder*) lctx_alloc(l, sizeof(lcborder));
            if (c->cb == NULL) {
                return false;
            }
        }
        c->cb->edges = (uint8_t) ((c->col + c->span >= g->ncols ? LCB_RIGHT_EDGE : 0)
                                  | (c->row + c->rspan >= g->nrows ? LCB_BOTTOM_EDGE : 0));
        for (int s = 0; s < 4; s++) {
            cbcand w = res[i * 4 + s];
            bool edge = (s == 0 && c->row == 0) || (s == 2 && c->row + c->rspan >= g->nrows)
                        || (s == 3 && c->col == 0) || (s == 1 && c->col + c->span >= g->ncols);
            if (edge) {
                w = cb_pick(w, (cbcand){t->b[s], t->st, (uint8_t) s});
            }
            c->cb->w[s] = cb_style(w) == K_HIDDEN ? 0 : w.w;
            c->cb->st[s] = w.st;
            c->cb->side[s] = w.side;
        }
    }
    for (uint32_t r = 0; r < g->nrows; r++) {
        for (lbox* c = g->rows[r]->first; c; c = c->next) {
            for (int s = 0; s < 4; s++) {
                lu w = c->cb ? c->cb->w[s] : c->b[s];
                c->b[s] = w / 2;
                if (s == 1 || s == 2) {
                    c->b[s] = w - w / 2;
                }
            }
        }
    }
    // The table keeps half of its outer borders.
    for (int s = 0; s < 4; s++) {
        lu w = t->b[s];
        for (uint32_t r = 0; r < g->nrows; r++) {
            for (lbox* c = g->rows[r]->first; c; c = c->next) {
                bool edge = (s == 0 && c->row == 0) || (s == 2 && c->row + c->rspan >= g->nrows)
                            || (s == 3 && c->col == 0) || (s == 1 && c->col + c->span >= g->ncols);
                if (edge) {
                    w = lmax(w, c->cb ? c->cb->w[s] : c->b[s] * 2);
                }
            }
        }
        t->b[s] = (s == 1 || s == 2) ? w / 2 : w - w / 2;
    }
    for (int s = 0; s < 4; s++) {
        t->p[s] = 0;
    }
    return true;
}

static void cell_edges(lctx* l, lbox* c, lu cb_w) {
    (void) l;
    ledges(c, cb_w, NULL, NULL);
}

// hb: with collapsing borders, each cell's used borders (4 per cell, in
// row order) - its intrinsic widths count those, not its own.
static void column_widths(lctx* l, lbox* t, tgrid* g, const lu* hb) {
    for (uint32_t i = 0; i < g->ncols; i++) {
        g->cmin[i] = 0;
        g->cmax[i] = 0;
    }
    // Single-column cells first, then spanning ones spread their excess.
    for (int pass = 0; pass < 2; pass++) {
        uint32_t idx = 0;
        for (uint32_t r = 0; r < g->nrows; r++) {
            for (lbox* c = g->rows[r]->first; c; c = c->next, idx++) {
                if ((c->span == 1) != (pass == 0)) {
                    continue;
                }
                c->flags &= (uint32_t) ~LBF_INTRINSIC;
                lintrinsic(l, c);
                lu mn = c->min_w, mx = c->max_w;
                if (hb) {
                    lu delta = hb[idx * 4 + 1] + hb[idx * 4 + 3] - c->b[1] - c->b[3];
                    mn += delta;
                    mx += delta;
                }
                if (c->span == 1) {
                    g->cmin[c->col] = lmax(g->cmin[c->col], mn);
                    g->cmax[c->col] = lmax(g->cmax[c->col], mx);
                    continue;
                }
                for (int which = 0; which < 2; which++) {
                    lu have_min = (lu) (c->span - 1) * g->hs, have_max = have_min;
                    for (uint32_t i = 0; i < c->span; i++) {
                        have_min += g->cmin[c->col + i];
                        have_max += g->cmax[c->col + i];
                    }
                    lu sum_max = have_max - (lu) (c->span - 1) * g->hs;
                    lu need = (which ? mx : mn) - (which ? have_max : have_min);
                    if (need <= 0) {
                        continue;
                    }
                    lu given = 0;
                    for (uint32_t i = 0; i < c->span; i++) {
                        lu share = sum_max > 0 ? (lu) ((int64_t) need * g->cmax[c->col + i] / sum_max)
                                               : need / (lu) c->span;
                        if (i + 1 == c->span) {
                            share = need - given;
                        }
                        given += share;
                        if (which) {
                            g->cmax[c->col + i] += share;
                        } else {
                            g->cmin[c->col + i] += share;
                            g->cmax[c->col + i] = lmax(g->cmax[c->col + i], g->cmin[c->col + i]);
                        }
                    }
                }
            }
        }
    }
    for (uint32_t i = 0; i < g->ncols; i++) {
        g->cmax[i] = lmax(g->cmax[i], g->cmin[i]);
    }
    (void) t;
}

static void sums(const tgrid* g, lu* smin, lu* smax) {
    lu sp = g->ncols ? (lu) (g->ncols + 1) * g->hs : 0;
    *smin = sp;
    *smax = sp;
    for (uint32_t i = 0; i < g->ncols; i++) {
        *smin += g->cmin[i];
        *smax += g->cmax[i];
    }
}

static lu horizontal_bp(const lbox* b) {
    return b->b[1] + b->b[3] + b->p[1] + b->p[3];
}

static bool table_setup(lctx* l, lbox* t, tgrid* g, lu cb_w) {
    if (!grid_build(l, t, g)) {
        return false;
    }
    uint32_t cells = 0;
    for (uint32_t r = 0; r < g->nrows; r++) {
        for (lbox* c = g->rows[r]->first; c; c = c->next) {
            cell_edges(l, c, cb_w);
            cells++;
        }
    }
    lu* hb = NULL;
    if (g->collapse) {
        if (!collapse_borders(l, t, g, cells)) {
            return false;
        }
        hb = (lu*) lctx_alloc(l, sizeof(lu) * 4 * (cells + 1));
        if (hb == NULL) {
            return false;
        }
        uint32_t idx = 0;
        for (uint32_t r = 0; r < g->nrows; r++) {
            for (lbox* c = g->rows[r]->first; c; c = c->next, idx++) {
                for (int s = 0; s < 4; s++) {
                    hb[idx * 4 + s] = c->b[s];
                }
            }
        }
    }
    column_widths(l, t, g, hb);  // (lintrinsic resets every cell's edges)
    uint32_t idx = 0;
    for (uint32_t r = 0; r < g->nrows; r++) {
        for (lbox* c = g->rows[r]->first; c; c = c->next, idx++) {
            cell_edges(l, c, cb_w);
            if (hb) {
                for (int s = 0; s < 4; s++) {
                    c->b[s] = hb[idx * 4 + s];
                }
            }
        }
    }
    return true;
}

void ltable_intrinsic(lctx* l, lbox* t) {
    t->flags |= LBF_INTRINSIC;
    ledges(t, 0, NULL, NULL);
    tgrid g;
    if (!table_setup(l, t, &g, 0)) {
        t->min_w = t->max_w = 0;
        return;
    }
    lu smin, smax;
    sums(&g, &smin, &smax);
    lu bp = horizontal_bp(t);
    t->min_w = smin + bp;
    t->max_w = smax + bp;
    const css_value* w = &t->st->v[P_WIDTH];
    if (!(t->flags & LBF_ANON) && w->type == CV_LEN && w->pct == 0) {
        lu fw = lu_from_px(w->num);
        t->min_w = lmax(t->min_w, fw);
        t->max_w = t->min_w;
    }
    for (lbox* c = t->first; c; c = c->next) {
        if (c->kind == LB_TCAPTION) {
            lu mn, mx;
            lcontribution(l, c, &mn, &mx);
            t->min_w = lmax(t->min_w, mn);
        }
    }
}

static void shift_content(lbox* c, lu dy) {
    for (lbox* k = c->first; k; k = k->next) {
        k->y += dy;
    }
    for (lfrag* f = c->frags; f; f = f->next) {
        f->y += dy;
        f->baseline += dy;
    }
    if (c->base_first != LU_NONE) {
        c->base_first += dy;
    }
    if (c->base_last != LU_NONE) {
        c->base_last += dy;
    }
}

// Whether row r has a height of its own (the row's or a cell's).
static bool row_fixed(const tgrid* g, uint32_t r) {
    if (lspec_height(g->rows[r], -1) != LU_NONE) {
        return true;
    }
    for (const lbox* c = g->rows[r]->first; c; c = c->next) {
        if (lspec_height(c, -1) != LU_NONE) {
            return true;
        }
    }
    return false;
}

static bool in_body(const tgrid* g, uint32_t r) {
    const lbox* grp = g->rows[r]->parent;
    if (grp == NULL || (grp->flags & LBF_ANON)) {
        return true;
    }
    uint16_t d = lkw(grp, P_DISPLAY);
    return d != K_TABLE_HEADER_GROUP && d != K_TABLE_FOOTER_GROUP;
}

// A percentage height of its own (a plain percentage, not calc()), or 0.
static float pct_height_of(const lbox* b) {
    const css_value* v = &b->st->v[P_HEIGHT];
    return v->type == CV_LEN && v->num == 0 && v->pct > 0 ? v->pct : 0;
}

// A row's percentage: its own or its cells', the largest.
static float row_pct(const tgrid* g, uint32_t r) {
    float p = pct_height_of(g->rows[r]);
    for (const lbox* c = g->rows[r]->first; c; c = c->next) {
        float q = c->rspan == 1 ? pct_height_of(c) : 0;
        p = q > p ? q : p;
    }
    return p;
}

// What percentage row r still wants in a section of height sec; *left is
// the percentage not yet taken by the rows before it (100% at most).
static int64_t pct_want(const tgrid* g, const lu* rh, uint32_t r, int64_t sec, float* left) {
    float p = row_pct(g, r);
    if (p <= 0) {
        return 0;
    }
    p = p < *left ? p : *left;
    *left -= p;
    int64_t want = (int64_t) ((double) sec * p / 100.0) - rh[r];
    return want > 0 ? want : 0;
}

static bool free_row(const tgrid* g, uint32_t r) {
    return !row_fixed(g, r) && row_pct(g, r) <= 0;
}

// Rows [a, z) of one section get `extra`. Percentage rows first: each
// wants its percentage of the section's new height and gets it, or a
// share in proportion to what it wants when they want more than there is.
// The rest goes to the non-empty rows without a height of their own, in
// proportion to their heights; else to the empty ones without one,
// equally; else to all of them in proportion. The rounding goes to the
// last row that gets some.
static void distribute_rows(const tgrid* g, lu* rh, uint32_t a, uint32_t z, int64_t extra) {
    int64_t sec = extra + (int64_t) g->vs * (z - a - 1);
    for (uint32_t r = a; r < z; r++) {
        sec += rh[r];
    }
    int64_t total = 0;
    uint32_t last = a;
    float left = 100.0f;
    for (uint32_t r = a; r < z; r++) {
        int64_t w = pct_want(g, rh, r, sec, &left);
        if (w > 0) {
            total += w;
            last = r;
        }
    }
    if (total > 0) {
        int64_t given = 0;
        left = 100.0f;
        for (uint32_t r = a; r < z; r++) {
            int64_t w = pct_want(g, rh, r, sec, &left);
            if (w > 0) {
                int64_t d = total <= extra ? w : r == last ? extra - given : extra * w / total;
                rh[r] += (lu) d;
                given += d;
            }
        }
        extra -= given;
    }
    for (int pass = 0; pass < 3 && extra > 0; pass++) {
        int64_t sum = 0;
        uint32_t count = 0;
        for (uint32_t r = a; r < z; r++) {
            if (pass == 2 || (free_row(g, r) && (pass == 0 ? rh[r] > 0 : rh[r] == 0))) {
                sum += rh[r];
                count++;
                last = r;
            }
        }
        if (count == 0) {
            continue;
        }
        int64_t given = 0;
        for (uint32_t r = a; r < z; r++) {
            if (pass == 2 || (free_row(g, r) && (pass == 0 ? rh[r] > 0 : rh[r] == 0))) {
                int64_t d = r == last ? extra - given : sum > 0 ? extra * rh[r] / sum : extra / count;
                rh[r] += (lu) d;
                given += d;
            }
        }
        return;
    }
}

// The rows of r's section (its row group) end before the returned row.
static uint32_t section_end(const tgrid* g, uint32_t r) {
    uint32_t z = r + 1;
    while (z < g->nrows && g->rows[z]->parent == g->rows[r]->parent) {
        z++;
    }
    return z;
}

static int64_t section_height(const tgrid* g, const lu* rh, uint32_t a, uint32_t z) {
    int64_t h = (int64_t) g->vs * (z - a - 1);
    for (uint32_t r = a; r < z; r++) {
        h += rh[r];
    }
    return h;
}

// Blink's distribution of a table's excess height: to the body sections
// (every section when there are none) in proportion to their heights
// (equally when they have none; the rounding to the last), then within
// each to its rows (distribute_rows).
static void distribute_excess(const tgrid* g, lu* rh, int64_t extra) {
    bool any_body = false;
    for (uint32_t r = 0; r < g->nrows; r++) {
        any_body |= in_body(g, r);
    }
    int64_t total = 0;
    uint32_t count = 0, last = 0;
    for (uint32_t a = 0, z; a < g->nrows; a = z) {
        z = section_end(g, a);
        if (!any_body || in_body(g, a)) {
            total += section_height(g, rh, a, z);
            count++;
            last = a;
        }
    }
    int64_t given = 0;
    for (uint32_t a = 0, z; a < g->nrows && count > 0; a = z) {
        z = section_end(g, a);
        if (!any_body || in_body(g, a)) {
            int64_t h = section_height(g, rh, a, z);
            int64_t d = a == last ? extra - given : total > 0 ? extra * h / total : extra / count;
            given += d;
            distribute_rows(g, rh, a, z, d);
        }
    }
}

void ltable_layout(lctx* l, lbox* t, lu cb_w, lu cb_h, int mode) {
    bool aml, amr;
    ledges(t, cb_w, &aml, &amr);
    tgrid g;
    if (!table_setup(l, t, &g, cb_w)) {
        t->w = t->h = 0;
        return;
    }
    lu bp = horizontal_bp(t);
    lu smin, smax;
    sums(&g, &smin, &smax);
    // The table's width.
    const css_value* wv = &t->st->v[P_WIDTH];
    bool wauto = (t->flags & LBF_ANON) || lis_auto(wv) || (wv->type == CV_LEN && wv->pct != 0 && cb_w < 0);
    lu avail = cb_w - t->m[1] - t->m[3];
    lu content;
    if (!wauto) {
        lu w = llen(wv, t->st, cb_w, NULL);
        // Tables size their border box (Blink applies box-sizing too).
        if (t->st->v[P_BOX_SIZING].kw != K_BORDER_BOX && !g.collapse) {
            w += bp;
        }
        content = lmax(w - bp, smin);
    } else {
        content = lmax(smin, avail - bp);
        content = mode == LTABLE_FILL ? content : lmin(content, smax);
    }
    for (lbox* c = t->first; c; c = c->next) {
        if (c->kind == LB_TCAPTION) {
            lu mn, mx;
            lcontribution(l, c, &mn, &mx);
            content = lmax(content, mn - bp);
        }
    }
    // Columns.
    lu target = content - (g.ncols ? (lu) (g.ncols + 1) * g.hs : 0);
    lu sum_min = 0, sum_max = 0;
    for (uint32_t i = 0; i < g.ncols; i++) {
        sum_min += g.cmin[i];
        sum_max += g.cmax[i];
    }
    for (uint32_t i = 0; i < g.ncols; i++) {
        if (target >= sum_max) {
            lu extra = target - sum_max;
            lu share = sum_max > 0 ? (lu) ((int64_t) extra * g.cmax[i] / sum_max) : extra / (lu) g.ncols;
            g.cw[i] = g.cmax[i] + share;
        } else if (sum_max > sum_min) {
            g.cw[i] = g.cmin[i] + (lu) ((int64_t) (g.cmax[i] - g.cmin[i]) * (target - sum_min) / (sum_max - sum_min));
        } else {
            g.cw[i] = g.cmin[i];
        }
    }
    // Rounding leftovers go to the last column.
    if (g.ncols) {
        lu used = 0;
        for (uint32_t i = 0; i < g.ncols; i++) {
            used += g.cw[i];
        }
        if (target > used && target >= sum_min) {
            g.cw[g.ncols - 1] += target - used;
        }
    }
    t->w = content + bp;
    if (mode == LTABLE_BLOCK) {
        lu free = cb_w - t->w - (aml ? 0 : t->m[3]) - (amr ? 0 : t->m[1]);
        if (aml && amr) {
            free = lmax(free, 0);
            t->m[3] = free / 2;
            t->m[1] = free - t->m[3];
        } else if (aml) {
            t->m[3] = lmax(free, 0);
        } else if (amr) {
            t->m[1] = lmax(free, 0);
        } else {
            t->m[1] = cb_w - t->w - t->m[3];
        }
    }
    // Column x positions.
    lu* cx = (lu*) lctx_alloc(l, sizeof(lu) * (g.ncols + 1));
    lu* ry = (lu*) lctx_alloc(l, sizeof(lu) * (g.nrows + 1));
    lu* rh = (lu*) lctx_alloc(l, sizeof(lu) * (g.nrows + 1));
    lu* rb = (lu*) lctx_alloc(l, sizeof(lu) * (g.nrows + 1));
    if (!cx || !ry || !rh || !rb) {
        return;
    }
    cx[0] = g.hs;
    for (uint32_t i = 0; i < g.ncols; i++) {
        cx[i + 1] = cx[i] + g.cw[i] + g.hs;
    }
    // Cells: lay out at their widths; row heights and baselines.
    for (uint32_t r = 0; r < g.nrows; r++) {
        rh[r] = 0;
        rb[r] = LU_NONE;
        lbox* row = g.rows[r];
        lu spec = lspec_height(row, -1);
        if (spec != LU_NONE) {
            rh[r] = spec;
        }
    }
    for (uint32_t r = 0; r < g.nrows; r++) {
        for (lbox* c = g.rows[r]->first; c; c = c->next) {
            lu w = cx[c->col + c->span] - cx[c->col] - g.hs;
            c->w = w;
            lblock_content(l, c, -1);
            lu spec = lspec_height(c, -1);
            if (spec != LU_NONE && spec > c->h) {
                c->h = spec;
            }
            uint16_t va = lkw(c, P_VERTICAL_ALIGN);
            if (c->rspan == 1 && va != K_TOP && va != K_MIDDLE && va != K_BOTTOM) {
                lu base = c->base_first != LU_NONE ? c->base_first : c->h - c->b[2] - c->p[2];
                rb[r] = rb[r] == LU_NONE ? base : lmax(rb[r], base);
            }
        }
    }
    for (uint32_t r = 0; r < g.nrows; r++) {
        for (lbox* c = g.rows[r]->first; c; c = c->next) {
            if (c->rspan != 1) {
                continue;
            }
            lu need = c->h;
            uint16_t va = lkw(c, P_VERTICAL_ALIGN);
            if (va != K_TOP && va != K_MIDDLE && va != K_BOTTOM && rb[r] != LU_NONE) {
                lu base = c->base_first != LU_NONE ? c->base_first : c->h - c->b[2] - c->p[2];
                need = c->h + (rb[r] - base);
            }
            rh[r] = lmax(rh[r], need);
        }
    }
    // Row-spanning cells stretch their last row.
    for (uint32_t r = 0; r < g.nrows; r++) {
        for (lbox* c = g.rows[r]->first; c; c = c->next) {
            if (c->rspan <= 1) {
                continue;
            }
            uint32_t last = r + c->rspan - 1;
            lu have = (lu) (c->rspan - 1) * g.vs;
            for (uint32_t q = r; q <= last && q < g.nrows; q++) {
                have += rh[q];
            }
            if (c->h > have && last < g.nrows) {
                rh[last] += c->h - have;
            }
        }
    }
    // A specified height taller than the rows: the excess goes to the rows.
    lu tspec = lspec_height(t, cb_h);
    if (tspec != LU_NONE && g.nrows > 0) {
        int64_t need = (int64_t) lvbp(t) + (int64_t) g.vs * (g.nrows + 1);
        for (uint32_t r = 0; r < g.nrows; r++) {
            need += rh[r];
        }
        if ((int64_t) tspec > need) {
            distribute_excess(&g, rh, (int64_t) tspec - need);
        }
    }
    // Captions above (caption-side: top) and below.
    lu y = 0;
    lu table_top = 0;
    for (lbox* c = t->first; c; c = c->next) {
        if (c->kind == LB_TCAPTION && lkw(c, P_CAPTION_SIDE) != K_BOTTOM) {
            lblock_width(l, c, t->w);
            lblock_content(l, c, -1);
            c->x = c->m[3];
            y += c->m[0];
            c->y = y;
            y += c->h + c->m[2];
        }
    }
    table_top = y;
    lu inner_top = table_top + t->b[0] + t->p[0];
    lu inner_left = t->b[3] + t->p[3];
    ry[0] = inner_top + g.vs;
    for (uint32_t r = 0; r < g.nrows; r++) {
        ry[r + 1] = ry[r] + rh[r] + g.vs;
    }
    lu grid_bottom = g.nrows ? ry[g.nrows] : inner_top + (g.ncols ? g.vs : 0);
    // Place cells (relative to their row), rows (relative to their group),
    // groups (relative to the table).
    for (lbox* grp = t->first; grp; grp = grp->next) {
        if (grp->kind != LB_TGROUP) {
            continue;
        }
        lu gtop = LU_NONE, gbot = 0;
        for (lbox* row = grp->first; row; row = row->next) {
            uint32_t r = row->row;
            row->x = inner_left + g.hs;
            row->w = g.ncols ? cx[g.ncols] - g.hs - g.hs : 0;
            row->h = rh[r];
            lu rtop = ry[r];
            gtop = gtop == LU_NONE ? rtop : lmin(gtop, rtop);
            gbot = lmax(gbot, rtop + rh[r]);
            for (lbox* c = row->first; c; c = c->next) {
                uint32_t last = r + c->rspan - 1;
                if (last >= g.nrows) {
                    last = g.nrows - 1;
                }
                lu h = ry[last] + rh[last] - ry[r];
                // Aligned is its content, not a height it was given.
                lu content_h = lmin(c->auto_h, c->h);
                lu dy = 0;
                uint16_t va = lkw(c, P_VERTICAL_ALIGN);
                if (va == K_MIDDLE) {
                    dy = (h - content_h) / 2;
                } else if (va == K_BOTTOM) {
                    dy = h - content_h;
                } else if (va != K_TOP && c->rspan == 1 && rb[r] != LU_NONE) {
                    lu base = c->base_first != LU_NONE ? c->base_first : c->h - c->b[2] - c->p[2];
                    dy = rb[r] - base;
                }
                if (dy != 0) {
                    shift_content(c, dy);
                }
                c->h = h;
                c->x = cx[c->col] - g.hs;  // relative to the row's border box
                c->y = 0;
            }
            row->y = rtop;  // relative to the table for now
        }
        if (gtop == LU_NONE) {
            gtop = inner_top;
            gbot = inner_top;
        }
        grp->x = inner_left + g.hs;
        grp->w = g.ncols ? cx[g.ncols] - g.hs - g.hs : 0;
        grp->y = gtop;
        grp->h = gbot - gtop;
        for (lbox* row = grp->first; row; row = row->next) {
            row->x -= grp->x;
            row->y -= grp->y;
        }
    }
    lu table_h = grid_bottom - table_top + t->b[2] + t->p[2];
    lu spec = lspec_height(t, cb_h);
    if (spec != LU_NONE && spec > table_h) {
        table_h = spec;
    }
    y = table_top + table_h;
    for (lbox* c = t->first; c; c = c->next) {
        if (c->kind == LB_TCAPTION && lkw(c, P_CAPTION_SIDE) == K_BOTTOM) {
            lblock_width(l, c, t->w);
            lblock_content(l, c, -1);
            c->x = c->m[3];
            y += c->m[0];
            c->y = y;
            y += c->h + c->m[2];
        }
    }
    t->h = y;
    t->mt = lstrut_of(t->m[0]);
    t->mb = lstrut_of(t->m[2]);
    t->flags &= (uint32_t) ~LBF_COLLAPSE_THROUGH;
    // Baseline: the first row's.
    t->base_first = LU_NONE;
    t->base_last = LU_NONE;
    if (g.nrows) {
        lu b0 = rb[0] != LU_NONE ? rb[0] : rh[0];
        t->base_first = ry[0] + b0;
        t->base_last = t->base_first;
    }
}
