// Layout's entry point: builds the box tree, lays out the root in the
// initial containing block, then turns every position into document
// coordinates. Also the geometry dump (compared with Chrome's) and hit
// testing.

#include "lbox.h"

static void clear_boxes(dom_document* doc) {
    dom_node* n = doc->root;
    while (n) {
        n->box = NULL;
        if (n->first) {
            n = n->first;
            continue;
        }
        while (n && n->next == NULL) {
            n = n->parent;
        }
        if (n) {
            n = n->next;
        }
    }
}

static void grow_doc(layout_tree* t, lu right, lu bottom) {
    t->doc_w = lmax(t->doc_w, right);
    t->doc_h = lmax(t->doc_h, bottom);
}

static void finalize(layout_tree* t, lbox* b, lu ax, lu ay);

static bool relative(const lbox* b) {
    return (b->flags & LBF_POSITIONED) && !(b->flags & LBF_OOF) && b->st->v[P_POSITION].kw == K_RELATIVE;
}

static lu content_w(const lbox* b) {
    return lmax(b->w - b->b[1] - b->b[3] - b->p[1] - b->p[3], 0);
}

// The containing block's height for percentages, or -1 when it's auto.
static lu definite_content_h(const lbox* b) {
    if (b->parent == NULL || lspec_height(b, -1) != LU_NONE) {
        return lmax(b->h - b->b[0] - b->b[2] - b->p[0] - b->p[2], 0);
    }
    return -1;
}

// The relative offsets of the inline-level content of block b that the
// fragment of o moves with: o's own (an inline box or atomic inline) and
// every relatively positioned inline box around it.
static void frag_offset(const lbox* b, const lbox* o, lu* dx, lu* dy) {
    *dx = 0;
    *dy = 0;
    if (!(b->flags & LBF_POS_INSIDE)) {
        return;
    }
    lu cbw = content_w(b), cbh = definite_content_h(b);
    const lbox* a = o->kind == LB_TEXT || o->kind == LB_BR || loof(o) ? o->parent : o;
    for (uint32_t depth = 0; a && a != b && depth <= LAYOUT_MAX_DEPTH; a = a->parent, depth++) {
        if (relative(a)) {
            lu x, y;
            lrelative_offset(a, cbw, cbh, &x, &y);
            *dx += x;
            *dy += y;
        }
    }
}

static void finalize_frags(layout_tree* t, lbox* b) {
    for (lfrag* f = b->frags; f; f = f->next) {
        lu dx, dy;
        frag_offset(b, f->box, &dx, &dy);
        f->x += b->x + dx;
        f->y += b->y + dy;
        f->baseline += b->y + dy;
        lbox* o = f->box;
        if (o->kind == LB_TEXT || o->kind == LB_INLINE || o->kind == LB_BR) {
            // The fragments end to end: backgrounds are sliced from that.
            f->slice_x = o->frags == NULL ? 0 : o->slice_w;
            o->slice_w = f->slice_x + f->w;
            if (o->frags == NULL) {
                o->frags = f;
                o->x = f->x;
                o->y = f->y;
                o->w = f->w;
                o->h = f->h;
            } else {
                lu r = lmax(o->x + o->w, f->x + f->w);
                lu btm = lmax(o->y + o->h, f->y + f->h);
                o->x = lmin(o->x, f->x);
                o->y = lmin(o->y, f->y);
                o->w = r - o->x;
                o->h = btm - o->y;
            }
            o->frags_last = f;
            grow_doc(t, f->x + f->w, f->y + f->h);
        } else {
            finalize(t, o, f->x, f->y);
        }
    }
}

static void clear_inline_frags(lbox* b) {
    for (lbox* c = b->first; c; c = c->next) {
        if (c->kind == LB_TEXT || c->kind == LB_INLINE || c->kind == LB_BR) {
            c->frags = NULL;
            c->frags_last = NULL;
            c->x = c->y = c->w = c->h = 0;
            if (c->kind == LB_INLINE) {
                clear_inline_frags(c);
            }
        }
    }
}

