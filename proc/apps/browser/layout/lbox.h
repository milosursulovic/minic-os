#pragma once
// Layout internals shared by build.c, block.c, inline.c, table.c and
// layout.c: the box tree, fonts, and the layout context.

#include "layout.h"
#include "../css/props.h"
#include "../css/transform.h"

#pragma GCC visibility push(hidden)

// Boxes deeper than this are not built (their content is not shown):
// layout recurses once per nesting level and the browser's threads have
// 1MB stacks. Chrome's HTML parser stops nesting at 512 too.
#define LAYOUT_MAX_DEPTH 512

#define LU_NONE INT32_MIN

enum {
    LB_BLOCK,     // a block container (block-level, or inline-level with LBF_INLINE_LEVEL: inline-block)
    LB_INLINE,    // an inline box
    LB_TEXT,      // a run of text (one DOM text node)
    LB_BR,        // a forced line break
    LB_REPLACED,  // a replaced element (img, canvas, svg...): a box of its own size
    LB_TABLE,     // a table wrapper (block-level, or inline-level: inline-table)
    LB_TGROUP,    // a row group
    LB_TROW,
    LB_TCELL,     // a table cell (a block container)
    LB_TCAPTION,  // a table caption (a block container)
    LB_MARKER,    // an inside list marker (inline-level, in the item's first line)
};

#define LBF_ANON 1               // anonymous: no node; inherits st, has no margins/borders/padding/background
#define LBF_INLINE_LEVEL 2       // LB_BLOCK/LB_TABLE/LB_REPLACED placed in a line
#define LBF_BFC 4                // establishes a block formatting context (margins don't collapse through)
#define LBF_LIST_ITEM 8          // display: list-item (has a marker)
#define LBF_INLINE_CHILDREN 16   // a block container whose children are all inline-level: lines
#define LBF_INTRINSIC 32         // min_w / max_w are valid
#define LBF_COLLAPSE_THROUGH 64  // a block whose top and bottom margins collapse together (empty)
#define LBF_HAS_LINES 128        // LBF_INLINE_CHILDREN: at least one non-empty line
#define LBF_ROOT 256             // the root element's box
#define LBF_CLIP 512             // overflow other than visible: children are clipped when painted
#define LBF_OOF 1024             // absolutely positioned (absolute / fixed): out of flow
#define LBF_POSITIONED 2048      // position other than static: a containing block for absolute descendants
#define LBF_STACK 4096           // positioned with an integer z-index: a stacking context of its own
#define LBF_FIXED_H 8192         // forced_h is the box's specified height (an absolute box between top and bottom)
#define LBF_POS_INSIDE 16384     // LBF_INLINE_CHILDREN: some content on its lines is positioned (painted apart)
#define LBF_FLOAT 32768          // floated: out of flow, in its block formatting context's exclusion space
#define LBF_FLOAT_INSIDE 65536   // LBF_INLINE_CHILDREN: floats among its inline content
#define LBF_FLEX 131072          // display: flex / inline-flex: its children are flex items
#define LBF_ZITEM 262144         // a flex item with an integer z-index: a stacking context, not positioned
#define LBF_OPACITY 524288       // opacity below 1: a stacking context painted as a group, z-index 0 unless positioned
#define LBF_TRANSFORM 1048576    // a transform: a stacking context and containing block, tm its matrix
#define LBF_FILTER 2097152       // a filter: a stacking context and containing block, painted through it
#define LBF_GRID 4194304         // display: grid / inline-grid: its children are grid items
#define LBF_GRID_CB 8388608      // LBF_GRID, the containing block of out-of-flow boxes: keeps its grid (lbox.grid)
#define LBF_LANES 16777216       // LBF_GRID with display: grid-lanes / inline-grid-lanes: items stacked in lanes

typedef struct {
    lu pos;  // the largest positive margin
    lu neg;  // the most negative margin
} lstrut;

