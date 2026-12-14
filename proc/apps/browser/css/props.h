#pragma once
// The CSS properties this browser knows: a registry (name, inherited,
// value grammar, initial value), parsing a declaration's value into
// longhand declarations (shorthands expanded), computed values, and their
// serialization in getComputedStyle's shape.

#include "values.h"

#pragma GCC visibility push(hidden)

// Flags of a property.
#define PF_INH 1      // inherited
#define PF_DUMP 2     // in the computed-style dump (computed == resolved value)
#define PF_NEG 4      // negative lengths allowed
#define PF_PCT 8      // percentages allowed
#define PF_QUIRKY 16  // unitless numbers are px in quirks mode

// Value grammars.
enum {
    PK_KW,       // a keyword from the list
    PK_LEN,      // <length-percentage> (per flags) or a keyword from the list
    PK_COLOR,
    PK_NUM,      // a non-negative <number> or a keyword
    PK_INT,      // an <integer> or a keyword
    PK_BWIDTH,   // border/outline width: <length> | thin | medium | thick
    PK_FSIZE,    // font-size
    PK_FWEIGHT,  // font-weight
    PK_FFAMILY,  // font-family
    PK_LHEIGHT,  // line-height
    PK_TDLINE,   // text-decoration-line
    PK_CONTENT,  // content
    PK_BSPACING, // border-spacing
    PK_LSTYPE,   // list-style-type
    PK_CURSOR,   // cursor
    PK_OPACITY,  // <number> | <percentage>, clamped to 0..1
    PK_BG,       // a background longhand: a list of layers (see props.c)
    PK_TRANSFORM, // transform (transform.c)
    PK_TORIGIN,  // transform-origin
    PK_FILTER,   // filter
    PK_GTRACKS,  // grid-template-rows/-columns (grid.c)
    PK_GAUTO,    // grid-auto-rows/-columns
    PK_GAREAS,   // grid-template-areas
    PK_GFLOW,    // grid-auto-flow
    PK_LDIR,     // grid-lanes-direction: kw normal / row / column, n CSS_LANES_*
    PK_GLINE,    // grid-row-start etc.
    PK_ALIGN,    // align-/justify-items, -self, -content: a keyword from the list, CSS_ALIGN_* flags in n
};

// PK_ALIGN: what accompanies the keyword (css_value.n).
#define CSS_ALIGN_LAST 1    // last baseline
#define CSS_ALIGN_SAFE 2    // safe <position>
#define CSS_ALIGN_UNSAFE 4  // unsafe <position>
#define CSS_ALIGN_LEGACY 8  // justify-items: legacy <left | right | center>
#define CSS_LANES_FILL_REVERSE 1   // grid-lanes-direction: fill-reverse
#define CSS_LANES_TRACK_REVERSE 2  // ... track-reverse