static void finalize(layout_tree* t, lbox* b, lu ax, lu ay) {
    b->x = ax;
    b->y = ay;
    grow_doc(t, b->x + b->w, b->y + b->h);
    if (b->flags & LBF_INLINE_CHILDREN) {
        clear_inline_frags(b);
        finalize_frags(t, b);
        return;
    }
    lu cbw = -1, cbh = -1;
    for (lbox* c = b->first; c; c = c->next) {
        lu dx = 0, dy = 0;
        if (relative(c)) {
            if (cbw < 0) {
                cbw = content_w(b);
                cbh = definite_content_h(b);
            }
            lrelative_offset(c, cbw, cbh, &dx, &dy);
        }
        finalize(t, c, b->x + c->x + dx, b->y + c->y + dy);
    }
}

// ---- out-of-flow boxes ----

// Lays out every out-of-flow box under b, in tree order: an ancestor's
// position is final before its descendants need it.
static void place_oof(lctx* l, lbox* b, uint32_t depth, bool in_fixed) {
    layout_tree* t = l->t;
    if (depth > LAYOUT_MAX_DEPTH + 8) {
        return;
    }
    for (lbox* c = b->first; c && !l->oom; c = c->next) {
        bool fixed = in_fixed;
        if (loof(c)) {
            lu x = 0, y = 0, w = (lu) t->vw * LU_ONE, h = (lu) t->vh * LU_ONE;
            const lbox* a = NULL;
            // A transform or filter holds fixed boxes too.
            uint32_t holds = c->st->v[P_POSITION].kw == K_FIXED ? LBF_EFFECTS : LBF_POSITIONED | LBF_EFFECTS;
            for (a = c->parent; a && !(a->flags & holds); a = a->parent) {
            }
            fixed = fixed || (c->st->v[P_POSITION].kw == K_FIXED && a == NULL);
            if (a) {
                // Its padding box (an inline box's: around its fragments).
                x = a->x + a->b[3];
                y = a->y + a->b[0];
                w = lmax(a->w - a->b[1] - a->b[3], 0);
                h = lmax(a->h - a->b[0] - a->b[2], 0);
            }
            bool grid = a && (a->flags & LBF_GRID_CB);
            if (grid) {
                lgrid_oof_area(l, a, c, &x, &y, &w, &h);
            }
            lu dw = t->doc_w, dh = t->doc_h;
            lposition_oof(l, c, x, y, w, h);
            if (grid) {
                lgrid_oof_align(a, c, x, y, w, h);
            }
            finalize(t, c, c->x, c->y);
            if (fixed) {
                t->doc_w = dw;  // fixed boxes don't make the document scroll
                t->doc_h = dh;
            }
        }
        if (c->first) {
            lu dw = t->doc_w, dh = t->doc_h;
            place_oof(l, c, depth + 1, fixed);
            if (fixed) {
                t->doc_w = dw;
                t->doc_h = dh;
            }
        }
    }
}

// ---- transforms ----

// Each transformed box's matrix, now that every position is final (its
// transform about its origin, in document px), and each transformed or
// filtered box's ink: the bounds of the border boxes and line fragments in
// its subtree (nested transforms applied; a clipping box cuts its
// children), which bound the layer paint draws it through. r: the subtree's
// ink as b's parent sees it (r[0] > r[2]: none).
static void union_rect(double r[4], double x0, double y0, double x1, double y1) {
    if (x1 <= x0 && y1 <= y0) {
        return;
    }
    if (r[0] > r[2]) {
        r[0] = x0, r[1] = y0, r[2] = x1, r[3] = y1;
        return;
    }
    r[0] = x0 < r[0] ? x0 : r[0];
    r[1] = y0 < r[1] ? y0 : r[1];
    r[2] = x1 > r[2] ? x1 : r[2];
    r[3] = y1 > r[3] ? y1 : r[3];
}

