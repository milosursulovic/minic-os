// CSS Grid 1: the grid properties' values - parsing (the longhands and the
// grid-row/-column/-area, grid-template and grid shorthands), computed
// values and their getComputedStyle form. Layout reads the structures
// below directly (layout/grid.c).
#pragma once

#include "values.h"

#pragma GCC visibility push(hidden)

// A track size. A breadth is CV_LEN / CV_CALC (a length-percentage, px
// once computed), CV_KW (auto, min-content, max-content) or CV_NUM (fr,
// only as max). One breadth (CSS_GT_ONE) is in both min and max - a lone
// fr has min auto; fit-content(L) has min auto and max L.
enum { CSS_GT_ONE = 0, CSS_GT_MINMAX, CSS_GT_FIT };
typedef struct {
    css_value min, max;
    uint8_t form;
} css_gtrack;

typedef struct {
    const char* s;
    uint32_t n;
} css_gname;

// A track list is a flat array of items: line names, tracks, and repeat()s
// whose body (names and tracks) follows them, n items long.
enum { CSS_GI_NAMES = 1, CSS_GI_TRACK, CSS_GI_REPEAT };
enum { CSS_GR_COUNT = 0, CSS_GR_FILL, CSS_GR_FIT };
typedef struct {
    uint8_t kind;
    uint8_t rep;      // CSS_GI_REPEAT: CSS_GR_*
    uint32_t n;       // CSS_GI_NAMES: names; CSS_GI_REPEAT: items in its body
    uint32_t count;   // CSS_GI_REPEAT, CSS_GR_COUNT: repetitions (clamped to CSS_GRID_MAX_LINES)
    const css_gname* names;
    css_gtrack t;     // CSS_GI_TRACK
} css_gitem;

// The most lines on either axis: repetitions and line numbers are clamped
// so that no grid has more (Blink allows millions; layout keeps tracks as
// ranges, so memory never depends on it).
#define CSS_GRID_MAX_LINES 10000000

// grid-template-areas: a rows x cols table of cell names (n = 0: a null
// cell), and every named area's rectangle (rows [r0, r1), columns [c0, c1)).
typedef struct {
    css_gname name;
    uint32_t r0, r1, c0, c1;
} css_garea;
typedef struct {
    uint32_t rows, cols, nareas;
    const css_gname* cells;
    const css_garea* areas;
} css_gareas;

// Values:
// - grid-template-rows/-columns: none (CV_KW) or CV_GRID_TRACKS (u.p =
//   css_gitem array, n items).
// - grid-auto-rows/-columns: CV_GRID_TRACKS of tracks only.
// - grid-template-areas: none or CV_GRID_AREAS (u.p = css_gareas).
// - grid-auto-flow: CV_KW row or column, n = 1 for dense.
// - grid-row-start etc.: auto (CV_KW) or CV_GRID_LINE: num the integer (0:
//   none), unit 1 for span, u.p / n the name (n = 0: none).
bool css_parse_grid_tracks(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out);
bool css_parse_grid_auto_tracks(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out);
bool css_parse_grid_areas(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out);
bool css_parse_grid_flow(const css_tokens* ts, uint32_t i, uint32_t end, css_value* out);
bool css_parse_grid_line(const css_tokens* ts, uint32_t i, uint32_t end, css_value* out);

// Shorthands. grid-row / grid-column: v[0] start, v[1] end. grid-area:
// v[0..3] row-start, column-start, row-end, column-end. grid-template:
// v[0..2] rows, columns, areas. grid: rows, columns, areas, auto-rows,
// auto-columns, auto-flow.
bool css_parse_grid_line_pair(const css_tokens* ts, uint32_t i, uint32_t end, css_value* v);
bool css_parse_grid_area(const css_tokens* ts, uint32_t i, uint32_t end, css_value* v);
bool css_parse_grid_template(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* v);
bool css_parse_grid(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* v);

// Computed values: lengths to px (percentages stay).
bool css_compute_grid_tracks(arena* mem, const css_value* in, const css_len_ctx* ctx, css_value* out);

void css_put_grid_tracks(hbuf* out, const css_value* v);
void css_put_grid_areas(hbuf* out, const css_value* v);
void css_put_grid_flow(hbuf* out, const css_value* v);
void css_put_grid_line(hbuf* out, const css_value* v);

#pragma GCC visibility pop