// A table cell's collapsed borders (border-collapse: collapse), resolved
// against its neighbours' and the table's (CSS 2 17.6.2.1): for each side
// the winning border's full width and whose border it is - the style and
// side to take its style and color from.
#define LCB_RIGHT_EDGE 1   // the cell ends at the table's right edge
#define LCB_BOTTOM_EDGE 2  // ... its bottom edge
typedef struct {
    lu w[4];
    const css_style* st[4];
    uint8_t side[4];
    uint8_t edges;
} lcborder;

struct lbox {
    uint8_t kind;
    uint8_t face;  // LF_*: the font of this box's text
    uint32_t flags;
    dom_node* node;        // NULL when anonymous
    const css_style* st;   // anonymous boxes: the parent's
    lbox* parent;
    lbox* first;
    lbox* last;
    lbox* next;
    char* text;            // LB_TEXT: after white-space processing and text-transform
    uint32_t len;
    // The border box; relative to the parent's border box until layout ends,
    // then document coordinates.
    lu x, y, w, h;
    lu m[4], b[4], p[4];   // used margins, border widths, paddings: top, right, bottom, left
    lu base_first;         // first / last line baseline below the border-box top, LU_NONE
    lu base_last;
    lstrut mt, mb;         // the margins collapsing through the top / bottom border edges
    lu min_w, max_w;       // min-/max-content border-box widths (LBF_INTRINSIC)
    lu cmin_w;             // LB_BLOCK: min_w from its content alone (width / min / max not applied)
    lu auto_h;             // LB_BLOCK: its border-box height from its content (height / min / max not applied)
    lfrag* frags;          // LBF_INLINE_CHILDREN: the line fragments, in order
    lfrag* frags_last;
    uint32_t col, row, span, rspan;  // table cells
    int32_t ordinal;       // list items: the marker's number
    const layout_image* img;  // LB_REPLACED <img>: its image, NULL without one
    const layout_image** bg;  // the background layers' images (NULL entries: none), or NULL
    uint32_t nbg;
    lu slice_w;               // LB_INLINE: the widths of all its fragments, end to end
    lu forced_h;              // LBF_FIXED_H: the border-box height
    int32_t z;                // LBF_POSITIONED: z-index (auto: 0)
    lcborder* cb;             // LB_TCELL in a table with collapsing borders, else NULL
    const double* tm;         // LBF_TRANSFORM: document px -> document px, 4x4 row-major (origin applied)
    const int32_t* ink;       // LBF_TRANSFORM / LBF_FILTER: x0, y0, x1, y1 of what its subtree paints, document px, before its own transform
    void* grid;               // LBF_GRID_CB: its last layout's grid (grid.c), for the out-of-flow boxes it holds
};

// What makes a box the containing block of absolute / fixed descendants
// besides being positioned.
#define LBF_EFFECTS (LBF_TRANSFORM | LBF_FILTER)
// The matrix taking b's document px to the screen's: every transformed
// ancestor's (and its own) applied, flattened between them; false (m the
// identity) when none is transformed.
bool lbox_screen_matrix(const lbox* b, double m[4][4]);

// One piece of inline content on one line.
#define LFRAG_START 1  // an inline box's fragment holding its start edge
#define LFRAG_END 2    // ... its end edge
struct lfrag {
    lbox* box;      // LB_TEXT, LB_INLINE, LB_BR, or an atomic inline
    lu x, y, w, h;  // text: the text's box (ascent + descent); inline: border box; relative to the block's border box
    lu baseline;    // the baseline's y, same coordinates
    uint32_t start; // LB_TEXT: the bytes [start, start + len) of box->text
    uint32_t len;
    uint8_t edges;
    lu expand;      // justified text: extra space per U+0020, in 1/65536 px
    lu slice_x;     // inline: where this fragment starts in the box's fragments laid end to end
    lfrag* next;
};

// A font at a size, measured the way Blink does it: advances in 1/65536 px
// (HarfBuzz's 16.16 positions), ascent and descent rounded to whole pixels.
typedef struct {
    const layout_fonts* fonts;
    uint8_t face;
    float size;        // the size the font is used at (Blink keys fonts by size in 1/100 px)
    float scale;       // size / units per em
    lu ascent, descent;
    lu line_spacing;   // ascent + descent + line gap: line-height normal
    lu x_height;
    int64_t letter_spacing;  // per character, 1/65536 px
    int64_t word_spacing;    // per U+0020
} lfont;