static void effects(lctx* l, lbox* b, uint32_t depth, double r[4]) {
    r[0] = 1, r[1] = 1, r[2] = 0, r[3] = 0;
    if (depth > LAYOUT_MAX_DEPTH + 8 || l->oom) {
        return;
    }
    if (b->flags & LBF_TRANSFORM) {
        double w = (double) b->w / LU_ONE, h = (double) b->h / LU_ONE;
        double m[4][4], ox, oy, oz;
        css_transform_matrix(&b->st->v[P_TRANSFORM], w, h, m);
        css_transform_origin_px(&b->st->v[P_TRANSFORM_ORIGIN], w, h, &ox, &oy, &oz);
        ox += (double) b->x / LU_ONE;
        oy += (double) b->y / LU_ONE;
        double to[4][4] = {{1, 0, 0, ox}, {0, 1, 0, oy}, {0, 0, 1, oz}, {0, 0, 0, 1}};
        double back[4][4] = {{1, 0, 0, -ox}, {0, 1, 0, -oy}, {0, 0, 1, -oz}, {0, 0, 0, 1}};
        css_matrix_mul(to, m);
        css_matrix_mul(to, back);
        double* tm = (double*) lctx_alloc(l, sizeof(double) * 16);
        if (tm == NULL) {
            return;
        }
        for (int k = 0; k < 16; k++) {
            tm[k] = to[k / 4][k % 4];
        }
        b->tm = tm;
        l->t->has_transform = true;
    }
    double bx0 = (double) b->x / LU_ONE, by0 = (double) b->y / LU_ONE;
    double bx1 = bx0 + (double) b->w / LU_ONE, by1 = by0 + (double) b->h / LU_ONE;
    if (b->kind != LB_INLINE && b->kind != LB_TEXT && b->kind != LB_BR) {
        union_rect(r, bx0, by0, bx1, by1);
    }
    if (b->flags & LBF_INLINE_CHILDREN) {
        for (const lfrag* f = b->frags; f; f = f->next) {
            double fx = (double) f->x / LU_ONE, fy = (double) f->y / LU_ONE;
            union_rect(r, fx, fy, fx + (double) f->w / LU_ONE, fy + (double) f->h / LU_ONE);
            if (f == b->frags_last) {
                break;
            }
        }
    }
    for (lbox* c = b->first; c && !l->oom; c = c->next) {
        double cr[4];
        effects(l, c, depth + 1, cr);
        if (cr[0] > cr[2]) {
            continue;
        }
        if (b->flags & LBF_CLIP) {
            cr[0] = cr[0] < bx0 ? bx0 : cr[0];
            cr[1] = cr[1] < by0 ? by0 : cr[1];
            cr[2] = cr[2] > bx1 ? bx1 : cr[2];
            cr[3] = cr[3] > by1 ? by1 : cr[3];
            if (cr[2] <= cr[0] || cr[3] <= cr[1]) {
                continue;
            }
        }
        union_rect(r, cr[0], cr[1], cr[2], cr[3]);
    }
    if ((b->flags & LBF_EFFECTS) && r[0] <= r[2]) {
        int32_t* ink = (int32_t*) lctx_alloc(l, sizeof(int32_t) * 4);
        if (ink == NULL) {
            return;
        }
        double lim = 1.0e9;
        for (int k = 0; k < 4; k++) {
            double v = r[k] < -lim ? -lim : r[k] > lim ? lim : r[k];
            ink[k] = k < 2 ? (int32_t) (v < 0 ? v - 1 : v) : (int32_t) (v < 0 ? v : v + 1);  // outward
        }
        b->ink = ink;
    }
    if (b->tm && r[0] <= r[2]) {
        // As the parent sees it: the corners through the matrix.
        double q[4] = {1, 1, 0, 0};
        for (int k = 0; k < 4; k++) {
            double px = k & 1 ? r[2] : r[0], py = k & 2 ? r[3] : r[1];
            double wq = b->tm[12] * px + b->tm[13] * py + b->tm[15];
            if (!(wq > 1e-9)) {
                return;  // behind the viewer: leave it untransformed
            }
            double sx = (b->tm[0] * px + b->tm[1] * py + b->tm[3]) / wq;
            double sy = (b->tm[4] * px + b->tm[5] * py + b->tm[7]) / wq;
            if (k == 0) {
                q[0] = q[2] = sx, q[1] = q[3] = sy;
            }
            q[0] = sx < q[0] ? sx : q[0];
            q[1] = sy < q[1] ? sy : q[1];
            q[2] = sx > q[2] ? sx : q[2];
            q[3] = sy > q[3] ? sy : q[3];
        }
        for (int k = 0; k < 4; k++) {
            r[k] = q[k];
        }
    }
}

