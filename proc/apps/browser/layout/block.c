// Block layout (CSS 2 10.3.3, 10.6.3, 8.3.1): widths, heights, and
// vertical margin collapsing, done Blink's way with margin struts: a box
// reports the margins that collapse through its top and bottom edges, and
// its parent resolves them where content separates them. Also intrinsic
// (min-/max-content) widths and replaced elements.

#include "lbox.h"

static lu horizontal_bp(const lbox* b) {
    return b->b[1] + b->b[3] + b->p[1] + b->p[3];
}

static lu vertical_bp(const lbox* b) {
    return b->b[0] + b->b[2] + b->p[0] + b->p[2];
}

static bool border_box_sizing(const lbox* b) {
    return b->st->v[P_BOX_SIZING].kw == K_BORDER_BOX;
}

// A width property (width / min-width / max-width) as a border-box
// width; LU_NONE for auto / none.
static lu width_value(lctx* l, lbox* b, int p, lu cb_w) {
    const css_value* v = &b->st->v[p];
    if (v->type == CV_KW) {
        if (v->kw == K_MIN_CONTENT || v->kw == K_MAX_CONTENT || v->kw == K_FIT_CONTENT) {
            lintrinsic(l, b);
            if (v->kw == K_MIN_CONTENT) {
                return b->min_w;
            }
            if (v->kw == K_MAX_CONTENT) {
                return b->max_w;
            }
            lu avail = cb_w - b->m[1] - b->m[3];
            return lmin(lmax(b->min_w, avail), b->max_w);
        }
        return LU_NONE;
    }
    if ((v->type == CV_LEN && v->pct != 0 && cb_w < 0) || v->type == CV_NONE) {
        return LU_NONE;
    }
    lu w = llen(v, b->st, cb_w, NULL);
    if (!border_box_sizing(b)) {
        w += horizontal_bp(b);
    }
    return w;
}

static lu clamp_width(lctx* l, lbox* b, lu w, lu cb_w) {
    if (b->flags & LBF_ANON) {
        return w;
    }
    lu mx = width_value(l, b, P_MAX_WIDTH, cb_w);
    if (mx != LU_NONE && w > mx) {
        w = mx;
    }
    lu mn = width_value(l, b, P_MIN_WIDTH, cb_w);
    if (mn != LU_NONE && w < mn) {
        w = mn;
    }
    return lmax(w, horizontal_bp(b));
}

lu lspec_height(const lbox* b, lu cb_h) {
    if (b->flags & LBF_FIXED_H) {
        return b->forced_h;
    }
    if (b->flags & LBF_ANON) {
        return LU_NONE;
    }
    const css_value* v = &b->st->v[P_HEIGHT];
    if (v->type != CV_LEN && v->type != CV_CALC) {
        return LU_NONE;
    }
    if ((v->type == CV_CALC || v->pct != 0) && cb_h < 0) {
        return LU_NONE;
    }
    lu h = llen(v, b->st, cb_h, NULL);
    if (h < 0) {
        h = 0;
    }
    if (!border_box_sizing(b)) {
        h += vertical_bp(b);
    }
    return h;
}

static lu height_limit(const lbox* b, int p, lu cb_h) {
    const css_value* v = &b->st->v[p];
    if (v->type != CV_LEN && v->type != CV_CALC) {
        return LU_NONE;
    }
    if ((v->type == CV_CALC || v->pct != 0) && cb_h < 0) {
        return LU_NONE;
    }
    lu h = llen(v, b->st, cb_h, NULL);
    if (!border_box_sizing(b)) {
        h += vertical_bp(b);
    }
    return h;
}

lu lclamp_height(const lbox* b, lu h, lu cb_h) {
    if (!(b->flags & LBF_ANON)) {
        lu mx = height_limit(b, P_MAX_HEIGHT, cb_h);
        if (mx != LU_NONE && h > mx) {
            h = mx;
        }
        lu mn = height_limit(b, P_MIN_HEIGHT, cb_h);
        if (mn != LU_NONE && h < mn) {
            h = mn;
        }
    }
    return lmax(h, vertical_bp(b));
}

// Resolves auto margins (and the over-constrained right margin) for a
// block-level box of border-box width w in a containing block cb_w wide.
static void horizontal_margins(lbox* b, lu cb_w, lu w, bool aml, bool amr) {
    if (aml || amr) {
        lu free = cb_w - w - (aml ? 0 : b->m[3]) - (amr ? 0 : b->m[1]);
        if (free < 0) {
            free = 0;
        }
        if (aml && amr) {
            b->m[3] = free / 2;
            b->m[1] = free - b->m[3];
        } else if (aml) {
            b->m[3] = free;
        } else {
            b->m[1] = free;
        }
    } else {
        b->m[1] = cb_w - w - b->m[3];
    }
}

// ---- replaced elements ----