void lfont_get(const layout_fonts* fonts, const lbox* b, lfont* out);
// The advance of code point cp in 1/65536 px (letter-spacing included;
// word-spacing too for U+0020); falls back to the other family's face for
// a code point this one lacks.
int64_t lfont_advance(const lfont* f, uint32_t cp);
// The glyph for cp and the face it comes from (the same fallback as
// lfont_advance).
uint32_t lfont_glyph(const lfont* f, uint32_t cp, uint8_t* face);
// The used line-height of box b in its font.
lu lfont_line_height(const lfont* f, const css_style* st);
uint32_t lfont_utf8(const char* s, uint32_t len, uint32_t* i);  // decodes at *i, advances it

typedef struct {
    layout_tree* t;
    dom_document* doc;
    bool oom;
    hbuf items;    // inline.c: a stack of item arrays (nested formatting contexts above)
    hbuf lines;    // inline.c: the same for lines
    void* open;    // inline.c: the inline boxes open on a line (one line at a time)
    lu icb_h;      // the viewport's height
    // The current block formatting context's floats (float.c): floats[fbase..]
    // in its coordinates (the root's border box), and where the block being
    // laid out has its border box there (its parent's estimate, corrected
    // by laying it out again if floats were involved).
    hbuf floats;
    uint32_t fbase;
    lu float_top;  // no float may start above an earlier one
    lu cur_x, cur_y;
    uint32_t relayouts;  // a budget: a hostile page can't make re-layout exponential
    hbuf flex;           // flex.c: a stack of item and line arrays (nested containers above)
    hbuf gvirt;          // grid.c: a subgrid's items gathered for the grid it is in
    const void* gsub;    // grid.c: the subgrid being laid out by its parent grid, and where it is there
} lctx;

lbox* lbox_new(lctx* l, uint8_t kind, dom_node* node, const css_style* st);
// A background of its own: a color that isn't transparent, or an image
// layer other than none (even one that didn't load).
bool lhas_background(const css_style* st);
// An image layer other than none (a URL, loaded or not, or a gradient).
bool lhas_bg_images(const css_style* st);
void* lctx_alloc(lctx* l, uint64_t size);
bool lbuild(lctx* l, dom_document* doc);  // l->t->root

// Lengths. A percentage of basis (-1: indefinite, percentages give 0 and
// *pct_unresolved is set when given).
lu llen(const css_value* v, const css_style* st, lu basis, bool* is_auto);
bool lis_auto(const css_value* v);
// Margins, borders and paddings of b against a containing block cb_w wide
// (auto margins: 0 and flagged in auto_ml / auto_mr).
void ledges(lbox* b, lu cb_w, bool* auto_ml, bool* auto_mr);

// block.c
void lblock_width(lctx* l, lbox* b, lu cb_w);       // a block-level box in normal flow
void lblock_content(lctx* l, lbox* b, lu cb_h);     // lays out b's content for its width b->w; sets h
void llayout_atomic(lctx* l, lbox* b, lu cb_w, lu cb_h);  // an inline-level box: width, content, baseline
void lintrinsic(lctx* l, lbox* b);                  // b->min_w / max_w (border box)
// The margin-box contribution of b to its parent's min/max-content width.
void lcontribution(lctx* l, lbox* b, lu* min, lu* max);
lu lspec_height(const lbox* b, lu cb_h);            // the border-box height b's style gives, or LU_NONE
lu lclamp_height(const lbox* b, lu h, lu cb_h);     // min-/max-height applied to a border-box height
// A width property (P_WIDTH / P_MIN_WIDTH / P_MAX_WIDTH) as a border-box
// width against cb_w, LU_NONE for auto / none.
lu lwidth_value(lctx* l, lbox* b, int p, lu cb_w);
lu lclamp_width(lctx* l, lbox* b, lu w, lu cb_w);   // min-/max-width applied to a border-box width
lu lheight_limit(const lbox* b, int p, lu cb_h);    // P_MIN_HEIGHT / P_MAX_HEIGHT as a border-box height, or LU_NONE
void lreplaced_box(lctx* l, lbox* b, lu cb_w, lu cb_h, lu* w, lu* h);  // a replaced box's border-box size
// A replaced box's border-box size along one axis for border-box size s
// along the other (from_width: s is the width), through its aspect ratio,
// unclamped; LU_NONE when it has none.
lu lreplaced_transfer(const lbox* b, lu s, bool from_width);
bool lmay_relayout(lctx* l);                        // takes one from the re-layout budget