bool lbox_screen_matrix(const lbox* b, double m[4][4]) {
    bool any = false;
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            m[r][c] = r == c;
        }
    }
    for (uint32_t depth = 0; b && depth <= LAYOUT_MAX_DEPTH + 8; b = b->parent, depth++) {
        if (!b->tm) {
            continue;
        }
        // m = tm * flat(m): the content flattened into b's plane.
        if (any) {
            for (int k = 0; k < 4; k++) {
                m[2][k] = m[k][2] = 0;
            }
            m[2][2] = 1;
        }
        double o[4][4];
        for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 4; c++) {
                o[r][c] = b->tm[r * 4] * m[0][c] + b->tm[r * 4 + 1] * m[1][c] + b->tm[r * 4 + 2] * m[2][c]
                          + b->tm[r * 4 + 3] * m[3][c];
            }
        }
        for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 4; c++) {
                m[r][c] = o[r][c];
            }
        }
        any = true;
    }
    return any;
}

static uint32_t argb(const css_value* v, const css_style* st) {
    if (v->type == CV_COLOR && v->kw == K_CURRENTCOLOR) {
        v = &st->v[P_COLOR];
    }
    if (v->type != CV_COLOR) {
        return 0;
    }
    float a = v->num * 255.0f + 0.5f;
    uint32_t alpha = a <= 0 ? 0 : a >= 255 ? 255 : (uint32_t) a;
    return (alpha << 24) | (v->u.rgb & 0xFFFFFF);
}

bool lhas_background(const css_style* st) {
    return (argb(&st->v[P_BACKGROUND_COLOR], st) >> 24) != 0 || lhas_bg_images(st);
}

bool lhas_bg_images(const css_style* st) {
    const css_value* v = &st->v[P_BACKGROUND_IMAGE];
    const css_value* it = (const css_value*) v->u.p;
    for (uint32_t k = 0; v->type == CV_LIST && k < v->n; k++) {
        if (it[k].type != CV_KW) {
            return true;
        }
    }
    return false;
}

bool layout_document(layout_tree* t, dom_document* doc, const layout_fonts* fonts, uint32_t vw, uint32_t vh,
                     layout_image_fn image, void* image_ctx) {
    *t = (layout_tree){0};
    t->fonts = fonts;
    t->image = image;
    t->image_ctx = image_ctx;
    t->vw = vw;
    t->vh = vh;
    t->quirks = doc->quirks == DOM_QUIRKS;
    t->root_bg = 0xFFFFFFFFu;
    clear_boxes(doc);
    lctx l = {0};
    l.t = t;
    l.doc = doc;
    l.icb_h = (lu) vh * LU_ONE;
    bool ok = lbuild(&l, doc);
    lbox* icb = t->root;
    if (ok && icb) {
        icb->w = (lu) vw * LU_ONE;
        lblock_content(&l, icb, l.icb_h);
        icb->h = l.icb_h;
        t->doc_w = (lu) vw * LU_ONE;
        t->doc_h = (lu) vh * LU_ONE;
        finalize(t, icb, 0, 0);
        place_oof(&l, icb, 0, false);
        double ink[4];
        effects(&l, icb, 0, ink);
        lbox* html = icb->first;
        if (html) {
            grow_doc(t, html->x + html->w + html->m[1], html->y + html->h + html->m[2]);
            // The canvas takes the root's background, or the body's.
            const lbox* src = html;
            if (!lhas_background(html->st)) {
                for (lbox* c = html->first; c; c = c->next) {
                    if (c->node && c->node->tag == TAG_BODY && c->node->ns == DOM_NS_HTML) {
                        src = c;
                        break;
                    }
                }
            }
            uint32_t bg = argb(&src->st->v[P_BACKGROUND_COLOR], src->st);
            if ((bg >> 24) != 0) {
                t->root_bg = bg;
            }
            t->bg_box = lhas_bg_images(src->st) ? src : NULL;
        }
    }
    hbuf_free(&l.items);
    hbuf_free(&l.floats);
    hbuf_free(&l.flex);
    hbuf_free(&l.gvirt);
    hbuf_free(&l.lines);
    t->out_of_memory = !ok || l.oom;
    return !t->out_of_memory;
}

void layout_free(layout_tree* t, dom_document* doc) {
    if (doc) {
        clear_boxes(doc);
    }
    arena_free(&t->mem);
    *t = (layout_tree){0};
}

// ---- the geometry dump ----

static void put_s(hbuf* out, const char* s) {
    while (*s) {
        hbuf_putc(out, (uint8_t) *s++);
    }
}

static void put_u(hbuf* out, uint64_t v) {
    char tmp[24];
    int n = 0;
    do {
        tmp[n++] = (char) ('0' + v % 10);
        v /= 10;
    } while (v);
    while (n) {
        hbuf_putc(out, (uint8_t) tmp[--n]);
    }
}

