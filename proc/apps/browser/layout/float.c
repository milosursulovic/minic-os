// Floats (CSS 2 9.5): the exclusion space of a block formatting context -
// the margin boxes of its floats, in its coordinates - and placing a float
// in it. Lines and boxes that establish a formatting context ask it for
// the room between the floats at some height.
//
// The floats are in placement order, so their tops never go up (9.5.1
// rule 5, float_top). Each one is linked to the previous float on its side
// and to the previous one there with a lower bottom: walking back from the
// newest, a float ending above the query skips straight to the next one
// that could still reach it - every float between ends higher. A query
// then visits the floats beside the band plus a few, however many floats
// came before (a tall sidebar beside 100k small floats is still found),
// and `clear` is the running lowest bottom of each side.

#include "lbox.h"

// Floats one query visits per side at most: only a hostile page (thousands
// of floats beside the same line) reaches it - wrong geometry, never a hang.
#define FLOAT_VISITS 1024

static const lfloat* float_at(const lctx* l, uint32_t k) {
    return (const lfloat*) (l->floats.p) + k;
}

static uint32_t float_count(const lctx* l) {
    return l->floats.len / (uint32_t) sizeof(lfloat);
}

// The newest float on a side (0 left, 1 right) in this formatting context.
static uint32_t last_on(const lctx* l, uint8_t right) {
    uint32_t n = float_count(l);
    if (n <= l->fbase) {
        return LFLOAT_NONE;
    }
    const lfloat* f = float_at(l, n - 1);
    return f->right == right ? n - 1 : f->other;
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

void lfloat_band(const lctx* l, lu y, lu h, lu xl, lu xr, lu* left, lu* right) {
    lu a = xl, b = xr;
    for (uint8_t side = 0; side < 2; side++) {
        uint32_t k = last_on(l, side);
        uint32_t visits = FLOAT_VISITS;
        // The newest ones may start below the band.
        while (k != LFLOAT_NONE && visits > 0) {
            const lfloat* f = float_at(l, k);
            if (h > 0 ? f->y0 < y + h : f->y0 <= y) {
                break;
            }
            k = f->prev;
            visits--;
        }
        // From here every float starts above the band's end.
        while (k != LFLOAT_NONE && visits > 0) {
            const lfloat* f = float_at(l, k);
            visits--;
            if (f->y1 <= y) {
                k = f->lower;
                continue;
            }
            if (f->y1 > f->y0) {
                if (side) {
                    b = lmin(b, f->x0);
                } else {
                    a = lmax(a, f->x1);
                }
            }
            k = f->prev;
        }
    }
    *left = a;
    *right = b;
}

lu lfloat_next_bottom(const lctx* l, lu y) {
    lu best = LU_NONE;
    for (uint8_t side = 0; side < 2; side++) {
        uint32_t k = last_on(l, side);
        for (uint32_t visits = FLOAT_VISITS; k != LFLOAT_NONE && visits > 0; visits--) {
            const lfloat* f = float_at(l, k);
            if (f->y1 <= y) {
                k = f->lower;
                continue;
            }
            if (f->y1 > f->y0 && (best == LU_NONE || f->y1 < best)) {
                best = f->y1;
            }
            k = f->prev;
        }
    }
    return best;
}

lu lfloat_clear(const lctx* l, uint16_t clear) {
    uint32_t n = float_count(l);
    if (n <= l->fbase) {
        return LU_NONE;
    }
    const lfloat* f = float_at(l, n - 1);
    lu best = LU_NONE;
    if (clear == K_BOTH || clear == K_LEFT) {
        best = lmax(best, f->max_y1[0]);
    }
    if (clear == K_BOTH || clear == K_RIGHT) {
        best = lmax(best, f->max_y1[1]);
    }
    return best;
}

lu lfloat_bottom(const lctx* l) {
    return lfloat_clear(l, K_BOTH);
}

void lfloat_place(lctx* l, const lbox* b, lu mw, lu mh, lu y, lu xl, lu xr, lu* ox, lu* oy) {
    uint8_t right = b->st->v[P_FLOAT].kw == K_RIGHT;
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
    lfloat f = {.x0 = right ? z - mw : a, .y0 = y, .y1 = y + mh, .right = right};
    f.x1 = f.x0 + mw;
    f.prev = last_on(l, right);
    f.other = last_on(l, !right);
    // The previous one on this side with a lower bottom: the chain from
    // f.prev skips every float ending no lower than the one it starts at.
    uint32_t j = f.prev;
    while (j != LFLOAT_NONE && float_at(l, j)->y1 <= f.y1) {
        j = float_at(l, j)->lower;
    }
    f.lower = j;
    uint32_t n = float_count(l);
    if (n > l->fbase) {
        f.max_y1[0] = float_at(l, n - 1)->max_y1[0];
        f.max_y1[1] = float_at(l, n - 1)->max_y1[1];
    } else {
        f.max_y1[0] = LU_NONE;
        f.max_y1[1] = LU_NONE;
    }
    f.max_y1[right] = lmax(f.max_y1[right], f.y1);
    if (!hbuf_push(&l->floats, &f, sizeof f)) {
        l->oom = true;
    }
    l->float_top = y;
    *ox = f.x0;
    *oy = y;
}
