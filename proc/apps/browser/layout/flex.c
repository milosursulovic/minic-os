// Flexible box layout (CSS Flexbox 1, section 9) for display: flex and
// inline-flex, with Blink's arithmetic where it shows: free space is
// shared out in floats and rounded per item (LayoutUnit::FromFloatRound),
// content distribution divides LayoutUnits (truncating), and a sum of
// flex factors below 1 takes that fraction of the initial free space.
//
// The items live in lctx.flex (a stack: a nested flex container pushes
// above its parent's items and pops them), so every pointer into it is
// fetched again after anything that may lay out another box.

#include "lbox.h"

#define LU_BIG (INT32_MAX / 4)

typedef struct {
    lbox* box;
    int32_t order;
    float grow, shrink;
    lu base, hyp, min, max, target;  // main axis, content box
    lu extra;                        // main axis: borders, paddings and margins
    lu cross;                        // the border-box cross size
    lu ascent;                       // the baseline below the cross-start margin edge
    lu ldesc;                        // last baseline: the cross-end margin edge below it
    lu viol;                         // resolving: clamped minus unclamped size
    uint16_t align;                  // align-self, resolved
    bool frozen, stretch;
    bool ratio_w;                    // a column's replaced item: its auto width follows its height
    bool am_s, am_e, ac_s, ac_e;     // auto margins, main / cross axis (start: left or top)
    bool last;                       // align-self: last baseline
} fitem;

typedef struct {
    uint32_t a, z;  // items [a, z)
    lu cross, pos, max_ascent, max_ldesc, max_lasc;
    uint32_t pad;   // a multiple of 8 bytes: nested containers' items follow
} fline;

_Static_assert(sizeof(fitem) % 8 == 0 && sizeof(fline) % 8 == 0, "lctx.flex keeps 8-byte alignment");

static fitem* items_of(lctx* l, uint32_t base) {
    return (fitem*) (l->flex.p + base);
}

static fline* lines_of(lctx* l, uint32_t base) {
    return (fline*) (l->flex.p + base);
}

static bool column(const lbox* b) {
    uint16_t d = lkw(b, P_FLEX_DIRECTION);
    return d == K_COLUMN || d == K_COLUMN_REVERSE;
}

static bool reversed(const lbox* b) {
    uint16_t d = lkw(b, P_FLEX_DIRECTION);
    return d == K_ROW_REVERSE || d == K_COLUMN_REVERSE;
}

static lu gap_value(const lbox* b, int p, lu basis) {
    const css_value* v = &b->st->v[p];
    if (v->type != CV_LEN && v->type != CV_CALC) {
        return 0;  // normal
    }
    if ((v->type == CV_CALC || v->pct != 0) && basis < 0) {
        return 0;
    }
    return lmax(llen(v, b->st, basis, NULL), 0);
}

static uint16_t align_items(const lbox* b) {
    uint16_t a = lkw(b, P_ALIGN_ITEMS);
    return a == K_NORMAL || a == 0 ? K_STRETCH : a;
}

static uint16_t align_of(const lbox* b, const lbox* c) {
    uint16_t a = (c->flags & LBF_ANON) ? K_AUTO : lkw(c, P_ALIGN_SELF);
    if (a == K_AUTO || a == 0) {
        return align_items(b);
    }
    return a == K_NORMAL ? K_STRETCH : a;
}

// Whether align_of's alignment is last baseline.
static bool align_last(const lbox* b, const lbox* c) {
    const css_value* v = (c->flags & LBF_ANON) ? NULL : &c->st->v[P_ALIGN_SELF];
    if (v == NULL || v->type != CV_KW || v->kw == K_AUTO) {
        v = &b->st->v[P_ALIGN_ITEMS];
    }
    return v->type == CV_KW && v->kw == K_BASELINE && (v->n & CSS_ALIGN_LAST);
}

static bool pct_height(const lbox* c) {
    const int props[3] = {P_HEIGHT, P_MIN_HEIGHT, P_MAX_HEIGHT};
    for (int k = 0; k < 3; k++) {
        const css_value* v = &c->st->v[props[k]];
        if (v->type == CV_CALC || (v->type == CV_LEN && v->pct != 0)) {
            return true;
        }
    }
    return false;
}

// Whether c's content may change with its height (so a new height needs
// a new layout, not just a new size): a flex container, or children with
// percentage heights.
static bool depends_on_height(const lbox* c) {
    if (c->kind == LB_TABLE) {
        return true;  // its rows grow
    }
    if (c->kind != LB_BLOCK) {
        return false;
    }
    if (c->flags & LBF_FLEX) {
        return true;
    }
    for (const lbox* k = c->first; k; k = k->next) {
        if (!(k->flags & LBF_ANON) && k->kind != LB_TEXT && pct_height(k)) {
            return true;
        }
    }
    return false;
}