#define PF_D (PF_DUMP)
#define PF_DI (PF_DUMP | PF_INH)
// X(id, name, flags, grammar, initial, keywords)
#define CSS_PROPERTIES(X)                                                                                            \
    X(DISPLAY, "display", PF_D, PK_KW, "inline",                                                                        \
      "none block inline inline-block flex inline-flex grid inline-grid grid-lanes inline-grid-lanes table "      \
      "inline-table table-row-group "         \
      "table-header-group table-footer-group table-row table-cell table-column-group table-column table-caption "    \
      "list-item contents flow-root ruby ruby-text math")                                                            \
    X(POSITION, "position", PF_D, PK_KW, "static", "static relative absolute fixed sticky")                           \
    X(FLOAT, "float", PF_D, PK_KW, "none", "none left right")                                                          \
    X(CLEAR, "clear", PF_D, PK_KW, "none", "none left right both")                                                     \
    X(VISIBILITY, "visibility", PF_DI, PK_KW, "visible", "visible hidden collapse")                                    \
    X(MARGIN_TOP, "margin-top", PF_D | PF_NEG | PF_PCT | PF_QUIRKY, PK_LEN, "0", "auto")                               \
    X(MARGIN_RIGHT, "margin-right", PF_D | PF_NEG | PF_PCT | PF_QUIRKY, PK_LEN, "0", "auto")                           \
    X(MARGIN_BOTTOM, "margin-bottom", PF_D | PF_NEG | PF_PCT | PF_QUIRKY, PK_LEN, "0", "auto")                         \
    X(MARGIN_LEFT, "margin-left", PF_D | PF_NEG | PF_PCT | PF_QUIRKY, PK_LEN, "0", "auto")                             \
    X(PADDING_TOP, "padding-top", PF_D | PF_PCT | PF_QUIRKY, PK_LEN, "0", "")                                          \
    X(PADDING_RIGHT, "padding-right", PF_D | PF_PCT | PF_QUIRKY, PK_LEN, "0", "")                                      \
    X(PADDING_BOTTOM, "padding-bottom", PF_D | PF_PCT | PF_QUIRKY, PK_LEN, "0", "")                                    \
    X(PADDING_LEFT, "padding-left", PF_D | PF_PCT | PF_QUIRKY, PK_LEN, "0", "")                                        \
    X(BORDER_TOP_WIDTH, "border-top-width", PF_D | PF_QUIRKY, PK_BWIDTH, "medium", "")                                 \
    X(BORDER_RIGHT_WIDTH, "border-right-width", PF_D | PF_QUIRKY, PK_BWIDTH, "medium", "")                             \
    X(BORDER_BOTTOM_WIDTH, "border-bottom-width", PF_D | PF_QUIRKY, PK_BWIDTH, "medium", "")                           \
    X(BORDER_LEFT_WIDTH, "border-left-width", PF_D | PF_QUIRKY, PK_BWIDTH, "medium", "")                               \
    X(BORDER_TOP_STYLE, "border-top-style", PF_D, PK_KW, "none", BORDER_STYLES)                                        \
    X(BORDER_RIGHT_STYLE, "border-right-style", PF_D, PK_KW, "none", BORDER_STYLES)                                    \
    X(BORDER_BOTTOM_STYLE, "border-bottom-style", PF_D, PK_KW, "none", BORDER_STYLES)                                  \
    X(BORDER_LEFT_STYLE, "border-left-style", PF_D, PK_KW, "none", BORDER_STYLES)                                      \
    X(BORDER_TOP_COLOR, "border-top-color", PF_D, PK_COLOR, "currentcolor", "")                                        \
    X(BORDER_RIGHT_COLOR, "border-right-color", PF_D, PK_COLOR, "currentcolor", "")                                    \
    X(BORDER_BOTTOM_COLOR, "border-bottom-color", PF_D, PK_COLOR, "currentcolor", "")                                  \
    X(BORDER_LEFT_COLOR, "border-left-color", PF_D, PK_COLOR, "currentcolor", "")                                      \
    X(BOX_SIZING, "box-sizing", PF_D, PK_KW, "content-box", "content-box border-box")                                  \
    X(OVERFLOW_X, "overflow-x", PF_D, PK_KW, "visible", "visible hidden clip scroll auto")                             \
    X(OVERFLOW_Y, "overflow-y", PF_D, PK_KW, "visible", "visible hidden clip scroll auto")                             \
    X(Z_INDEX, "z-index", PF_D, PK_INT, "auto", "auto")                                                                \
    X(CURSOR, "cursor", PF_DI, PK_CURSOR, "auto",                                                                       \
      "auto default none context-menu help pointer progress wait cell crosshair text vertical-text alias copy "      \
      "move no-drop not-allowed grab grabbing e-resize n-resize ne-resize nw-resize s-resize se-resize sw-resize "   \
      "w-resize ew-resize ns-resize nesw-resize nwse-resize col-resize row-resize all-scroll zoom-in zoom-out")      \
    X(DIRECTION, "direction", PF_DI, PK_KW, "ltr", "ltr rtl")                                                          \
    X(UNICODE_BIDI, "unicode-bidi", PF_D, PK_KW, "normal",                                                             \
      "normal embed isolate bidi-override isolate-override plaintext")                                               \
    X(COLOR, "color", PF_DI, PK_COLOR, "canvastext", "")                                                               \
    X(BACKGROUND_COLOR, "background-color", PF_D, PK_COLOR, "transparent", "")                                         \
    X(BACKGROUND_IMAGE, "background-image", 0, PK_BG, "none", "")                                                       \
    X(BACKGROUND_POSITION_X, "background-position-x", PF_D, PK_BG, "0%", "")                                            \
    X(BACKGROUND_POSITION_Y, "background-position-y", PF_D, PK_BG, "0%", "")                                            \
    X(BACKGROUND_SIZE, "background-size", PF_D, PK_BG, "auto", "")                                                      \
    X(BACKGROUND_REPEAT, "background-repeat", PF_D, PK_BG, "repeat", "")                                                \
    X(BACKGROUND_ATTACHMENT, "background-attachment", PF_D, PK_BG, "scroll", "")                                        \
    X(BACKGROUND_ORIGIN, "background-origin", PF_D, PK_BG, "padding-box", "")                                           \
    X(BACKGROUND_CLIP, "background-clip", PF_D, PK_BG, "border-box", "")                                                \
    X(FONT_FAMILY, "font-family", PF_DI, PK_FFAMILY, "\"Times New Roman\"", "")                                        \
    X(FONT_SIZE, "font-size", PF_DI | PF_QUIRKY, PK_FSIZE, "medium", "")                                               \
    X(FONT_STYLE, "font-style", PF_DI, PK_KW, "normal", "normal italic oblique")                                       \
    X(FONT_WEIGHT, "font-weight", PF_DI, PK_FWEIGHT, "normal", "")                                                     \
    X(LINE_HEIGHT, "line-height", PF_DI, PK_LHEIGHT, "normal", "")                                         \
    X(TEXT_ALIGN, "text-align", PF_DI, PK_KW, "start",                                                                 \
      "start end left right center justify match-parent -webkit-left -webkit-right -webkit-center -internal-center")               \
    X(TEXT_DECORATION_LINE, "text-decoration-line", PF_D, PK_TDLINE, "none", "")                                       \
    X(TEXT_DECORATION_STYLE, "text-decoration-style", PF_D, PK_KW, "solid", "solid double dotted dashed wavy")         \
    X(TEXT_DECORATION_COLOR, "text-decoration-color", PF_D, PK_COLOR, "currentcolor", "")                              \
    X(TEXT_TRANSFORM, "text-transform", PF_DI, PK_KW, "none", "none capitalize uppercase lowercase full-width")         \
    X(TEXT_INDENT, "text-indent", PF_DI | PF_NEG | PF_PCT | PF_QUIRKY, PK_LEN, "0", "")                                \
    X(TEXT_OVERFLOW, "text-overflow", PF_D, PK_KW, "clip", "clip ellipsis")                                            \
    X(WHITE_SPACE, "white-space", PF_DI, PK_KW, "normal", "normal pre nowrap pre-wrap pre-line break-spaces")           \
    X(WORD_BREAK, "word-break", PF_DI, PK_KW, "normal", "normal break-all keep-all break-word")                         \
    X(OVERFLOW_WRAP, "overflow-wrap", PF_DI, PK_KW, "normal", "normal break-word anywhere")                            \
    X(VERTICAL_ALIGN, "vertical-align", PF_D | PF_NEG | PF_PCT | PF_QUIRKY, PK_LEN, "baseline",                        \
      "baseline sub super text-top text-bottom middle top bottom")                                                   \
    X(LETTER_SPACING, "letter-spacing", PF_DI | PF_NEG | PF_QUIRKY, PK_LEN, "normal", "normal")                        \
    X(WORD_SPACING, "word-spacing", PF_DI | PF_NEG | PF_QUIRKY, PK_LEN, "normal", "normal")                            \
    X(OPACITY, "opacity", PF_D, PK_OPACITY, "1", "")                                                                   \
    X(TRANSFORM, "transform", PF_D, PK_TRANSFORM, "none", "")                                                          \
    X(TRANSFORM_ORIGIN, "transform-origin", PF_D, PK_TORIGIN, "50% 50%", "")                                           \
    X(FILTER, "filter", PF_D, PK_FILTER, "none", "")                                                                   \
    X(CONTENT, "content", PF_D, PK_CONTENT, "normal", "")                                                              \
    X(LIST_STYLE_TYPE, "list-style-type", PF_DI, PK_LSTYPE, "disc", "")                                                \
    X(LIST_STYLE_POSITION, "list-style-position", PF_DI, PK_KW, "outside", "outside inside")                           \
    X(BORDER_COLLAPSE, "border-collapse", PF_DI, PK_KW, "separate", "separate collapse")                               \
    X(BORDER_SPACING, "border-spacing", PF_DI | PF_QUIRKY, PK_BSPACING, "0", "")                                       \
    X(CAPTION_SIDE, "caption-side", PF_DI, PK_KW, "top", "top bottom")                                                 \
    X(TABLE_LAYOUT, "table-layout", PF_D, PK_KW, "auto", "auto fixed")                                                 \
    X(EMPTY_CELLS, "empty-cells", PF_DI, PK_KW, "show", "show hide")                                                   \
    X(OUTLINE_WIDTH, "outline-width", PF_D, PK_BWIDTH, "medium", "")                                                   \
    X(OUTLINE_STYLE, "outline-style", PF_D, PK_KW, "none", "auto " BORDER_STYLES)                                      \
    X(OUTLINE_COLOR, "outline-color", PF_D, PK_COLOR, "currentcolor", "")                                              \
    X(FLEX_DIRECTION, "flex-direction", PF_D, PK_KW, "row", "row row-reverse column column-reverse")                   \
    X(FLEX_WRAP, "flex-wrap", PF_D, PK_KW, "nowrap", "nowrap wrap wrap-reverse")                                       \
    X(JUSTIFY_CONTENT, "justify-content", PF_D, PK_ALIGN, "normal",                                                       \
      "normal flex-start flex-end center space-between space-around space-evenly start end left right stretch")    \
    X(ALIGN_ITEMS, "align-items", PF_D, PK_ALIGN, "normal",                                                               \
      "normal stretch flex-start flex-end center baseline start end self-start self-end")                           \
    X(ALIGN_SELF, "align-self", PF_D, PK_ALIGN, "auto",                                                                   \
      "auto normal stretch flex-start flex-end center baseline start end self-start self-end")                      \
    X(ALIGN_CONTENT, "align-content", PF_D, PK_ALIGN, "normal",                                                           \
      "normal flex-start flex-end center space-between space-around space-evenly stretch start end baseline")       \
    X(FLEX_GROW, "flex-grow", PF_D, PK_NUM, "0", "")                                                                   \
    X(FLEX_SHRINK, "flex-shrink", PF_D, PK_NUM, "1", "")                                                               \
    X(FLEX_BASIS, "flex-basis", PF_D | PF_PCT, PK_LEN, "auto", "auto content")                                         \
    X(ORDER, "order", PF_D, PK_INT, "0", "")                                                                           \
    X(ROW_GAP, "row-gap", PF_D | PF_PCT, PK_LEN, "normal", "normal")                                                   \
    X(COLUMN_GAP, "column-gap", PF_D | PF_PCT, PK_LEN, "normal", "normal")                                             \
    X(GRID_TEMPLATE_ROWS, "grid-template-rows", PF_D, PK_GTRACKS, "none", "")                                          \
    X(GRID_TEMPLATE_COLUMNS, "grid-template-columns", PF_D, PK_GTRACKS, "none", "")                                    \
    X(GRID_TEMPLATE_AREAS, "grid-template-areas", PF_D, PK_GAREAS, "none", "")                                         \
    X(GRID_AUTO_ROWS, "grid-auto-rows", PF_D, PK_GAUTO, "auto", "")                                                    \
    X(GRID_AUTO_COLUMNS, "grid-auto-columns", PF_D, PK_GAUTO, "auto", "")                                              \
    X(GRID_AUTO_FLOW, "grid-auto-flow", PF_D, PK_GFLOW, "row", "")                                                     \
    X(GRID_LANES_DIRECTION, "grid-lanes-direction", PF_D, PK_LDIR, "normal", "normal row column")                      \
    X(GRID_LANES_PACK, "grid-lanes-pack", PF_D, PK_KW, "normal", "normal dense")                                      \
    X(FIT_TOLERANCE, "fit-tolerance", PF_D | PF_PCT, PK_LEN, "normal", "normal infinite")                             \
    X(GRID_ROW_START, "grid-row-start", PF_D, PK_GLINE, "auto", "")                                                    \
    X(GRID_COLUMN_START, "grid-column-start", PF_D, PK_GLINE, "auto", "")                                              \
    X(GRID_ROW_END, "grid-row-end", PF_D, PK_GLINE, "auto", "")                                                        \
    X(GRID_COLUMN_END, "grid-column-end", PF_D, PK_GLINE, "auto", "")                                                  \
    X(JUSTIFY_ITEMS, "justify-items", PF_D, PK_ALIGN, "normal",                                                           \
      "normal stretch start end center self-start self-end flex-start flex-end left right baseline legacy")         \
    X(JUSTIFY_SELF, "justify-self", PF_D, PK_ALIGN, "auto",                                                               \
      "auto normal stretch start end center self-start self-end flex-start flex-end left right baseline")          \
    X(WIDTH, "width", PF_PCT | PF_QUIRKY, PK_LEN, "auto", SIZES)                                                    \
    X(HEIGHT, "height", PF_PCT | PF_QUIRKY, PK_LEN, "auto", SIZES)                                                  \
    X(MIN_WIDTH, "min-width", PF_D | PF_PCT | PF_QUIRKY, PK_LEN, "auto", SIZES)                                        \
    X(MIN_HEIGHT, "min-height", PF_D | PF_PCT | PF_QUIRKY, PK_LEN, "auto", SIZES)                                      \
    X(MAX_WIDTH, "max-width", PF_D | PF_PCT | PF_QUIRKY, PK_LEN, "none", "none min-content max-content fit-content")    \
    X(MAX_HEIGHT, "max-height", PF_D | PF_PCT | PF_QUIRKY, PK_LEN, "none", "none min-content max-content fit-content")  \
    X(TOP, "top", PF_NEG | PF_PCT | PF_QUIRKY, PK_LEN, "auto", "auto")                                              \
    X(RIGHT, "right", PF_NEG | PF_PCT | PF_QUIRKY, PK_LEN, "auto", "auto")                                          \
    X(BOTTOM, "bottom", PF_NEG | PF_PCT | PF_QUIRKY, PK_LEN, "auto", "auto")                                        \
    X(LEFT, "left", PF_NEG | PF_PCT | PF_QUIRKY, PK_LEN, "auto", "auto")

