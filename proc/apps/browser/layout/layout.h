#pragma once
// Layout (CSS 2 visual formatting model): the box tree built from the
// styled DOM, block layout with margin collapsing, inline layout with line
// breaking, lists and tables. Geometry is in LayoutUnits (1/64 px) and
// follows Blink's rounding wherever it is observable, so the boxes can be
// compared with Chrome's getBoundingClientRect() (tools/layout_test).
// Text is measured with the hand-written TrueType engine (proc/lib/ttf):
// DejaVu Sans for every family but monospace (DejaVu Sans Mono), one weight.

#include <stdbool.h>
#include <stdint.h>
#include "../html/dom.h"
#include "../../../lib/ttf/ttf.h"

#pragma GCC visibility push(hidden)

typedef int32_t lu;  // a LayoutUnit: 1/64 px
#define LU_ONE 64

enum { LF_SANS, LF_MONO, LF_COUNT };

typedef struct {
    ttf_font face[LF_COUNT];
    bool ok[LF_COUNT];
} layout_fonts;

typedef struct lbox lbox;
typedef struct lfrag lfrag;

typedef struct {
    arena mem;
    lbox* root;          // the initial containing block (the viewport)
    lu doc_w, doc_h;     // the scrollable size of the document
    uint32_t vw, vh;
    const layout_fonts* fonts;
    bool quirks;
    bool out_of_memory;
    uint32_t boxes;
    uint32_t root_bg;    // the canvas background (0xAARRGGBB)
} layout_tree;

// Lays out the styled document (css_style_document() first) for a
// viewport of vw x vh pixels. Sets every element's and text node's
// node->box. False when out of memory (the tree is then unusable).
bool layout_document(layout_tree* t, dom_document* doc, const layout_fonts* fonts, uint32_t vw, uint32_t vh);
void layout_free(layout_tree* t, dom_document* doc);

// The geometry dump: "viewport W H", then one line per element in tree
// order, "<index> <name> <x> <y> <width> <height>" (the border box, or for
// an inline the union of its fragments; 0 0 0 0 without a box), each
// followed by "t <x> <y> <width> <height>" for every line fragment of its
// text children. Streams like css_dump_styles(). False when out of memory.
typedef void (*layout_dump_flush)(void* ctx, const uint8_t* data, uint32_t len);
bool layout_dump(const layout_tree* t, const dom_document* doc, hbuf* out, layout_dump_flush flush, void* ctx);

// The innermost DOM node at document position (x, y) px: a text node or
// an element; NULL over nothing but the canvas.
dom_node* layout_hit(const layout_tree* t, int32_t x, int32_t y);
// The document y (px, rounded down) of node's box top; false without a box.
bool layout_node_top(const dom_node* n, int32_t* y);

// Painting: a painter owns the glyph cache (keep one per font set).
// layout_paint() paints the document rectangle (doc_x, doc_y, w, h) into
// px (w * h pixels, 0xAARRGGBB, opaque).
typedef struct layout_painter layout_painter;
layout_painter* layout_painter_new(const layout_fonts* fonts);
void layout_painter_free(layout_painter* p);
void layout_paint(layout_painter* p, const layout_tree* t, uint32_t* px, uint32_t w, uint32_t h, int32_t doc_x,
                  int32_t doc_y);

#pragma GCC visibility pop