static void replaced_default(const lbox* b, lu* w, lu* h) {
    const dom_node* n = b->node;
    *w = 0;
    *h = 0;
    if (n == NULL) {
        return;
    }
    if (n->ns == DOM_NS_SVG || (n->ns == DOM_NS_HTML && n->tag != TAG_IMG && n->tag != TAG_INPUT
                                && n->tag != TAG_SELECT && n->tag != TAG_TEXTAREA)) {
        *w = 300 * LU_ONE;  // iframe, canvas, video, embed, svg
        *h = 150 * LU_ONE;
    } else if (n->tag == TAG_INPUT || n->tag == TAG_SELECT) {
        *w = 150 * LU_ONE;
        *h = 18 * LU_ONE;
    } else if (n->tag == TAG_TEXTAREA) {
        *w = 180 * LU_ONE;
        *h = 36 * LU_ONE;
    }
}

// v * num / den, truncated (Blink's LayoutUnit::MulDiv).
static lu ratio_mul(lu v, lu num, lu den) {
    int64_t r = (int64_t) v * num / den;
    return r > 2000000000 ? 2000000000 : r < -2000000000 ? -2000000000 : (lu) r;
}

// The <img> width and height attributes as a ratio (Chrome's
// aspect-ratio: auto attr(width) / attr(height)), for an image not shown.
static bool attr_ratio(const lbox* b, lu* rw, lu* rh) {
    const dom_node* n = b->node;
    if (n == NULL || n->ns != DOM_NS_HTML || n->tag != TAG_IMG) {
        return false;
    }
    lu v[2] = {0, 0};
    const char* names[2] = {"width", "height"};
    for (int k = 0; k < 2; k++) {
        const dom_attr* a = dom_get_attr(n, names[k]);
        if (a == NULL) {
            return false;
        }
        uint32_t i = 0;
        while (i < a->value_len && (a->value[i] == ' ' || a->value[i] == '\t' || a->value[i] == '\n'
                                    || a->value[i] == '\f' || a->value[i] == '\r')) {
            i++;
        }
        int64_t x = 0;
        uint32_t digits = 0;
        while (i < a->value_len && a->value[i] >= '0' && a->value[i] <= '9' && x < 100000000) {
            x = x * 10 + (a->value[i++] - '0');
            digits++;
        }
        if (digits == 0 || x == 0) {
            return false;
        }
        v[k] = (lu) x * LU_ONE;
    }
    *rw = v[0];
    *rh = v[1];
    return true;
}

// CSS 2.1 10.4's table: the used content size of a replaced element with
// a natural size w x h when width and height are both auto.
static void constrain_natural(lu w, lu h, lu minw, lu maxw, lu minh, lu maxh, lu* ow, lu* oh) {
    maxw = lmax(maxw, minw);
    maxh = lmax(maxh, minh);
    bool wmax = w > maxw, wmin = w < minw, hmax = h > maxh, hmin = h < minh;
    if (wmax && hmax) {
        if ((int64_t) maxw * h <= (int64_t) maxh * w) {
            *ow = maxw;
            *oh = lmax(minh, ratio_mul(maxw, h, w));
        } else {
            *ow = lmax(minw, ratio_mul(maxh, w, h));
            *oh = maxh;
        }
    } else if (wmin && hmin) {
        if ((int64_t) minw * h <= (int64_t) minh * w) {
            *ow = lmin(maxw, ratio_mul(minh, w, h));
            *oh = minh;
        } else {
            *ow = minw;
            *oh = lmin(maxh, ratio_mul(minw, h, w));
        }
    } else if (wmin && hmax) {
        *ow = minw;
        *oh = maxh;
    } else if (wmax && hmin) {
        *ow = maxw;
        *oh = minh;
    } else if (wmax) {
        *ow = maxw;
        *oh = lmax(ratio_mul(maxw, h, w), minh);
    } else if (wmin) {
        *ow = minw;
        *oh = lmin(ratio_mul(minw, h, w), maxh);
    } else if (hmax) {
        *ow = lmax(ratio_mul(maxh, w, h), minw);
        *oh = maxh;
    } else if (hmin) {
        *ow = lmin(ratio_mul(minh, w, h), maxw);
        *oh = minh;
    } else {
        *ow = w;
        *oh = h;
    }
}