#define BORDER_STYLES "none hidden dotted dashed solid double groove ridge inset outset"
#define SIZES "auto min-content max-content fit-content"

enum {
#define CSS_PROP_ENUM(id, name, flags, kind, initial, kws) P_##id,
    CSS_PROPERTIES(CSS_PROP_ENUM)
#undef CSS_PROP_ENUM
    P_COUNT,
    P_CUSTOM = P_COUNT,  // a custom property (--name)
};

extern const char g_css_prop_names[P_COUNT][24];
extern const uint8_t g_css_prop_flags[P_COUNT];
extern const uint8_t g_css_prop_kind[P_COUNT];

// A declaration, after parsing: one longhand (or custom property).
#define DF_IMPORTANT 1
#define DF_WIDE 2      // v.kw is a CSS-wide keyword (inherit initial unset revert revert-layer)
#define DF_PENDING 4   // contains var(): v.u.p/v.n are the raw tokens of shorthand `sh`
#define DF_FLIP 8      // a logical property mapped for ltr: swap left and right when rtl

typedef struct {
    uint16_t prop;  // P_*, or P_CUSTOM
    uint8_t flags;
    uint8_t sh;     // DF_PENDING: the shorthand (SH_*) the tokens are for, SH_NONE for a longhand
    css_value v;
    const char* name;  // P_CUSTOM: the name, with its leading "--"
    uint32_t name_len;
} css_decl;