// A LayoutUnit exactly, as JavaScript prints the same double.
static void put_lu(hbuf* out, lu v) {
    if (v < 0) {
        hbuf_putc(out, '-');
        v = -v;
    }
    put_u(out, (uint64_t) (v / LU_ONE));
    uint32_t frac = (uint32_t) (v % LU_ONE);
    if (frac) {
        hbuf_putc(out, '.');
        uint32_t f = frac * 15625;  // /64 = *15625 / 1000000
        char d[6];
        for (int k = 5; k >= 0; k--) {
            d[k] = (char) ('0' + f % 10);
            f /= 10;
        }
        int n = 6;
        while (n > 1 && d[n - 1] == '0') {
            n--;
        }
        for (int k = 0; k < n; k++) {
            hbuf_putc(out, (uint8_t) d[k]);
        }
    }
}

// px to the nearest LayoutUnit, saturated.
static lu lu_round_d(double v) {
    v = v * LU_ONE;
    if (!(v > -2.0e9 && v < 2.0e9)) {
        return v > 0 ? 2000000000 : v < 0 ? -2000000000 : 0;
    }
    return (lu) (v < 0 ? v - 0.5 : v + 0.5);
}

// The bounding box of rectangle (x, y, w, h) of box b on the screen, as
// getBoundingClientRect gives it.
static void put_rect_of(hbuf* out, const layout_tree* t, const lbox* b, lu x, lu y, lu w, lu h);

static void put_rect(hbuf* out, lu x, lu y, lu w, lu h) {
    put_lu(out, x);
    hbuf_putc(out, ' ');
    put_lu(out, y);
    hbuf_putc(out, ' ');
    put_lu(out, w);
    hbuf_putc(out, ' ');
    put_lu(out, h);
    hbuf_putc(out, '\n');
}

static void put_rect_of(hbuf* out, const layout_tree* t, const lbox* b, lu x, lu y, lu w, lu h) {
    double m[4][4];
    if (!t->has_transform || !lbox_screen_matrix(b, m)) {
        put_rect(out, x, y, w, h);
        return;
    }
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    for (int k = 0; k < 4; k++) {
        double px = (double) (x + (k & 1 ? w : 0)) / LU_ONE, py = (double) (y + (k & 2 ? h : 0)) / LU_ONE;
        double q = m[3][0] * px + m[3][1] * py + m[3][3];
        double sx = (m[0][0] * px + m[0][1] * py + m[0][3]) / q, sy = (m[1][0] * px + m[1][1] * py + m[1][3]) / q;
        x0 = k == 0 || sx < x0 ? sx : x0;
        x1 = k == 0 || sx > x1 ? sx : x1;
        y0 = k == 0 || sy < y0 ? sy : y0;
        y1 = k == 0 || sy > y1 ? sy : y1;
    }
    // Blink makes a LayoutRect of it: position and size each rounded to a
    // LayoutUnit.
    put_rect(out, lu_round_d(x0), lu_round_d(y0), lu_round_d(x1 - x0), lu_round_d(y1 - y0));
}

bool layout_dump(const layout_tree* t, const dom_document* doc, hbuf* out, layout_dump_flush flush, void* ctx) {
    put_s(out, "viewport ");
    put_u(out, t->vw);
    hbuf_putc(out, ' ');
    put_u(out, t->vh);
    hbuf_putc(out, '\n');
    uint32_t index = 0;
    const dom_node* n = doc->root->first;
    while (n != NULL) {
        if (n->type == DOM_ELEMENT) {
            put_u(out, index++);
            hbuf_putc(out, ' ');
            hbuf_push(out, n->name, n->name_len);
            hbuf_putc(out, ' ');
            const lbox* b = (const lbox*) n->box;
            if (b == NULL || ((b->kind == LB_INLINE || b->kind == LB_BR) && b->frags == NULL)) {
                put_s(out, "0 0 0 0\n");
            } else {
                put_rect_of(out, t, b, b->x, b->y, b->w, b->h);
            }
            for (const dom_node* c = n->first; c; c = c->next) {
                const lbox* tb = (const lbox*) c->box;
                if (c->type != DOM_TEXT || tb == NULL) {
                    continue;
                }
                for (const lfrag* f = tb->frags; f; f = f->next) {
                    if (f->box == tb) {
                        put_s(out, "t ");
                        put_rect_of(out, t, tb, f->x, f->y, f->w, f->h);
                    }
                    if (f == tb->frags_last) {
                        break;
                    }
                }
            }
            if (flush != NULL && out->len >= 65536 && !out->failed) {
                flush(ctx, out->p, out->len);
                out->len = 0;
            }
        }
        if (n->first != NULL && n->type == DOM_ELEMENT) {
            n = n->first;
            continue;
        }
        while (n != NULL && n->next == NULL) {
            n = n->parent;
            if (n == doc->root) {
                n = NULL;
            }
        }
        if (n != NULL) {
            n = n->next;
        }
    }
    if (flush != NULL && out->len != 0 && !out->failed) {
        flush(ctx, out->p, out->len);
        out->len = 0;
    }
    return !out->failed;
}