// The used border-box size of replaced box b (its edges already set).
static void replaced_box(lctx* l, lbox* b, lu cb_w, lu cb_h, lu* out_w, lu* out_h) {
    lu dw, dh;
    replaced_default(b, &dw, &dh);
    lu rw = 0, rh = 0;  // the aspect ratio, rw:rh (none: 0)
    if (b->img) {
        dw = rw = (lu) b->img->w * LU_ONE;
        dh = rh = (lu) b->img->h * LU_ONE;
    } else if (!attr_ratio(b, &rw, &rh)) {
        rw = rh = 0;
    }
    lu hbp = horizontal_bp(b), vbp = vertical_bp(b);
    lu w = width_value(l, b, P_WIDTH, cb_w);
    lu h = lspec_height(b, cb_h);
    if (rw > 0 && w != LU_NONE && h == LU_NONE) {
        // The height follows the used width (CSS 2.1 10.6.2).
        w = clamp_width(l, b, w, cb_w);
        h = lclamp_height(b, ratio_mul(w - hbp, rh, rw) + vbp, cb_h);
    } else if (rw > 0 && w == LU_NONE && h != LU_NONE) {
        h = lclamp_height(b, h, cb_h);
        w = clamp_width(l, b, ratio_mul(h - vbp, rw, rh) + hbp, cb_w);
    } else if (b->img && w == LU_NONE && h == LU_NONE) {
        lu mn = width_value(l, b, P_MIN_WIDTH, cb_w), mx = width_value(l, b, P_MAX_WIDTH, cb_w);
        lu mnh = height_limit(b, P_MIN_HEIGHT, cb_h), mxh = height_limit(b, P_MAX_HEIGHT, cb_h);
        lu cw, ch;
        constrain_natural(dw, dh, mn == LU_NONE ? 0 : lmax(mn - hbp, 0), mx == LU_NONE ? INT32_MAX : lmax(mx - hbp, 0),
                          mnh == LU_NONE ? 0 : lmax(mnh - vbp, 0), mxh == LU_NONE ? INT32_MAX : lmax(mxh - vbp, 0),
                          &cw, &ch);
        w = cw + hbp;
        h = ch + vbp;
    } else {
        if (w == LU_NONE) {
            w = dw + hbp;
        }
        if (h == LU_NONE) {
            h = dh + vbp;
        }
        w = clamp_width(l, b, w, cb_w);
        h = lclamp_height(b, h, cb_h);
    }
    *out_w = w;
    *out_h = h;
}

static void replaced_size(lctx* l, lbox* b, lu cb_w, lu cb_h, bool* aml, bool* amr) {
    ledges(b, cb_w, aml, amr);
    replaced_box(l, b, cb_w, cb_h, &b->w, &b->h);
    b->mt = lstrut_of(b->m[0]);
    b->mb = lstrut_of(b->m[2]);
    b->base_first = LU_NONE;
    b->base_last = LU_NONE;
}

// ---- widths ----

void lblock_width(lctx* l, lbox* b, lu cb_w) {
    bool aml, amr;
    ledges(b, cb_w, &aml, &amr);
    lu w = width_value(l, b, P_WIDTH, cb_w);
    bool is_auto = w == LU_NONE || (b->flags & LBF_ANON);
    if (is_auto) {
        w = cb_w - b->m[1] - b->m[3];
    }
    w = clamp_width(l, b, w, cb_w);
    if (is_auto && w == cb_w - b->m[1] - b->m[3]) {
        aml = amr = false;  // auto margins are 0 when the width fills
    }
    horizontal_margins(b, cb_w, w, aml, amr);
    b->w = w;
}

void llayout_atomic(lctx* l, lbox* b, lu cb_w, lu cb_h) {
    bool aml, amr;
    if (b->kind == LB_MARKER) {
        lmarker_layout(l, b);
        return;
    }
    if (b->kind == LB_REPLACED) {
        replaced_size(l, b, cb_w, cb_h, &aml, &amr);
        return;
    }
    if (b->kind == LB_TABLE) {
        ltable_layout(l, b, cb_w, cb_h, LTABLE_INLINE);
        return;
    }
    ledges(b, cb_w, &aml, &amr);
    lu w = width_value(l, b, P_WIDTH, cb_w);
    if (w == LU_NONE) {
        // Shrink-to-fit (CSS 2 10.3.9).
        lintrinsic(l, b);
        lu avail = cb_w - b->m[1] - b->m[3];
        w = lmin(lmax(b->min_w, avail), b->max_w);
    }
    b->w = clamp_width(l, b, w, cb_w);
    lblock_content(l, b, cb_h);
}

// ---- heights and children ----

static bool is_body(const lbox* b) {
    return b->node && b->node->ns == DOM_NS_HTML && b->node->tag == TAG_BODY && b->parent
           && (b->parent->flags & LBF_ROOT);
}

// Quirks mode: a margin the UA style sheet gave (Blink's "__qem" margins on
// p, lists, headings, pre...) doesn't collapse into a body or table cell
// it starts or ends. The style doesn't say where a margin came from, so a
// margin equal to the UA's value counts.
static bool quirky_margin(const lbox* c, int side) {
    if (c->node == NULL || c->node->ns != DOM_NS_HTML) {
        return false;
    }
    float k;
    switch (c->node->tag) {
    case TAG_P:
    case TAG_UL:
    case TAG_OL:
    case TAG_DL:
    case TAG_DIR:
    case TAG_MENU:
    case TAG_PRE:
    case TAG_XMP:
    case TAG_LISTING:
    case TAG_PLAINTEXT:
    case TAG_BLOCKQUOTE:
    case TAG_H3:
        k = 1.0f;
        break;
    case TAG_H1:
        k = 0.67f;
        break;
    case TAG_H2:
        k = 0.83f;
        break;
    case TAG_H4:
        k = 1.33f;
        break;
    case TAG_H5:
        k = 1.67f;
        break;
    case TAG_H6:
        k = 2.33f;
        break;
    default:
        return false;
    }
    const css_value* v = &c->st->v[P_MARGIN_TOP + side];
    if (v->type != CV_LEN || v->pct != 0) {
        return false;
    }
    float want = c->st->v[P_FONT_SIZE].num * k;
    float d = v->num - want;
    return d < 0.01f && d > -0.01f;
}