enum { SH_NONE = 0 };

// Parses a declaration's value [i, end) (whitespace trimmed, !important
// already cut off) for the property called name, appending longhand
// declarations to out. False (nothing appended) if the property is unknown
// or the value invalid. quirks: unitless lengths where quirks mode allows.
bool css_parse_declaration(arena* mem, const char* name, uint32_t name_len, const css_tokens* ts, uint32_t i,
                           uint32_t end, bool quirks, uint8_t flags, hbuf* out);
// Re-parses a pending-substitution declaration's substituted tokens: the
// value for longhand prop. False: invalid at computed-value time.
bool css_parse_substituted(arena* mem, uint16_t prop, uint8_t sh, const css_tokens* ts, bool quirks, css_value* out);

// The same for a shorthand's longhand prop (name: the shorthand).
bool css_parse_substituted_sh(arena* mem, const char* name, uint32_t name_len, uint16_t prop, const css_tokens* ts,
                              bool quirks, css_value* out);
// Checks the property tables; the names of bad entries go into bad.
int css_props_selfcheck(char* bad, uint32_t cap);

int css_prop_lookup(const char* name, uint32_t len);  // P_*, or -1

// The initial value of every property (parsed once).
const css_value* css_initial_value(uint16_t prop);

// ---- computed values ----