// ---- hit testing ----

static bool inside(lu x, lu y, lu bx, lu by, lu bw, lu bh) {
    return x >= bx && y >= by && x < bx + bw && y < by + bh;
}

// (x, y) in the coordinates of b's untransformed box: through the inverse
// of its transform; false when no point of it is there (singular, behind
// the viewer).
static bool untransform(const lbox* b, lu* x, lu* y) {
    if (b->tm == NULL) {
        return true;
    }
    double h[9], inv[9];
    css_matrix_plane(b->tm, h);
    if (!css_invert3(h, inv)) {
        return false;
    }
    double px = (double) *x / LU_ONE, py = (double) *y / LU_ONE;
    double w = inv[6] * px + inv[7] * py + inv[8];
    if (!(w > 1e-9)) {
        return false;
    }
    double ux = (inv[0] * px + inv[1] * py + inv[2]) / w * LU_ONE, uy = (inv[3] * px + inv[4] * py + inv[5]) / w * LU_ONE;
    if (!(ux > -1e15 && ux < 1e15 && uy > -1e15 && uy < 1e15)) {
        return false;
    }
    *x = (lu) ux;
    *y = (lu) uy;
    return true;
}

static dom_node* hit_box(const lbox* b, lu x, lu y, uint32_t depth) {
    if (depth > LAYOUT_MAX_DEPTH + 8 || !untransform(b, &x, &y)) {
        return NULL;
    }
    if (b->flags & LBF_INLINE_CHILDREN) {
        dom_node* found = NULL;
        for (const lfrag* f = b->frags; f; f = f->next) {
            const lbox* o = f->box;
            if (o->flags & LBF_OOF) {
                // Its fragment is a zero-size placeholder: the box is elsewhere.
                dom_node* d = hit_box(o, x, y, depth + 1);
                found = d ? d : found;
                continue;
            }
            lu ox = x, oy = y;
            if (o->tm && !untransform(o, &ox, &oy)) {
                continue;
            }
            if (!inside(ox, oy, f->x, f->y, f->w, f->h)) {
                continue;
            }
            if (o->kind == LB_TEXT || o->kind == LB_INLINE || o->kind == LB_BR) {
                found = o->node ? o->node : found;
            } else {
                dom_node* d = hit_box(o, x, y, depth + 1);
                found = d ? d : o->node;
            }
        }
        if (found) {
            return found;
        }
    } else {
        dom_node* found = NULL;
        for (const lbox* c = b->first; c; c = c->next) {
            lu cx = x, cy = y;
            if (c->tm && !untransform(c, &cx, &cy)) {
                continue;
            }
            // Descendants may lie outside their parent (absolute boxes in a
            // zero-height body, overflow): only a clipping box limits them.
            if (!(c->flags & LBF_CLIP) || inside(cx, cy, c->x, c->y, c->w, c->h)) {
                dom_node* d = hit_box(c, x, y, depth + 1);
                if (d) {
                    found = d;
                }
            }
        }
        if (found) {
            return found;
        }
    }
    return inside(x, y, b->x, b->y, b->w, b->h) ? b->node : NULL;
}

dom_node* layout_hit(const layout_tree* t, int32_t x, int32_t y) {
    if (t->root == NULL) {
        return NULL;
    }
    return hit_box(t->root, (lu) x * LU_ONE, (lu) y * LU_ONE, 0);
}

bool layout_node_top(const dom_node* n, int32_t* y) {
    const lbox* b = (const lbox*) n->box;
    if (b == NULL) {
        return false;
    }
    *y = (int32_t) (b->y >> 6);
    return true;
}