static bool quirk_container(const lctx* l, const lbox* b) {
    return l->t->quirks && b->node != NULL && b->node->ns == DOM_NS_HTML
           && (b->node->tag == TAG_BODY || b->kind == LB_TCELL);
}

// An in-flow child c in a content box cw wide whose left edge is at cx in
// the formatting context; cy: where c's border box is expected there.
static void layout_child(lctx* l, lbox* c, lu cw, lu cb_h, lu cx, lu cy) {
    bool aml, amr;
    if (c->kind == LB_TABLE) {
        ltable_layout(l, c, cw, cb_h, LTABLE_BLOCK);
    } else if (c->kind == LB_REPLACED) {
        replaced_size(l, c, cw, cb_h, &aml, &amr);
        horizontal_margins(c, cw, c->w, aml, amr);
    } else {
        lblock_width(l, c, cw);
        l->cur_x = cx + c->m[3];
        l->cur_y = cy;
        lblock_content(l, c, cb_h);
    }
}

// Re-layouts are budgeted: nested boxes each laid out twice would be
// exponential on a hostile page (it gets wrong geometry instead).
#define RELAYOUT_BUDGET 20000

static bool may_relayout(lctx* l) {
    if (l->relayouts >= RELAYOUT_BUDGET) {
        return false;
    }
    l->relayouts++;
    return true;
}

bool lmay_relayout(lctx* l) {
    return may_relayout(l);
}

lu lwidth_value(lctx* l, lbox* b, int p, lu cb_w) {
    return width_value(l, b, p, cb_w);
}

lu lclamp_width(lctx* l, lbox* b, lu w, lu cb_w) {
    return clamp_width(l, b, w, cb_w);
}

lu lheight_limit(const lbox* b, int p, lu cb_h) {
    return height_limit(b, p, cb_h);
}

void lreplaced_box(lctx* l, lbox* b, lu cb_w, lu cb_h, lu* w, lu* h) {
    replaced_box(l, b, cb_w, cb_h, w, h);
}

lu lreplaced_transfer(const lbox* b, lu s, bool from_width) {
    lu rw, rh;
    if (b->img) {
        rw = (lu) b->img->w * LU_ONE;
        rh = (lu) b->img->h * LU_ONE;
    } else if (!attr_ratio(b, &rw, &rh)) {
        return LU_NONE;
    }
    if (rw <= 0 || rh <= 0) {
        return LU_NONE;
    }
    lu hbp = horizontal_bp(b), vbp = vertical_bp(b);
    return from_width ? ratio_mul(lmax(s - hbp, 0), rh, rw) + vbp : ratio_mul(lmax(s - vbp, 0), rw, rh) + hbp;
}

static bool avoids_floats(const lbox* c) {
    return (c->flags & LBF_BFC) || c->kind == LB_TABLE || c->kind == LB_REPLACED;
}

// A box that establishes a formatting context (or a table, or a replaced
// element) beside the floats: at the first height from *y where its
// border box fits between them (an auto width shrinks to the room there).
// Leaves it laid out; *y and *x (its margin-box left from cx) updated.
static void beside_floats(lctx* l, lbox* c, lu cw, lu cb_h, lu cx, lu by, lu* y, lu* x) {
    lu ty = *y;
    for (int tries = 0;; tries++) {
        lu a, z;
        lfloat_band(l, by + ty, 0, cx, cx + cw, &a, &z);
        layout_child(l, c, z - a, cb_h, a, by + ty);
        lu mw = c->m[3] + c->w + lmax(c->m[1], 0);  // not an over-constrained margin
        lu a2, z2;
        lfloat_band(l, by + ty, lmax(c->m[0] + c->h + c->m[2], 1), cx, cx + cw, &a2, &z2);
        lu next = lfloat_next_bottom(l, by + ty);
        if ((mw <= z2 - a2 && a2 == a) || next == LU_NONE || tries >= 64 || !may_relayout(l)) {
            if (a2 != a || z2 != z) {
                layout_child(l, c, z2 - a2, cb_h, a2, by + ty);
                a = a2;
            }
            *x = a - cx;
            break;
        }
        ty = next - by;
    }
    *y = ty;
}