// flex.c: b's items in its content box cw wide (cb_h: b's containing
// block's height for b's own height, -1: indefinite); returns the content
// height and sets b's baselines.
lu lflex_layout(lctx* l, lbox* b, lu cw, lu cb_h);
void lflex_intrinsic(lctx* l, lbox* b, lu* min, lu* max);  // content-box min-/max-content widths
// The static position of absolutely positioned child c (margin box mw x mh)
// of flex container f: its margin box's top left from f's border box.
// grid.c: a grid container's content (b->w set), its content height; and
// its content-box min-/max-content widths.
lu lgrid_layout(lctx* l, lbox* b, lu cw, lu cb_h);
// An out-of-flow box c whose containing block is grid g (LBF_GRID_CB, laid
// out, document coordinates): narrows the containing block (x, y, w, h: g's
// padding box) to the grid area c's grid-placement properties give (CSS
// Grid 9.1) and, for g's own children, puts c's static position at its
// start. lgrid_oof_align aligns c (laid out there) by justify-/align-self
// in the axes where both insets are auto.
void lgrid_oof_area(lctx* l, const lbox* g, lbox* c, lu* x, lu* y, lu* w, lu* h);
void lgrid_oof_align(const lbox* g, lbox* c, lu x, lu y, lu w, lu h);
void lgrid_intrinsic(lctx* l, lbox* b, lu* min, lu* max);
void lflex_static_position(const lbox* f, const lbox* c, lu mw, lu mh, lu* x, lu* y);

// inline.c
// The lines of b in a content box `width` wide (percentage heights of
// atomic inlines against cb_h, -1: indefinite); returns their height.
lu linline_layout(lctx* l, lbox* b, lu width, lu cb_h);
void linline_intrinsic(lctx* l, lbox* b, lu* min, lu* max);
void lcollapse_white_space(lctx* l, lbox* b);       // b: an LBF_INLINE_CHILDREN block

// list.c
// The marker of list item li: K_DISC / K_CIRCLE / K_SQUARE (a symbol),
// K_NONE, or K_INVALID with its text in out.
uint16_t lmarker_text(const lbox* li, char* out, uint32_t cap, uint32_t* len);
lu lmarker_symbol_width(const lfont* f);
void lmarker_bullet(const lfont* f, lu* dx, lu* dy, lu* size);  // the bullet in a symbol marker's box
lu lmarker_outside_offset(const lfont* f, lu width, bool symbol);  // an outside marker's x from the content edge
void lmarker_layout(lctx* l, lbox* m);

// The out-of-flow boxes, laid out once everything else is (positions in
// document coordinates): containing blocks, static positions, CSS 2
// 10.3.7 / 10.6.4. layout.c gives lfinalize.
void lposition_oof(lctx* l, lbox* b, lu cbx, lu cby, lu cbw, lu cbh);
// position: relative's offset of b against a containing block cbw x cbh (cbh < 0: indefinite).
void lrelative_offset(const lbox* b, lu cbw, lu cbh, lu* dx, lu* dy);