typedef struct css_custom css_custom;  // cascade.h

typedef struct css_style css_style;
struct css_style {
    css_value v[P_COUNT];
    // font-size came from keyword font_kw (1 = xx-small .. 8 = xxx-large; 0:
    // not), times font_mul (em/%/larger/smaller on top): it is recomputed
    // from the keyword table of the element's own family, as Chromium does
    // (monospace's medium is 13px).
    uint8_t font_kw;
    uint8_t monospace;    // font-family is exactly the generic monospace
    uint8_t item;         // a flex or grid item (min-width/height: auto stays auto)
    uint8_t orig_inline;  // display was inline-level before blockification (an out-of-flow box's static position)
    float font_mul;
    const css_custom* custom;
    uint32_t hash;
    css_style* next;      // the hash-cons chain
};

typedef struct {
    const css_style* parent;  // NULL for the root
    float root_font_size;
    float root_line_height;
    float vw, vh;
    bool quirks;
} css_compute_ctx;

// Turns the specified value of every property (spec[p], with
// inherit/initial/unset already resolved to parent/initial copies by the
// cascade; inherited[p] true when the value came by inheritance) into the
// computed value in out.
bool css_compute_style(arena* mem, const css_value* spec, const bool* inherited, const css_compute_ctx* ctx,
                       css_style* out);
// Display blockification (floats, absolute positioning, the root, flex and
// grid items); call after css_compute_style.
void css_blockify(css_style* s, bool root, const css_style* parent);

// getComputedStyle's string for property p.
void css_serialize(const css_style* s, uint16_t p, hbuf* out);

#pragma GCC visibility pop