void lblock_content(lctx* l, lbox* b, lu cb_h) {
    lu cw = lmax(b->w - horizontal_bp(b), 0);
    lu spec = lspec_height(b, cb_h);
    if (b->flags & LBF_ROOT) {
        cb_h = l->icb_h;  // the root's percentages resolve against the viewport
    }
    lu child_cb_h = spec != LU_NONE ? lmax(lclamp_height(b, spec, cb_h) - vertical_bp(b), 0) : -1;
    if (b->parent == NULL) {
        child_cb_h = l->icb_h;  // the initial containing block
    } else if (l->t->quirks && spec == LU_NONE) {
        // Quirks mode: percentages skip auto heights up to a definite one;
        // the root and the body are as tall as the viewport.
        if (b->flags & LBF_ROOT) {
            child_cb_h = lmax(l->icb_h - b->m[0] - b->m[2] - vertical_bp(b), 0);
        } else if (is_body(b)) {
            const lbox* r = b->parent;
            child_cb_h = lmax(l->icb_h - r->m[0] - r->m[2] - vertical_bp(r) - b->m[0] - b->m[2] - vertical_bp(b), 0);
        } else if (b->kind != LB_TCELL) {
            child_cb_h = cb_h;
        }
    }
    bool qc = quirk_container(l, b);
    bool bfc = (b->flags & LBF_BFC) != 0 || b->parent == NULL;
    lbfc_state outer;
    if (bfc) {
        lbfc_enter(l, &outer);  // its floats are its own
    }
    lu bx = l->cur_x, by = l->cur_y;  // b's border box in the formatting context
    lu left_edge = b->b[3] + b->p[3];
    lu own_mt = b->m[0];
    lu own_mb = b->m[2];
    lu top_edge = b->b[0] + b->p[0];
    lu content_h = 0;
    bool through = false;  // nothing separates the top and bottom margins
    b->base_first = LU_NONE;
    b->base_last = LU_NONE;
    if (b->flags & (LBF_FLEX | LBF_GRID)) {
        content_h = (b->flags & LBF_GRID) ? lgrid_layout(l, b, cw, cb_h) : lflex_layout(l, b, cw, cb_h);
        b->mt = lstrut_of(own_mt);
        b->mb = lstrut_of(own_mb);
    } else if (b->flags & LBF_INLINE_CHILDREN) {
        l->cur_x = bx;
        l->cur_y = by;
        content_h = linline_layout(l, b, cw, child_cb_h);
        b->mt = lstrut_of(own_mt);
        b->mb = lstrut_of(own_mb);
        through = !(b->flags & LBF_HAS_LINES);
    } else {
        bool top_open = !bfc && b->b[0] == 0 && b->p[0] == 0;
        lstrut top = lstrut_of(own_mt);
        lstrut s = {0, 0};
        lu y = 0;
        bool at_top = true;  // nothing placed yet
        for (lbox* c = b->first; c; c = c->next) {
            if (loof(c)) {
                // Its static position: where the next in-flow box would go
                // (the pending margins count once something fixed the
                // block's position - Blink's BFC offset).
                c->x = b->b[3] + b->p[3];
                c->y = top_edge + (at_top && top_open ? 0 : y + lstrut_sum(s));
                continue;
            }
            if (lfloating(c)) {
                // Its top no higher than where the next in-flow box would go.
                llayout_atomic(l, c, cw, child_cb_h);
                lu fy = top_edge + (at_top && top_open ? 0 : y + lstrut_sum(s));
                lu ox, oy;
                lfloat_place(l, c, c->m[3] + c->w + c->m[1], c->m[0] + c->h + c->m[2], by + fy, bx + left_edge,
                             bx + left_edge + cw, &ox, &oy);
                c->x = ox - bx + c->m[3];
                c->y = oy - by + c->m[0];
                continue;
            }
            // Clearance: below the floats it clears.
            uint16_t clr = lkw(c, P_CLEAR);
            lu clear_to = LU_NONE;
            if (clr == K_LEFT || clr == K_RIGHT || clr == K_BOTH) {
                lu cb = lfloat_clear(l, clr);
                clear_to = cb != LU_NONE ? cb - by : LU_NONE;
            }
            bool floats = lfloats_any(l);
            uint32_t f0 = l->floats.len;
            lu ft0 = l->float_top;
            lu cx = 0;  // its margin box's left, from the content edge
            if (avoids_floats(c) && floats) {
                lu mt = llen(&c->st->v[P_MARGIN_TOP], c->st, cw, NULL);
                lu ty = at_top && top_open ? top_edge : top_edge + y + lstrut_sum(lstrut_merge(s, lstrut_of(mt)));
                if (clear_to != LU_NONE && ty < clear_to) {
                    ty = clear_to;
                }
                beside_floats(l, c, cw, child_cb_h, bx + left_edge, by, &ty, &cx);
                lu natural = at_top && top_open ? top_edge : top_edge + y + lstrut_sum(lstrut_merge(s, c->mt));
                if (ty > natural) {
                    clear_to = clear_to == LU_NONE ? ty : lmax(clear_to, ty);  // pushed down like clearance
                }
            } else if (c->kind != LB_BLOCK) {
                layout_child(l, c, cw, child_cb_h, bx + left_edge, by);
            } else {
                // Expected where its own top margin puts it; laid out again
                // if floats made that matter and it went elsewhere.
                lblock_width(l, c, cw);
                lu est = at_top && top_open ? top_edge : top_edge + y + lstrut_sum(lstrut_merge(s, lstrut_of(c->m[0])));
                if (clear_to != LU_NONE && est < clear_to) {
                    est = clear_to;
                }
                l->cur_x = bx + left_edge + c->m[3];
                l->cur_y = by + est;
                lblock_content(l, c, child_cb_h);
                for (int pass = 0; pass < 1; pass++) {
                    lu at = at_top && top_open ? top_edge : top_edge + y + lstrut_sum(lstrut_merge(s, c->mt));
                    if (clear_to != LU_NONE && at < clear_to) {
                        at = clear_to;
                    }
                    if (at == est || (!floats && l->floats.len == f0) || !may_relayout(l)) {
                        break;
                    }
                    l->floats.len = f0;
                    l->float_top = ft0;
                    l->cur_x = bx + left_edge + c->m[3];
                    l->cur_y = by + at;
                    lblock_content(l, c, child_cb_h);
                }
            }
            c->x = left_edge + cx + c->m[3];
            if (qc && at_top && quirky_margin(c, 0)) {
                c->mt = lstrut_of(0);
            }
            if (qc && b->kind == LB_TCELL && c->next == NULL && quirky_margin(c, 2)) {
                c->mb = lstrut_of(0);
            }
            if (clear_to != LU_NONE) {
                // Clearance separates its top margin from what came before.
                // Whether it has any: where its top would be without it (as
                // if it had a bottom border: an empty box's own top margin).
                lstrut hyp = c->flags & LBF_COLLAPSE_THROUGH ? lstrut_of(c->m[0]) : c->mt;
                lu at = at_top && top_open ? top_edge : top_edge + y + lstrut_sum(lstrut_merge(s, hyp));
                if (at < clear_to) {
                    if (at_top && top_open) {
                        top = lstrut_merge(top, s);
                    }
                    at_top = false;
                    c->y = clear_to;
                    y = clear_to - top_edge + c->h;
                    s = c->mb;
                    if (b->base_first == LU_NONE && c->base_first != LU_NONE) {
                        b->base_first = c->y + c->base_first;
                    }
                    if (c->base_last != LU_NONE) {
                        b->base_last = c->y + c->base_last;
                    }
                    continue;
                }
            }
            if (c->flags & LBF_COLLAPSE_THROUGH) {
                lstrut both = lstrut_merge(c->mt, c->mb);
                if (at_top && top_open) {
                    top = lstrut_merge(top, both);
                    c->y = top_edge;
                } else {
                    s = lstrut_merge(s, c->mt);
                    c->y = top_edge + y + lstrut_sum(s);
                    s = lstrut_merge(s, c->mb);
                }
                continue;
            }
            if (at_top && top_open) {
                top = lstrut_merge(top, lstrut_merge(s, c->mt));
                y = 0;
            } else {
                s = lstrut_merge(s, c->mt);
                y += lstrut_sum(s);
            }
            at_top = false;
            c->y = top_edge + y;
            if (b->base_first == LU_NONE && c->base_first != LU_NONE) {
                b->base_first = c->y + c->base_first;
            }
            if (c->base_last != LU_NONE) {
                b->base_last = c->y + c->base_last;
            }
            y += c->h;
            s = c->mb;
        }
        bool bottom_open = !bfc && b->b[2] == 0 && b->p[2] == 0 && spec == LU_NONE;
        if (at_top) {
            // Only empty children: their margins and ours may all collapse.
            through = !bfc && top_open && spec == LU_NONE;
            if (through) {
                b->mt = lstrut_merge(top, s);
                b->mb = lstrut_merge(b->mt, lstrut_of(own_mb));
                b->mt = b->mb;
            } else {
                b->mt = top_open ? top : lstrut_of(own_mt);
                if (bottom_open && !top_open) {
                    b->mb = lstrut_merge(lstrut_of(own_mb), s);
                } else {
                    content_h = lmax(lstrut_sum(s), 0);
                    b->mb = lstrut_of(own_mb);
                }
            }
        } else {
            b->mt = top_open ? top : lstrut_of(own_mt);
            if (bottom_open) {
                content_h = y;
                b->mb = lstrut_merge(lstrut_of(own_mb), s);
            } else {
                content_h = y + lstrut_sum(s);
                b->mb = lstrut_of(own_mb);
            }
        }
    }
    if (bfc) {
        // A formatting context's auto height holds its floats (CSS 2 10.6.7).
        lu fb = lfloat_bottom(l);
        if (fb != LU_NONE) {
            content_h = lmax(content_h, fb - top_edge);
        }
        lbfc_leave(l, &outer);
    }
    b->auto_h = content_h + vertical_bp(b);
    lu h = spec != LU_NONE ? spec : content_h + vertical_bp(b);
    // Quirks mode: the root and the body stretch to the viewport.
    if (l->t->quirks && spec == LU_NONE && (b->flags & LBF_ROOT)) {
        h = lmax(h, l->icb_h - b->m[0] - b->m[2]);
    } else if (l->t->quirks && spec == LU_NONE && is_body(b)) {
        const lbox* r = b->parent;
        h = lmax(h, l->icb_h - r->m[0] - r->m[2] - vertical_bp(r) - b->m[0] - b->m[2]);
    }
    b->h = lclamp_height(b, h, cb_h);
    if (through && (bfc || b->h != 0 || (b->flags & LBF_HAS_LINES))) {
        through = false;
    }
    if (through && (b->flags & LBF_INLINE_CHILDREN)) {
        b->mt = lstrut_merge(lstrut_of(own_mt), lstrut_of(own_mb));
        b->mb = b->mt;
    } else if (!through && (b->flags & LBF_INLINE_CHILDREN)) {
        b->mt = lstrut_of(own_mt);
        b->mb = lstrut_of(own_mb);
    }
    if (through) {
        b->flags |= LBF_COLLAPSE_THROUGH;
    } else {
        b->flags &= (uint32_t) ~LBF_COLLAPSE_THROUGH;
    }
}