// float.c - the exclusion space of the current block formatting context.
typedef struct {
    lu x0, y0, x1, y1;  // the margin box
    // The index (float.c): the previous float on the same side, the
    // previous one there whose bottom is lower, the last one on the other
    // side (LFLOAT_NONE: none in this formatting context), and the lowest
    // bottom on each side so far.
    uint32_t prev, lower, other;
    lu max_y1[2];
    uint8_t right;
} lfloat;
#define LFLOAT_NONE UINT32_MAX
typedef struct {
    uint32_t fbase, count;
    lu float_top, cur_x, cur_y;
} lbfc_state;
void lbfc_enter(lctx* l, lbfc_state* saved);  // a new formatting context at (0, 0)
void lbfc_leave(lctx* l, const lbfc_state* saved);
bool lfloats_any(const lctx* l);
// The room between the floats for a band [y, y + h) (h 0: the line at y)
// within [xl, xr).
void lfloat_band(const lctx* l, lu y, lu h, lu xl, lu xr, lu* left, lu* right);
lu lfloat_next_bottom(const lctx* l, lu y);  // the first float bottom below y, or LU_NONE
lu lfloat_clear(const lctx* l, uint16_t clear); // the bottom of the floats `clear` (K_LEFT/K_RIGHT/K_BOTH) clears, or LU_NONE
lu lfloat_bottom(const lctx* l);                // of every float, or LU_NONE
// Places float box b (laid out; margin box mw x mh) no higher than y within
// [xl, xr) (CSS 2 9.5.1); returns its margin box's top left.
void lfloat_place(lctx* l, const lbox* b, lu mw, lu mh, lu y, lu xl, lu xr, lu* ox, lu* oy);

// table.c
// mode: LTABLE_BLOCK in normal flow (auto margins), LTABLE_INLINE shrink-to-
// fit in cb_w, LTABLE_FILL an auto width filling cb_w (a stretched grid item).
enum { LTABLE_BLOCK, LTABLE_INLINE, LTABLE_FILL };
void ltable_layout(lctx* l, lbox* t, lu cb_w, lu cb_h, int mode);
void ltable_intrinsic(lctx* l, lbox* t);

static inline lstrut lstrut_of(lu m) {
    lstrut s = {m > 0 ? m : 0, m < 0 ? m : 0};
    return s;
}
static inline lstrut lstrut_merge(lstrut a, lstrut b) {
    lstrut s = {a.pos > b.pos ? a.pos : b.pos, a.neg < b.neg ? a.neg : b.neg};
    return s;
}
static inline lu lstrut_sum(lstrut s) {
    return s.pos + s.neg;
}
static inline lu lhbp(const lbox* b) {
    return b->b[1] + b->b[3] + b->p[1] + b->p[3];
}
static inline lu lvbp(const lbox* b) {
    return b->b[0] + b->b[2] + b->p[0] + b->p[2];
}
static inline lu lmax(lu a, lu b) {
    return a > b ? a : b;
}
static inline lu lmin(lu a, lu b) {
    return a < b ? a : b;
}
// Blink's LayoutUnit(float): truncation toward zero.
static inline lu lu_from_px(float px) {
    float v = px * 64.0f;
    if (v > 2.0e9f) {
        return 2000000000;
    }
    if (v < -2.0e9f) {
        return -2000000000;
    }
    return (lu) v;
}
// 1/65536 px to a LayoutUnit, rounding up (Blink's LayoutUnit::FromFloatCeil
// of a text width).
static inline lu lu_from_hu_ceil(int64_t hu) {
    return (lu) ((hu + 1023) >> 10);
}
// In-flow and block-level (an out-of-flow box is neither block- nor inline-level).
static inline bool lblock_level(const lbox* b) {
    return !(b->flags & (LBF_INLINE_LEVEL | LBF_OOF | LBF_FLOAT))
           && (b->kind == LB_BLOCK || b->kind == LB_TABLE || b->kind == LB_REPLACED);
}
static inline bool loof(const lbox* b) {
    return (b->flags & LBF_OOF) != 0;
}
static inline bool lfloating(const lbox* b) {
    return (b->flags & LBF_FLOAT) != 0;
}
// Out of flow: absolutely positioned or floated.
static inline bool lout(const lbox* b) {
    return (b->flags & (LBF_OOF | LBF_FLOAT)) != 0;
}
static inline bool latomic(const lbox* b) {
    return (b->flags & LBF_INLINE_LEVEL) != 0;
}
static inline uint16_t lkw(const lbox* b, int p) {
    return b->st->v[p].type == CV_KW ? b->st->v[p].kw : 0;
}

#pragma GCC visibility pop
