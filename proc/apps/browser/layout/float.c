// Floats (CSS 2 9.5): the exclusion space of a block formatting context -
// the margin boxes of its floats, in its coordinates - and placing a float
// in it. Lines and boxes that establish a formatting context ask it for
// the room between the floats at some height.

#include "lbox.h"

static const lfloat* float_at(const lctx* l, uint32_t k) {
    return (const lfloat*) (l->floats.p) + k;
}

static uint32_t float_count(const lctx* l) {
    return l->floats.len / (uint32_t) sizeof(lfloat);
}

// Queries look at the latest FLOAT_WINDOW floats only: content flows down,
// so older floats are almost always above it, and a page of 100k floats
// can't make every line and placement cost 100k (wrong geometry on such
// a page, never a hang).
#define FLOAT_WINDOW 64

static uint32_t window_start(const lctx* l) {
    uint32_t n = float_count(l);
    return n - l->fbase > FLOAT_WINDOW ? n - FLOAT_WINDOW : l->fbase;
}

void lbfc_enter(lctx* l, lbfc_state* saved) {
    saved->fbase = l->fbase;
    saved->count = float_count(l);
    saved->float_top = l->float_top;
    saved->cur_x = l->cur_x;
    saved->cur_y = l->cur_y;
    l->fbase = saved->count;
    l->float_top = INT32_MIN;
    l->cur_x = 0;
    l->cur_y = 0;
}

void lbfc_leave(lctx* l, const lbfc_state* saved) {
    l->floats.len = saved->count * (uint32_t) sizeof(lfloat);
    l->fbase = saved->fbase;
    l->float_top = saved->float_top;
    l->cur_x = saved->cur_x;
    l->cur_y = saved->cur_y;
}

bool lfloats_any(const lctx* l) {
    return float_count(l) > l->fbase;
}

static bool overlaps(const lfloat* f, lu y, lu h) {
    if (f->y1 <= f->y0) {
        return false;
    }
    return h > 0 ? f->y0 < y + h && f->y1 > y : f->y0 <= y && f->y1 > y;
}

void lfloat_band(const lctx* l, lu y, lu h, lu xl, lu xr, lu* left, lu* right) {
    lu a = xl, b = xr;
    for (uint32_t k = window_start(l), n = float_count(l); k < n; k++) {
        const lfloat* f = float_at(l, k);
        if (!overlaps(f, y, h)) {
            continue;
        }
        if (f->right) {
            b = lmin(b, f->x0);
        } else {
            a = lmax(a, f->x1);
        }
    }
    *left = a;
    *right = b;
}

lu lfloat_next_bottom(const lctx* l, lu y) {
    lu best = LU_NONE;
    for (uint32_t k = window_start(l), n = float_count(l); k < n; k++) {
        const lfloat* f = float_at(l, k);
        if (f->y1 > y && f->y1 > f->y0 && (best == LU_NONE || f->y1 < best)) {
            best = f->y1;
        }
    }
    return best;
}

lu lfloat_clear(const lctx* l, uint16_t clear) {
    lu best = LU_NONE;
    for (uint32_t k = window_start(l), n = float_count(l); k < n; k++) {
        const lfloat* f = float_at(l, k);
        bool side = clear == K_BOTH || (clear == K_LEFT && !f->right) || (clear == K_RIGHT && f->right);
        if (side && (best == LU_NONE || f->y1 > best)) {
            best = f->y1;
        }
    }
    return best;
}

lu lfloat_bottom(const lctx* l) {
    return lfloat_clear(l, K_BOTH);
}

void lfloat_place(lctx* l, const lbox* b, lu mw, lu mh, lu y, lu xl, lu xr, lu* ox, lu* oy) {
    bool right = b->st->v[P_FLOAT].kw == K_RIGHT;
    if (l->float_top != INT32_MIN) {
        y = lmax(y, l->float_top);
    }
    uint16_t clear = b->st->v[P_CLEAR].kw;
    if (clear == K_LEFT || clear == K_RIGHT || clear == K_BOTH) {
        lu cb = lfloat_clear(l, clear);
        if (cb != LU_NONE) {
            y = lmax(y, cb);
        }
    }
    // The first height where it fits beside the floats already there (or
    // where none are left beside it).
    lu a, z;
    for (;;) {
        lfloat_band(l, y, mh, xl, xr, &a, &z);
        if (z - a >= mw || (a == xl && z == xr)) {
            break;
        }
        lu next = lfloat_next_bottom(l, y);
        if (next == LU_NONE) {
            break;
        }
        y = next;
    }
    lfloat f = {right ? z - mw : a, y, 0, y + mh, (uint8_t) right};
    f.x1 = f.x0 + mw;
    if (!hbuf_push(&l->floats, &f, sizeof f)) {
        l->oom = true;
    }
    l->float_top = y;
    *ox = f.x0;
    *oy = y;
}