// ---- intrinsic widths ----

static bool fixed_width(const lbox* b) {
    const css_value* v = &b->st->v[P_WIDTH];
    return !(b->flags & LBF_ANON) && v->type == CV_LEN && v->pct == 0;
}

void lintrinsic(lctx* l, lbox* b) {
    if (b->flags & LBF_INTRINSIC) {
        return;
    }
    b->flags |= LBF_INTRINSIC;  // set first: a cycle through percentages ends here
    lu mn = 0, mx = 0;
    if (b->kind == LB_TABLE) {
        ltable_intrinsic(l, b);
        return;
    }
    if (b->kind == LB_MARKER) {
        lmarker_layout(l, b);
        return;
    }
    ledges(b, 0, NULL, NULL);
    lu bp = horizontal_bp(b);
    if (b->kind == LB_REPLACED) {
        lu w, h;
        replaced_box(l, b, -1, -1, &w, &h);  // percentages: indefinite
        mn = mx = lmax(w - bp, 0);
    } else if (b->flags & (LBF_FLEX | LBF_GRID)) {
        if (b->flags & LBF_GRID) {
            lgrid_intrinsic(l, b, &mn, &mx);
        } else {
            lflex_intrinsic(l, b, &mn, &mx);
        }
        ledges(b, 0, NULL, NULL);  // the items' contributions don't touch b, but be safe
    } else if (b->flags & LBF_INLINE_CHILDREN) {
        linline_intrinsic(l, b, &mn, &mx);
    } else {
        // Floats sit side by side, and beside a box that avoids them.
        lu fl = 0, fr = 0;
        for (lbox* c = b->first; c; c = c->next) {
            lu cmn, cmx;
            if (loof(c)) {
                continue;
            }
            lcontribution(l, c, &cmn, &cmx);
            mn = lmax(mn, cmn);
            if (lfloating(c)) {
                if (c->st->v[P_FLOAT].kw == K_RIGHT) {
                    fr += cmx;
                } else {
                    fl += cmx;
                }
                mx = lmax(mx, fl + fr);
                continue;
            }
            uint16_t clr = lkw(c, P_CLEAR);
            if (clr == K_LEFT || clr == K_BOTH) {
                fl = 0;
            }
            if (clr == K_RIGHT || clr == K_BOTH) {
                fr = 0;
            }
            mx = lmax(mx, avoids_floats(c) ? fl + fr + cmx : cmx);
        }
        ledges(b, 0, NULL, NULL);  // the children's contributions reused the scratch fields of b? no: restore anyway
    }
    b->cmin_w = mn + bp;
    if (fixed_width(b)) {
        lu w = lu_from_px(b->st->v[P_WIDTH].num);
        if (!border_box_sizing(b)) {
            w += bp;
        }
        mn = mx = lmax(w, bp) - bp;
    }
    b->min_w = mn + bp;
    b->max_w = lmax(mx, mn) + bp;
    if (!(b->flags & LBF_ANON)) {
        const css_value* mxw = &b->st->v[P_MAX_WIDTH];
        if (mxw->type == CV_LEN && mxw->pct == 0) {
            lu v = lu_from_px(mxw->num) + (border_box_sizing(b) ? 0 : bp);
            b->min_w = lmin(b->min_w, lmax(v, bp));
            b->max_w = lmin(b->max_w, lmax(v, bp));
        }
        const css_value* mnw = &b->st->v[P_MIN_WIDTH];
        if (mnw->type == CV_LEN && mnw->pct == 0) {
            lu v = lu_from_px(mnw->num) + (border_box_sizing(b) ? 0 : bp);
            b->min_w = lmax(b->min_w, v);
            b->max_w = lmax(b->max_w, v);
        }
    }
}