// Lays out item c at border-box width w.
static void layout_at_width(lctx* l, lbox* c, lu w, lu cw, lu cb_h) {
    if (c->kind == LB_REPLACED) {
        lu rw, rh;
        lreplaced_box(l, c, cw, cb_h, &rw, &rh);
        ledges(c, cw, NULL, NULL);
        // An auto height follows the used width through the aspect ratio.
        lu t = lspec_height(c, cb_h) == LU_NONE ? lreplaced_transfer(c, w, true) : LU_NONE;
        c->w = w;
        c->h = t != LU_NONE ? lclamp_height(c, t, cb_h) : rh;
        c->base_first = c->base_last = LU_NONE;
        return;
    }
    if (c->kind == LB_TABLE) {
        ltable_layout(l, c, w + c->m[1] + c->m[3], cb_h, LTABLE_INLINE);
        ledges(c, cw, NULL, NULL);
        return;  // a table is at least as wide as its columns
    }
    c->w = w;
    lblock_content(l, c, cb_h);
}

// Gives item c the border-box height h, laying it out again if that
// matters and the budget allows.
static void set_height(lctx* l, lbox* c, lu h, lu cw, lu cb_h) {
    if (h == c->h) {
        return;
    }
    if (depends_on_height(c) && lmay_relayout(l)) {
        c->flags |= LBF_FIXED_H;
        c->forced_h = h;
        if (c->kind == LB_TABLE) {
            ltable_layout(l, c, c->w + c->m[1] + c->m[3], cb_h, LTABLE_INLINE);
            ledges(c, cw, NULL, NULL);
        } else {
            lblock_content(l, c, cb_h);
        }
        c->flags &= (uint32_t) ~LBF_FIXED_H;
    }
    c->h = h;
}