void lcontribution(lctx* l, lbox* c, lu* min, lu* max) {
    lintrinsic(l, c);
    lu m = 0;
    if (!(c->flags & LBF_ANON) && c->kind != LB_TCELL && c->kind != LB_TROW && c->kind != LB_TGROUP) {
        for (int s = 1; s <= 3; s += 2) {
            const css_value* v = &c->st->v[P_MARGIN_TOP + s];
            if (v->type == CV_LEN) {
                m += lu_from_px(v->num);
            }
        }
    }
    *min = c->min_w + m;
    *max = c->max_w + m;
}

// ---- positioned boxes ----

// left / right / top / bottom against basis (< 0: indefinite - a
// percentage is auto then).
static lu offset_value(const lbox* b, int p, lu basis, bool* is_auto) {
    const css_value* v = &b->st->v[p];
    *is_auto = lis_auto(v) || (basis < 0 && (v->type == CV_CALC || (v->type == CV_LEN && v->pct != 0)));
    return *is_auto ? 0 : llen(v, b->st, basis, NULL);
}

void lrelative_offset(const lbox* b, lu cbw, lu cbh, lu* dx, lu* dy) {
    bool la, ra, ta, ba;
    lu left = offset_value(b, P_LEFT, cbw, &la), right = offset_value(b, P_RIGHT, cbw, &ra);
    lu top = offset_value(b, P_TOP, cbh, &ta), bottom = offset_value(b, P_BOTTOM, cbh, &ba);
    *dx = !la ? left : !ra ? -right : 0;
    *dy = !ta ? top : !ba ? -bottom : 0;
}