static void sort_items(fitem* a, fitem* tmp, uint32_t n) {
    for (uint32_t w = 1; w < n; w *= 2) {
        for (uint32_t lo = 0; lo < n; lo += 2 * w) {
            uint32_t mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n;
            uint32_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                tmp[k++] = a[j].order < a[i].order ? a[j++] : a[i++];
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

// Flex base size, hypothetical main size and min/max of item k (section
// 9.2 step 3, 4.5's automatic minimum). A column item is laid out here, at
// its cross size, for its content height.
static void setup_item(lctx* l, lbox* b, uint32_t base, uint32_t k, lu cw, lu def_h, bool row, bool single) {
    lbox* c = items_of(l, base)[k].box;
    bool anon = (c->flags & LBF_ANON) != 0;
    lintrinsic(l, c);  // first: it resets c's edges
    bool aml, amr;
    ledges(c, cw, &aml, &amr);
    bool amt = !anon && lis_auto(&c->st->v[P_MARGIN_TOP]), amb = !anon && lis_auto(&c->st->v[P_MARGIN_BOTTOM]);
    uint16_t align = align_of(b, c);
    const css_value* fb = &c->st->v[P_FLEX_BASIS];
    bool box_sizing = c->st->v[P_BOX_SIZING].kw == K_BORDER_BOX;
    bool clip = (c->flags & LBF_CLIP) != 0;
    lu basis = LU_NONE, content, min, max;
    lu mbp;
    bool stretch = false;
    if (row) {
        mbp = lhbp(c);
        lu wv = anon ? LU_NONE : lwidth_value(l, c, P_WIDTH, cw);
        if (!anon && fb->type == CV_KW) {
            if (fb->kw == K_AUTO && wv != LU_NONE) {
                basis = wv - mbp;
            }
        } else if (!anon) {
            basis = llen(fb, c->st, cw, NULL) - (box_sizing ? mbp : 0);
        }
        lu cmin;
        if (c->kind == LB_REPLACED) {
            lu rw, rh;
            lreplaced_box(l, c, cw, def_h, &rw, &rh);
            ledges(c, cw, NULL, NULL);
            content = cmin = rw - mbp;
            if (wv != LU_NONE) {
                // The content size suggestion is its natural width (or the
                // one its height gives), not the specified one.
                lu hv = lspec_height(c, def_h);
                lu t = hv != LU_NONE ? lreplaced_transfer(c, lclamp_height(c, hv, def_h), false) : LU_NONE;
                if (t != LU_NONE) {
                    cmin = t - mbp;
                } else if (c->img) {
                    cmin = (lu) c->img->w * LU_ONE;
                }
            }
            // Stretched to a definite cross size, an auto width follows it.
            if (wv == LU_NONE && single && def_h >= 0 && align == K_STRETCH && !amt && !amb
                && lspec_height(c, def_h) == LU_NONE) {
                lu t = lreplaced_transfer(c, lclamp_height(c, def_h - c->m[0] - c->m[2], def_h), false);
                if (t != LU_NONE) {
                    content = t - mbp;
                }
            }
        } else {
            content = c->max_w - mbp;
            cmin = (c->kind == LB_BLOCK ? c->cmin_w : c->min_w) - mbp;
        }
        lu mx = anon ? LU_NONE : lwidth_value(l, c, P_MAX_WIDTH, cw);
        max = mx == LU_NONE ? LU_BIG : lmax(mx - mbp, 0);
        const css_value* mv = &c->st->v[P_MIN_WIDTH];
        if (!anon && !(mv->type == CV_KW && mv->kw == K_AUTO)) {
            lu mn = lwidth_value(l, c, P_MIN_WIDTH, cw);
            min = mn == LU_NONE ? 0 : lmax(mn - mbp, 0);
        } else if (clip) {
            min = 0;
        } else {
            min = wv != LU_NONE ? lmin(cmin, wv - mbp) : cmin;
            min = lmax(lmin(min, max), 0);
        }
    } else {
        mbp = lvbp(c);
        // Its width first: stretched, specified or fit-content.
        lu wv = anon ? LU_NONE : lwidth_value(l, c, P_WIDTH, cw);
        stretch = align == K_STRETCH && !aml && !amr && wv == LU_NONE;
        lu w;
        if (c->kind == LB_REPLACED) {
            lu rw, rh;
            lreplaced_box(l, c, cw, def_h, &rw, &rh);
            ledges(c, cw, NULL, NULL);
            w = stretch && single ? lclamp_width(l, c, cw - c->m[1] - c->m[3], cw) : rw;
        } else if (stretch && single) {
            w = lclamp_width(l, c, cw - c->m[1] - c->m[3], cw);
        } else if (wv != LU_NONE) {
            w = lclamp_width(l, c, wv, cw);
        } else {
            lu avail = cw - c->m[1] - c->m[3];
            w = lclamp_width(l, c, lmin(lmax(c->min_w, avail), c->max_w), cw);
        }
        layout_at_width(l, c, w, cw, def_h);
        content = lmax((c->kind == LB_BLOCK ? c->auto_h : c->h) - mbp, 0);
        lu hv = anon ? LU_NONE : lspec_height(c, def_h);
        if (!anon && fb->type == CV_KW) {
            if (fb->kw == K_AUTO && hv != LU_NONE) {
                basis = hv - mbp;
            }
        } else if (!anon && !((fb->type == CV_CALC || fb->pct != 0) && def_h < 0)) {
            basis = llen(fb, c->st, def_h, NULL) - (box_sizing ? mbp : 0);
        }
        lu mx = anon ? LU_NONE : lheight_limit(c, P_MAX_HEIGHT, def_h);
        max = mx == LU_NONE ? LU_BIG : lmax(mx - mbp, 0);
        const css_value* mv = &c->st->v[P_MIN_HEIGHT];
        if (!anon && !(mv->type == CV_KW && mv->kw == K_AUTO)) {
            lu mn = lheight_limit(c, P_MIN_HEIGHT, def_h);
            min = mn == LU_NONE ? 0 : lmax(mn - mbp, 0);
        } else if (clip) {
            min = 0;
        } else {
            min = hv != LU_NONE ? lmin(content, hv - mbp) : content;
            min = lmax(lmin(min, max), 0);
        }
        stretch = stretch && !single;  // stretched to its line later
    }
    fitem* it = &items_of(l, base)[k];
    it->grow = anon ? 0.0f : c->st->v[P_FLEX_GROW].num;
    it->shrink = anon ? 1.0f : c->st->v[P_FLEX_SHRINK].num;
    it->align = align;
    it->last = align == K_BASELINE && align_last(b, c);
    it->stretch = stretch;
    it->ratio_w = !row && c->kind == LB_REPLACED && !anon && lwidth_value(l, c, P_WIDTH, cw) == LU_NONE
                  && !(align == K_STRETCH && !aml && !amr);
    it->am_s = row ? aml : amt;
    it->am_e = row ? amr : amb;
    it->ac_s = row ? amt : aml;
    it->ac_e = row ? amb : amr;
    it->base = lmax(basis != LU_NONE ? basis : content, 0);
    it->min = min;
    it->max = max;
    it->hyp = lmax(lmin(it->base, max), min);
    it->extra = mbp + (row ? c->m[1] + c->m[3] : c->m[0] + c->m[2]);
}

// Resolves the flexible lengths of items [a, z) in a main size avail
// (section 9.7); leaves the content-box main sizes in target.
static void resolve_line(fitem* it, uint32_t a, uint32_t z, lu avail, int64_t gaps) {
    int64_t sum = gaps;
    for (uint32_t k = a; k < z; k++) {
        sum += it[k].extra + it[k].hyp;
    }
    bool grow = sum < avail;
    for (uint32_t k = a; k < z; k++) {
        fitem* f = &it[k];
        f->target = f->hyp;
        float factor = grow ? f->grow : f->shrink;
        f->frozen = factor == 0.0f || (grow && f->base > f->hyp) || (!grow && f->base < f->hyp);
    }
    int64_t initial = avail - gaps;
    for (uint32_t k = a; k < z; k++) {
        initial -= it[k].extra + (it[k].frozen ? it[k].target : it[k].base);
    }
    for (uint32_t round = 0; round <= z - a; round++) {
        int64_t remaining = avail - gaps;
        double sum_factors = 0, sum_scaled = 0;
        bool any = false;
        for (uint32_t k = a; k < z; k++) {
            const fitem* f = &it[k];
            remaining -= f->extra + (f->frozen ? f->target : f->base);
            if (!f->frozen) {
                any = true;
                sum_factors += grow ? f->grow : f->shrink;
                sum_scaled += (double) (f->shrink * ((float) f->base / 64.0f));
            }
        }
        if (!any) {
            break;
        }
        if (sum_factors > 0 && sum_factors < 1) {
            int64_t frac = (int64_t) ((double) initial / 64.0 * sum_factors * 64.0);
            if ((frac < 0 ? -frac : frac) < (remaining < 0 ? -remaining : remaining)) {
                remaining = frac;
            }
        }
        int64_t violation = 0;
        double acc = 0;     // the shares so far, in px
        int64_t given = 0;  // ... snapped to LayoutUnits
        for (uint32_t k = a; k < z; k++) {
            fitem* f = &it[k];
            if (f->frozen) {
                continue;
            }
            double extra = 0;
            if (remaining > 0 && grow && sum_factors > 0) {
                extra = (double) ((float) remaining / 64.0f * f->grow) / sum_factors;
            } else if (remaining < 0 && !grow && sum_scaled > 0) {
                extra = (double) ((float) remaining / 64.0f * f->shrink * ((float) f->base / 64.0f)) / sum_scaled;
            }
            // Each share ends where the running total snaps down to a
            // LayoutUnit, so the shares add up to the free space exactly.
            acc += extra;
            double end = acc * 64.0;
            int64_t snapped = (int64_t) end;
            if ((double) snapped > end) {
                snapped--;
            }
            int64_t size = f->base + (snapped - given);
            given = snapped;
            int64_t adj = size;
            if (adj > f->max) {
                adj = f->max;
            }
            if (adj < f->min) {
                adj = f->min;
            }
            if (adj < 0) {
                adj = 0;
            }
            f->target = (lu) adj;
            f->viol = (lu) (adj - size);
            violation += adj - size;
        }
        for (uint32_t k = a; k < z; k++) {
            fitem* f = &it[k];
            if (!f->frozen && (violation == 0 || (violation > 0 && f->viol > 0) || (violation < 0 && f->viol < 0))) {
                f->frozen = true;
            }
        }
    }
}

// Where content distribution puts the first item and the space between
// items: kw for n items in free space.
static void distribute(uint16_t kw, lu free, uint32_t n, lu* initial, lu* between) {
    *initial = 0;
    *between = 0;
    switch (kw) {
    case K_FLEX_END:
        *initial = free;
        break;
    case K_CENTER:
        *initial = free / 2;
        break;
    case K_SPACE_BETWEEN:
        if (free > 0 && n > 1) {
            *between = free / (lu) (n - 1);
        }
        break;
    case K_SPACE_AROUND:
        if (free > 0 && n > 0) {
            *initial = free / (lu) (2 * n);
            *between = free / (lu) n;
        } else {
            *initial = free / 2;
        }
        break;
    case K_SPACE_EVENLY:
        if (free > 0) {
            *initial = *between = free / (lu) (n + 1);
        } else {
            *initial = free / 2;
        }
        break;
    default:
        break;
    }
}

// justify-content / align-content as flex-start, flex-end, center or a
// space-* value; rev: the axis runs against the physical one.
static uint16_t flex_relative(uint16_t kw, bool rev, bool row_main) {
    switch (kw) {
    case K_START:
        return rev ? K_FLEX_END : K_FLEX_START;
    case K_END:
        return rev ? K_FLEX_START : K_FLEX_END;
    case K_LEFT:
        return row_main && rev ? K_FLEX_END : K_FLEX_START;
    case K_RIGHT:
        return !row_main ? K_FLEX_START : rev ? K_FLEX_START : K_FLEX_END;
    case K_FLEX_END:
    case K_CENTER:
    case K_SPACE_BETWEEN:
    case K_SPACE_AROUND:
    case K_SPACE_EVENLY:
        return kw;
    default:
        return K_FLEX_START;
    }
}

lu lflex_layout(lctx* l, lbox* b, lu cw, lu cb_h) {
    bool row = !column(b), rev = reversed(b);
    uint16_t wk = lkw(b, P_FLEX_WRAP);
    bool single = wk != K_WRAP && wk != K_WRAP_REVERSE, wrap_rev = wk == K_WRAP_REVERSE;
    lu vbp = lvbp(b);
    lu spec = lspec_height(b, cb_h);
    lu def_h = spec != LU_NONE ? lmax(lclamp_height(b, spec, cb_h) - vbp, 0) : -1;  // the definite content height
    lu col_gap = gap_value(b, P_COLUMN_GAP, cw), row_gap = gap_value(b, P_ROW_GAP, def_h);
    lu main_gap = row ? col_gap : row_gap, cross_gap = row ? row_gap : col_gap;
    lu left = b->b[3] + b->p[3], top = b->b[0] + b->p[0];
    b->base_first = b->base_last = LU_NONE;

    uint32_t base = l->flex.len, n = 0;
    for (lbox* c = b->first; c; c = c->next) {
        if (loof(c)) {
            c->x = left;  // static position: the content box's start
            c->y = top;
            continue;
        }
        fitem f = {0};
        f.box = c;
        f.order = (c->flags & LBF_ANON) ? 0 : (int32_t) c->st->v[P_ORDER].num;
        if (!hbuf_push(&l->flex, &f, sizeof f)) {
            l->oom = true;
            l->flex.len = base;
            return 0;
        }
        n++;
    }
    if (n > 1) {
        bool ordered = true;
        for (uint32_t k = 1; k < n && ordered; k++) {
            ordered = items_of(l, base)[k - 1].order <= items_of(l, base)[k].order;
        }
        if (!ordered) {
            if (!hbuf_reserve(&l->flex, n * (uint32_t) sizeof(fitem))) {
                l->oom = true;
                l->flex.len = base;
                return 0;
            }
            sort_items(items_of(l, base), items_of(l, base) + n, n);
        }
    }
    for (uint32_t k = 0; k < n && !l->oom; k++) {
        setup_item(l, b, base, k, cw, def_h, row, single);
    }
    if (l->oom) {
        l->flex.len = base;
        return 0;
    }

    // Lines (section 9.3).
    lu main_limit = row ? cw : def_h;
    if (!row && def_h < 0) {
        // An indefinite height breaks at max-height (min-height winning).
        lu lim = lclamp_height(b, LU_BIG, cb_h);
        main_limit = lim >= LU_BIG ? LU_BIG : lmax(lim - vbp, 0);
    }
    uint32_t lbase = l->flex.len, nl = 0;
    int64_t widest = 0;  // the longest line's hypothetical main size
    for (uint32_t k = 0; k < n;) {
        fline ln = {0};
        ln.a = k;
        int64_t sum = 0;
        do {
            const fitem* f = &items_of(l, base)[k];
            int64_t outer = (int64_t) f->extra + f->hyp;
            if (!single && k > ln.a && sum + main_gap + outer > main_limit) {
                break;
            }
            sum += (k > ln.a ? main_gap : 0) + outer;
            k++;
        } while (k < n);
        ln.z = k;
        widest = sum > widest ? sum : widest;
        if (!hbuf_push(&l->flex, &ln, sizeof ln)) {
            l->oom = true;
            l->flex.len = base;
            return 0;
        }
        nl++;
    }
    lu main_size = row ? cw : def_h;
    if (!row && def_h < 0) {
        lu w = widest > LU_BIG ? LU_BIG : (lu) widest;
        main_size = lmax(lclamp_height(b, w + vbp, cb_h) - vbp, 0);
    }

    // Main sizes, then each item at its main size for its cross size.
    for (uint32_t i = 0; i < nl; i++) {
        fline* ln = &lines_of(l, lbase)[i];
        resolve_line(items_of(l, base), ln->a, ln->z, main_size, (int64_t) main_gap * (ln->z - ln->a - 1));
    }
    for (uint32_t k = 0; k < n && !l->oom; k++) {
        fitem* f = &items_of(l, base)[k];
        lbox* c = f->box;
        lu used = f->target + (row ? lhbp(c) : lvbp(c));
        if (row) {
            layout_at_width(l, c, used, cw, def_h);
        } else {
            set_height(l, c, used, cw, def_h);
            lu t = f->ratio_w ? lreplaced_transfer(c, used, false) : LU_NONE;
            if (t != LU_NONE) {
                c->w = lclamp_width(l, c, t, cw);
            }
        }
        f = &items_of(l, base)[k];
        f->cross = row ? c->h : c->w;
        f->ascent = c->m[0] + (c->base_first != LU_NONE ? c->base_first : c->h);
        f->ldesc = c->m[2] + (c->base_last != LU_NONE ? c->h - c->base_last : 0);
    }

    // Line cross sizes (9.4).
    int64_t lines_sum = 0;
    for (uint32_t i = 0; i < nl; i++) {
        fline* ln = &lines_of(l, lbase)[i];
        lu mx = 0, asc = 0, desc = 0, lasc = 0, ldesc = 0;
        for (uint32_t k = ln->a; k < ln->z; k++) {
            const fitem* f = &items_of(l, base)[k];
            const lbox* c = f->box;
            lu outer = f->cross + (row ? c->m[0] + c->m[2] : c->m[1] + c->m[3]);
            if (row && f->align == K_BASELINE && !f->ac_s && !f->ac_e && f->last) {
                ldesc = lmax(ldesc, f->ldesc);
                lasc = lmax(lasc, outer - f->ldesc);
            } else if (row && f->align == K_BASELINE && !f->ac_s && !f->ac_e) {
                asc = lmax(asc, f->ascent);
                desc = lmax(desc, outer - f->ascent);
            } else {
                mx = lmax(mx, outer);
            }
        }
        ln->cross = lmax(lmax(mx, asc + desc), lasc + ldesc);
        ln->max_ascent = asc;
        ln->max_ldesc = ldesc;
        ln->max_lasc = lasc;
        lines_sum += ln->cross;
    }
    lu cross_size;
    if (single && nl > 0) {
        fline* ln = lines_of(l, lbase);
        if (!row) {
            ln->cross = cw;
        } else if (def_h >= 0) {
            ln->cross = def_h;
        } else {
            ln->cross = lmax(lclamp_height(b, ln->cross + vbp, cb_h) - vbp, 0);
        }
        cross_size = ln->cross;
    } else if (!row) {
        cross_size = cw;
    } else if (def_h >= 0) {
        cross_size = def_h;
    } else {
        int64_t s = lines_sum + (int64_t) cross_gap * (nl > 0 ? nl - 1 : 0);
        cross_size = lmax(lclamp_height(b, (s > LU_BIG ? LU_BIG : (lu) s) + vbp, cb_h) - vbp, 0);
    }

    // align-content (9.4 step 15, 9.6).
    lu cpos = 0, cbetween = cross_gap;
    if (!single && nl > 0) {
        int64_t free64 = (int64_t) cross_size - lines_sum - (int64_t) cross_gap * (nl - 1);
        lu free = free64 > LU_BIG ? LU_BIG : free64 < -LU_BIG ? -LU_BIG : (lu) free64;
        uint16_t ac = lkw(b, P_ALIGN_CONTENT);
        if ((ac == K_NORMAL || ac == K_STRETCH || ac == 0) && free > 0) {
            // Each line's share ends where the running total rounds to.
            int64_t prev = 0;
            for (uint32_t i = 0; i < nl; i++) {
                int64_t upto = ((int64_t) free * (i + 1) * 2 + nl) / (2 * (int64_t) nl);
                lines_of(l, lbase)[i].cross += (lu) (upto - prev);
                prev = upto;
            }
        } else {
            uint16_t kw = flex_relative(ac, false, !row);
            if (wrap_rev && (ac == K_START || ac == K_END)) {
                kw = ac == K_START ? K_FLEX_END : K_FLEX_START;
            }
            lu between;
            distribute(kw, free, nl, &cpos, &between);
            cbetween += between;
        }
    }
    for (uint32_t i = 0; i < nl; i++) {
        fline* ln = &lines_of(l, lbase)[i];
        ln->pos = cpos;
        cpos += ln->cross + cbetween;
    }

    // Stretched items (9.4 step 11).
    for (uint32_t i = 0; i < nl && !l->oom; i++) {
        fline ln = lines_of(l, lbase)[i];
        for (uint32_t k = ln.a; k < ln.z; k++) {
            fitem* f = &items_of(l, base)[k];
            lbox* c = f->box;
            if (f->align != K_STRETCH || f->ac_s || f->ac_e) {
                continue;
            }
            if (row) {
                if (!(c->flags & LBF_ANON) && lspec_height(c, def_h) != LU_NONE) {
                    continue;
                }
                lu h = lclamp_height(c, ln.cross - c->m[0] - c->m[2], def_h);
                set_height(l, c, h, cw, def_h);
            } else {
                if (!f->stretch) {
                    continue;
                }
                lu w = lclamp_width(l, c, ln.cross - c->m[1] - c->m[3], cw);
                if (w != c->w) {
                    lu h = c->h;
                    if (lmay_relayout(l)) {
                        layout_at_width(l, c, w, cw, def_h);
                        set_height(l, c, h, cw, def_h);
                    }
                    c->w = w;
                }
            }
            f = &items_of(l, base)[k];
            f->cross = row ? c->h : c->w;
        }
    }

    // Positions: main axis (9.5), cross axis (9.6).
    uint16_t jc = flex_relative(lkw(b, P_JUSTIFY_CONTENT), rev, row);
    for (uint32_t i = 0; i < nl; i++) {
        fline ln = lines_of(l, lbase)[i];
        int64_t used = (int64_t) main_gap * (ln.z - ln.a - 1);
        uint32_t autos = 0;
        for (uint32_t k = ln.a; k < ln.z; k++) {
            const fitem* f = &items_of(l, base)[k];
            used += f->extra + f->target;
            autos += f->am_s + f->am_e;
        }
        int64_t free64 = (int64_t) main_size - used;
        lu free = free64 > LU_BIG ? LU_BIG : free64 < -LU_BIG ? -LU_BIG : (lu) free64;
        lu pos = 0, between = 0;
        if (free > 0 && autos > 0) {
            lu each = free / (lu) autos;
            for (uint32_t k = ln.a; k < ln.z; k++) {
                fitem* f = &items_of(l, base)[k];
                lbox* c = f->box;
                if (f->am_s) {
                    c->m[row ? 3 : 0] += each;
                    f->extra += each;
                }
                if (f->am_e) {
                    c->m[row ? 1 : 2] += each;
                    f->extra += each;
                }
            }
        } else {
            distribute(jc, free, ln.z - ln.a, &pos, &between);
        }
        lu line_phys = wrap_rev ? cross_size - ln.pos - ln.cross : ln.pos;
        for (uint32_t k = ln.a; k < ln.z; k++) {
            fitem* f = &items_of(l, base)[k];
            lbox* c = f->box;
            lu outer = f->extra + f->target;
            lu phys = rev ? main_size - pos - outer : pos;
            pos += outer + main_gap + between;
            // Cross axis.
            lu outer_c = f->cross + (row ? c->m[0] + c->m[2] : c->m[1] + c->m[3]);
            lu cfree = ln.cross - outer_c;
            lu off = 0;
            if (f->ac_s || f->ac_e) {
                if (cfree > 0) {
                    off = f->ac_s && f->ac_e ? cfree / 2 : f->ac_s ? cfree : 0;
                    if (f->ac_s) {
                        c->m[row ? 0 : 3] += off;
                    }
                    if (f->ac_e) {
                        c->m[row ? 2 : 1] += cfree - off;
                    }
                    off = 0;  // the margins hold it now
                }
            } else {
                uint16_t a = f->align;
                if (a == K_START || a == K_SELF_START) {
                    a = wrap_rev ? K_FLEX_END : K_FLEX_START;
                } else if (a == K_END || a == K_SELF_END) {
                    a = wrap_rev ? K_FLEX_START : K_FLEX_END;
                }
                if (a == K_BASELINE && !row) {
                    a = K_FLEX_START;
                }
                switch (a) {
                case K_FLEX_END:
                    off = cfree;
                    break;
                case K_CENTER:
                    off = cfree / 2;
                    break;
                case K_BASELINE:
                    if (f->last && wrap_rev) {
                        // Aligned at the cross end (the top), by the last baselines.
                        lu outer = f->cross + c->m[0] + c->m[2];
                        off = cfree - (ln.max_lasc - (outer - f->ldesc));
                    } else {
                        off = f->last ? cfree - (ln.max_ldesc - f->ldesc) : ln.max_ascent - f->ascent;
                    }
                    break;
                default:
                    off = 0;
                    break;
                }
                if (wrap_rev) {
                    off = cfree - off;
                }
            }
            if (row) {
                c->x = left + phys + c->m[3];
                c->y = top + line_phys + off + c->m[0];
            } else {
                c->y = top + phys + c->m[0];
                c->x = left + line_phys + off + c->m[3];
            }
        }
    }

    // The container's baseline: the first line's first item aligned by
    // baseline, else its first item (a baseline synthesized from the
    // border box when it has none).
    if (nl > 0) {
        fline ln = lines_of(l, lbase)[0];
        uint32_t pick = ln.a;
        for (uint32_t k = ln.a; k < ln.z && row; k++) {
            if (items_of(l, base)[k].align == K_BASELINE) {
                pick = k;
                break;
            }
        }
        if (pick < ln.z) {
            const lbox* c = items_of(l, base)[pick].box;
            b->base_first = c->y + (c->base_first != LU_NONE ? c->base_first : c->h);
            b->base_last = b->base_first;
        }
    }
    l->flex.len = base;
    return row ? cross_size : main_size;
}

// A row item's outer min-/max-content contributions (Flexbox 9.9.3, as
// Blink sums them): a definite flex base size caps them when it can't
// grow and floors them when it can't shrink, then its min and max width
// (an automatic minimum: the content size suggestion) clamp them.
static void clamp_contribution(lctx* l, lbox* c, lu* cmn, lu* cmx) {
    const css_value* fb = &c->st->v[P_FLEX_BASIS];
    lu hbp = lhbp(c);
    lu base = LU_NONE;
    if (fb->type == CV_KW) {
        if (fb->kw == K_AUTO) {
            base = lwidth_value(l, c, P_WIDTH, -1);
        }
    } else if (fb->type == CV_LEN && fb->pct == 0) {
        base = llen(fb, c->st, -1, NULL) + (c->st->v[P_BOX_SIZING].kw == K_BORDER_BOX ? 0 : hbp);
    }
    if (base == LU_NONE) {
        return;
    }
    lu m = *cmx - c->max_w;  // its margins
    base = lmax(base, hbp) + m;
    if (c->st->v[P_FLEX_GROW].num == 0.0f) {
        *cmx = lmin(*cmx, base);
        *cmn = lmin(*cmn, base);
    }
    if (c->st->v[P_FLEX_SHRINK].num == 0.0f) {
        *cmx = lmax(*cmx, base);
        *cmn = lmax(*cmn, base);
    }
    lu wv = lwidth_value(l, c, P_WIDTH, -1);
    lu mx = lwidth_value(l, c, P_MAX_WIDTH, -1);
    lu hi = mx == LU_NONE ? LU_BIG : mx;
    lu lo;
    const css_value* mv = &c->st->v[P_MIN_WIDTH];
    if (!(mv->type == CV_KW && mv->kw == K_AUTO)) {
        lu mn = lwidth_value(l, c, P_MIN_WIDTH, -1);
        lo = mn == LU_NONE ? 0 : mn;
        hi = lmax(hi, lo);  // min-width wins
    } else if (c->flags & LBF_CLIP) {
        lo = 0;
    } else {
        lo = c->kind == LB_BLOCK ? c->cmin_w : c->min_w;
        lo = lmin(wv != LU_NONE ? lmin(lo, wv) : lo, hi);
    }
    lo += m;
    hi = hi >= LU_BIG ? LU_BIG : hi + m;
    *cmx = lmax(lmin(*cmx, hi), lo);
    *cmn = lmax(lmin(*cmn, hi), lo);
}

void lflex_intrinsic(lctx* l, lbox* b, lu* min, lu* max) {
    bool row = !column(b);
    uint16_t wk = lkw(b, P_FLEX_WRAP);
    bool single = wk != K_WRAP && wk != K_WRAP_REVERSE;
    lu gap = row ? gap_value(b, P_COLUMN_GAP, -1) : 0;
    int64_t mn = 0, mx = 0;
    uint32_t n = 0;
    for (lbox* c = b->first; c; c = c->next) {
        if (loof(c)) {
            continue;
        }
        lu cmn, cmx;
        lcontribution(l, c, &cmn, &cmx);
        if (row && !(c->flags & LBF_ANON)) {
            clamp_contribution(l, c, &cmn, &cmx);
        }
        if (row) {
            mx += cmx + (n > 0 ? gap : 0);
            mn = single ? mn + cmn + (n > 0 ? gap : 0) : (cmn > mn ? cmn : mn);
        } else {
            mx = cmx > mx ? cmx : mx;
            mn = cmn > mn ? cmn : mn;
        }
        n++;
    }
    *min = mn > LU_BIG ? LU_BIG : (lu) mn;
    *max = mx > LU_BIG ? LU_BIG : (lu) mx;
}

void lflex_static_position(const lbox* f, const lbox* c, lu mw, lu mh, lu* x, lu* y) {
    bool row = !column(f), rev = reversed(f);
    bool wrap_rev = lkw(f, P_FLEX_WRAP) == K_WRAP_REVERSE;
    lu cw = lmax(f->w - lhbp(f), 0), ch = lmax(f->h - lvbp(f), 0);
    lu main_free = row ? cw - mw : ch - mh;
    lu cross_free = row ? ch - mh : cw - mw;
    // justify-content: a space-* value falls back as for one item.
    lu moff = 0;
    switch (flex_relative(lkw(f, P_JUSTIFY_CONTENT), rev, row)) {
    case K_FLEX_END:
        moff = main_free;
        break;
    case K_CENTER:
    case K_SPACE_AROUND:
    case K_SPACE_EVENLY:
        moff = main_free / 2;
        break;
    default:
        break;
    }
    if (rev) {
        moff = main_free - moff;  // flex-start is the physical end
    }
    // align-self (normal, stretch and baseline: flex-start).
    uint16_t a = lkw(c, P_ALIGN_SELF);
    if (a == K_AUTO || a == 0) {
        a = lkw(f, P_ALIGN_ITEMS);
    }
    if (a == K_START || a == K_SELF_START) {
        a = wrap_rev ? K_FLEX_END : K_FLEX_START;
    } else if (a == K_END || a == K_SELF_END) {
        a = wrap_rev ? K_FLEX_START : K_FLEX_END;
    }
    lu coff = a == K_FLEX_END ? cross_free : a == K_CENTER ? cross_free / 2 : 0;
    if (wrap_rev) {
        coff = cross_free - coff;
    }
    *x = f->b[3] + f->p[3] + (row ? moff : coff);
    *y = f->b[0] + f->p[0] + (row ? coff : moff);
}