// b->x / b->y: its static position (the margin box's top left) in document
// coordinates; the containing block is the padding box (cbx, cby, cbw, cbh).
// Leaves b's border box there and its content laid out (relative to it).
void lposition_oof(lctx* l, lbox* b, lu cbx, lu cby, lu cbw, lu cbh) {
    lu sx = b->x - cbx, sy = b->y - cby;
    bool aml, amr;
    ledges(b, cbw, &aml, &amr);
    bool amt = lis_auto(&b->st->v[P_MARGIN_TOP]), amb = lis_auto(&b->st->v[P_MARGIN_BOTTOM]);
    bool la, ra, ta, ba;
    lu left = offset_value(b, P_LEFT, cbw, &la), right = offset_value(b, P_RIGHT, cbw, &ra);
    lu top = offset_value(b, P_TOP, cbh, &ta), bottom = offset_value(b, P_BOTTOM, cbh, &ba);
    lu ml = b->m[3], mr = b->m[1], mt = b->m[0], mb = b->m[2];
    lu w = LU_NONE, h = LU_NONE;
    bool laid = false;
    if (b->kind == LB_REPLACED) {
        replaced_box(l, b, cbw, cbh, &w, &h);
        laid = true;
    } else if (b->kind == LB_TABLE) {
        lu avail = cbw - (la ? (ra ? sx : right) : left) - ml - mr;
        ltable_layout(l, b, lmax(avail, 0), cbh, LTABLE_INLINE);
        ledges(b, cbw, NULL, NULL);  // the table may have reused them
        w = b->w;
        h = b->h;
        laid = true;
    } else {
        w = width_value(l, b, P_WIDTH, cbw);
    }
    // Horizontal (CSS 2 10.3.7 / 10.3.8).
    if (w == LU_NONE) {
        lintrinsic(l, b);
        lu avail;
        if (la && ra) {
            left = sx;
            avail = cbw - left - ml - mr;
        } else if (la) {
            avail = cbw - right - ml - mr;
        } else if (ra) {
            avail = cbw - left - ml - mr;
        } else {
            avail = cbw - left - right - ml - mr;  // stretched
        }
        w = la || ra ? lmin(lmax(b->min_w, avail), b->max_w) : avail;
        w = clamp_width(l, b, w, cbw);
        if (la && !ra) {
            left = cbw - right - mr - w - ml;
        }
    } else {
        if (!laid) {
            w = clamp_width(l, b, w, cbw);
        }
        if (la && ra) {
            left = sx;
        } else if (la) {
            left = cbw - right - mr - w - ml;
        } else if (!ra) {
            lu free = cbw - left - right - w;
            if (aml && amr) {
                ml = free / 2;
                mr = free - ml;
                if (ml < 0) {
                    ml = 0;  // ltr: the over-constrained margin is the right one
                    mr = free;
                }
            } else if (aml) {
                ml = free - mr;
            } else if (amr) {
                mr = free - ml;
            }
        }
    }
    b->m[3] = ml;
    b->m[1] = mr;
    b->w = w;
    // Vertical (CSS 2 10.6.4 / 10.6.5).
    bool ha = h == LU_NONE && lspec_height(b, cbh) == LU_NONE;
    if (!laid) {
        if (ha && !ta && !ba) {
            b->forced_h = lmax(cbh - top - bottom - mt - mb, 0);
            b->forced_h = lclamp_height(b, b->forced_h, cbh);
            b->flags |= LBF_FIXED_H;
        }
        lblock_content(l, b, cbh);
        h = b->h;
    }
    b->h = h;
    if (ta && ba) {
        top = sy;
    } else if (ta) {
        top = cbh - bottom - mb - h - mt;
    } else if (!ba && !ha) {
        lu free = cbh - top - bottom - h;
        if (amt && amb) {
            mt = free / 2;
            mb = free - mt;
        } else if (amt) {
            mt = free - mb;
        } else if (amb) {
            mb = free - mt;
        }
    }
    b->m[0] = mt;
    b->m[2] = mb;
    // A flex container's child: its static position is aligned in the
    // container's content box as if it were the only item (Flexbox 4.1).
    const lbox* f = b->parent;
    if (f && (f->flags & LBF_FLEX) && ((la && ra) || (ta && ba))) {
        lu fx, fy;
        lflex_static_position(f, b, ml + w + mr, mt + h + mb, &fx, &fy);
        if (la && ra) {
            left = f->x + fx - cbx;
        }
        if (ta && ba) {
            top = f->y + fy - cby;
        }
    }
    b->x = cbx + left + ml;
    b->y = cby + top + mt;
}
