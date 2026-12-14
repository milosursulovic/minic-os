#pragma once
// CSS values: keywords, lengths (with calc()), numbers, colors, and the
// css_value cell a specified or computed property value lives in.

#include "syntax.h"

#pragma GCC visibility push(hidden)

// Every keyword any supported property takes. X(enum suffix, text).
#define CSS_KEYWORDS(X)                                                                                         \
    X(ABSOLUTE, "absolute") X(ACTIVETEXT, "activetext") X(ALIAS, "alias") X(ALL_SCROLL, "all-scroll")           \
    X(ANYWHERE, "anywhere") X(AUTO, "auto") X(BASELINE, "baseline") X(BLINK, "blink") X(BLOCK, "block")         \
    X(BOLD, "bold") X(BOLDER, "bolder") X(BORDER_BOX, "border-box") X(BOTH, "both") X(BOTTOM, "bottom")         \
    X(BREAK_ALL, "break-all") X(BREAK_SPACES, "break-spaces") X(BREAK_WORD, "break-word")                      \
    X(BUTTONFACE, "buttonface") X(BUTTONTEXT, "buttontext") X(CANVAS, "canvas") X(CANVASTEXT, "canvastext")     \
    X(CAPITALIZE, "capitalize") X(CELL, "cell") X(CENTER, "center") X(CIRCLE, "circle") X(CLIP, "clip")         \
    X(CLOSE_QUOTE, "close-quote") X(COLLAPSE, "collapse") X(COLUMN, "column") X(COLUMN_REVERSE, "column-reverse") \
    X(CONTAIN, "contain") X(CONTENT, "content") X(CONTENT_BOX, "content-box") X(CONTENTS, "contents")           \
    X(CONTEXT_MENU, "context-menu") X(COPY, "copy") X(COVER, "cover") X(CROSSHAIR, "crosshair")                 \
    X(CURRENTCOLOR, "currentcolor") X(CURSIVE, "cursive") X(DASHED, "dashed") X(DECIMAL, "decimal")              \
    X(DECIMAL_LEADING_ZERO, "decimal-leading-zero") X(DEFAULT, "default") X(DISC, "disc")                     \
    X(DISCLOSURE_CLOSED, "disclosure-closed") X(DISCLOSURE_OPEN, "disclosure-open") X(DOTTED, "dotted")        \
    X(DOUBLE, "double") X(E_RESIZE, "e-resize") X(ELLIPSIS, "ellipsis") X(EMBED, "embed") X(END, "end")         \
    X(EW_RESIZE, "ew-resize") X(FANTASY, "fantasy") X(FIELD, "field") X(FIELDTEXT, "fieldtext") X(FILL, "fill") \
    X(FIT_CONTENT, "fit-content") X(FIXED, "fixed") X(FLEX, "flex") X(FLEX_END, "flex-end")                    \
    X(FLEX_START, "flex-start") X(FLOW, "flow") X(FLOW_ROOT, "flow-root") X(FULL_WIDTH, "full-width")          \
    X(GRAB, "grab") X(GRABBING, "grabbing") X(GRAYTEXT, "graytext") X(GRID, "grid") X(GROOVE, "groove")         \
    X(HELP, "help") X(HIDDEN, "hidden") X(HIDE, "hide") X(HIGHLIGHT, "highlight")                               \
    X(HIGHLIGHTTEXT, "highlighttext") X(INHERIT, "inherit") X(INITIAL, "initial") X(INLINE, "inline")          \
    X(INLINE_BLOCK, "inline-block") X(INLINE_FLEX, "inline-flex") X(INLINE_GRID, "inline-grid")                 \
    X(INLINE_TABLE, "inline-table") X(INSET, "inset") X(INSIDE, "inside") X(ISOLATE, "isolate")                \
    X(ISOLATE_OVERRIDE, "isolate-override") X(ITALIC, "italic") X(JUSTIFY, "justify") X(KEEP_ALL, "keep-all")   \
    X(LARGE, "large") X(LARGER, "larger") X(LEFT, "left") X(LIGHTER, "lighter") X(LINE_THROUGH, "line-through") \
    X(LINKTEXT, "linktext") X(LIST_ITEM, "list-item") X(LOWER_ALPHA, "lower-alpha") X(LOWER_GREEK, "lower-greek") \
    X(LOWER_LATIN, "lower-latin") X(LOWER_ROMAN, "lower-roman") X(LOWERCASE, "lowercase") X(LTR, "ltr")         \
    X(MARK, "mark") X(MARKTEXT, "marktext") X(MATCH_PARENT, "match-parent") X(MAX_CONTENT, "max-content")      \
    X(MEDIUM, "medium") X(MIDDLE, "middle") X(MIN_CONTENT, "min-content") X(MONOSPACE, "monospace")            \
    X(MOVE, "move") X(N_RESIZE, "n-resize") X(NE_RESIZE, "ne-resize") X(NESW_RESIZE, "nesw-resize")            \
    X(NO_DROP, "no-drop") X(NO_OPEN_QUOTE, "no-open-quote") X(NO_CLOSE_QUOTE, "no-close-quote")               \
    X(NO_REPEAT, "no-repeat") X(NONE, "none") X(NORMAL, "normal") X(NOT_ALLOWED, "not-allowed")                \
    X(NOWRAP, "nowrap") X(NS_RESIZE, "ns-resize") X(NW_RESIZE, "nw-resize") X(NWSE_RESIZE, "nwse-resize")      \
    X(OBLIQUE, "oblique") X(OPEN_QUOTE, "open-quote") X(OUTSET, "outset") X(OUTSIDE, "outside")                 \
    X(OVERLINE, "overline") X(PADDING_BOX, "padding-box") X(PLAINTEXT, "plaintext") X(POINTER, "pointer")       \
    X(PRE, "pre") X(PRE_LINE, "pre-line") X(PRE_WRAP, "pre-wrap") X(PROGRESS, "progress")                       \
    X(RELATIVE, "relative") X(REPEAT, "repeat") X(REPEAT_X, "repeat-x") X(REPEAT_Y, "repeat-y")                 \
    X(RIDGE, "ridge") X(RIGHT, "right") X(ROUND, "round") X(ROW, "row") X(ROW_RESIZE, "row-resize")             \
    X(COL_RESIZE, "col-resize") X(ROW_REVERSE, "row-reverse") X(RTL, "rtl") X(RUBY, "ruby")                     \
    X(RUBY_TEXT, "ruby-text") X(S_RESIZE, "s-resize") X(SANS_SERIF, "sans-serif") X(SCALE_DOWN, "scale-down")   \
    X(SCROLL, "scroll") X(SE_RESIZE, "se-resize") X(SELF_END, "self-end") X(SELF_START, "self-start")           \
    X(SEPARATE, "separate") X(SERIF, "serif") X(SHOW, "show") X(SMALL, "small") X(SMALL_CAPS, "small-caps")     \
    X(SMALLER, "smaller") X(SOLID, "solid") X(SPACE, "space") X(SPACE_AROUND, "space-around")                   \
    X(SPACE_BETWEEN, "space-between") X(SPACE_EVENLY, "space-evenly") X(SQUARE, "square") X(START, "start")    \
    X(STATIC, "static") X(STICKY, "sticky") X(STRETCH, "stretch") X(SUB, "sub") X(SUPER, "super")               \
    X(SW_RESIZE, "sw-resize") X(SYSTEM_UI, "system-ui") X(TABLE, "table") X(TABLE_CAPTION, "table-caption")    \
    X(TABLE_CELL, "table-cell") X(TABLE_COLUMN, "table-column") X(TABLE_COLUMN_GROUP, "table-column-group")    \
    X(TABLE_FOOTER_GROUP, "table-footer-group") X(TABLE_HEADER_GROUP, "table-header-group")                    \
    X(TABLE_ROW, "table-row") X(TABLE_ROW_GROUP, "table-row-group") X(TEXT, "text") X(TEXT_BOTTOM, "text-bottom") \
    X(TEXT_TOP, "text-top") X(THICK, "thick") X(THIN, "thin") X(TOP, "top") X(TRANSPARENT, "transparent")      \
    X(UI_MONOSPACE, "ui-monospace") X(UI_SANS_SERIF, "ui-sans-serif") X(UI_SERIF, "ui-serif")                   \
    X(UNDERLINE, "underline") X(UNSET, "unset") X(UPPER_ALPHA, "upper-alpha") X(UPPER_LATIN, "upper-latin")     \
    X(UPPER_ROMAN, "upper-roman") X(UPPERCASE, "uppercase") X(VERTICAL_TEXT, "vertical-text")                  \
    X(VISIBLE, "visible") X(VISITEDTEXT, "visitedtext") X(W_RESIZE, "w-resize") X(WAIT, "wait") X(WAVY, "wavy") \
    X(WEBKIT_CENTER, "-webkit-center") X(WEBKIT_LEFT, "-webkit-left") X(WEBKIT_RIGHT, "-webkit-right")          \
    X(WRAP, "wrap") X(WRAP_REVERSE, "wrap-reverse") X(X_LARGE, "x-large") X(X_SMALL, "x-small")                 \
    X(XX_LARGE, "xx-large") X(XX_SMALL, "xx-small") X(XXX_LARGE, "xxx-large") X(ZOOM_IN, "zoom-in")             \
    X(ZOOM_OUT, "zoom-out") X(REVERT, "revert") X(REVERT_LAYER, "revert-layer") X(STRICT, "strict")            \
    X(LEGACY, "legacy") X(SAFE, "safe") X(UNSAFE, "unsafe") X(FIRST, "first") X(LAST, "last")                   \
    X(BIDI_OVERRIDE, "bidi-override") X(LIST, "list")          \
    X(ACCENTCOLOR, "accentcolor") X(ACCENTCOLORTEXT, "accentcolortext") X(SELECTEDITEM, "selecteditem")         \
    X(SELECTEDITEMTEXT, "selecteditemtext") X(MATH, "math") X(EMOJI, "emoji") X(FANGSONG, "fangsong")           \
    X(UI_ROUNDED, "ui-rounded") X(BORDER_AREA, "border-area") X(INTERNAL_CENTER, "-internal-center")       \
    X(LOCAL, "local") X(AUTO_FILL, "auto-fill") X(AUTO_FIT, "auto-fit") X(DENSE, "dense")           \
    X(GRID_LANES, "grid-lanes") X(INLINE_GRID_LANES, "inline-grid-lanes") X(FILL_REVERSE, "fill-reverse")       \
    X(TRACK_REVERSE, "track-reverse") X(INFINITE, "infinite")

enum {
    K_INVALID = 0,
#define CSS_KW_ENUM(id, text) K_##id,
    CSS_KEYWORDS(CSS_KW_ENUM)
#undef CSS_KW_ENUM
    K_COUNT
};

extern const char g_css_keywords[K_COUNT][24];

typedef enum {
    CV_NONE = 0,  // no value (not set / not parsed)
    CV_KW,        // kw
    CV_LEN,       // a length-percentage: num in `unit` (specified), plus pct %; computed: px + pct
    CV_NUM,       // a number
    CV_INT,       // an integer (in num)
    CV_PCT,       // a percentage that is not a length (opacity, font-stretch...) in num
    CV_COLOR,     // u.rgb = 0xRRGGBB, num = alpha 0..1; kw = K_CURRENTCOLOR for currentcolor
    CV_STR,       // u.p = UTF-8 string, n bytes (a family name, a content string)
    CV_URL,       // u.p = URL string, n bytes (unresolved)
    CV_LIST,      // u.p = css_value array, n items
    CV_CALC,      // u.p = calc tree (css_calc), the value of a math function
    CV_TOKENS,    // u.p = css_token array, n tokens (kept for later: transform, gradients)
    CV_ATTR,      // attr(name): u.p = name, n bytes (content)
    CV_COUNTER,   // counter()/counters(): u.p = css_value[3] (name, separator or none, style)
    CV_GRADIENT,  // u.p = css_gradient (a background-image layer)
    CV_TRANSFORM, // u.p = css_tfn array, n functions (transform.h)
    CV_FILTER,    // u.p = css_ffn array, n functions (transform.h)
    CV_GRID_TRACKS, // u.p = css_gitem array, n items (grid.h)
    CV_GRID_AREAS,  // u.p = css_gareas (grid.h)
    CV_GRID_LINE,   // a grid line placement (grid.h)
} css_value_type;

typedef enum {
    U_PX,
    U_EM,
    U_REM,
    U_EX,
    U_CH,
    U_VW,
    U_VH,
    U_VMIN,
    U_VMAX,
    U_PT,
    U_PC,
    U_IN,
    U_CM,
    U_MM,
    U_Q,
    U_LH,
    U_RLH,
    U_COUNT
} css_unit;

typedef struct {
    uint8_t type;
    uint8_t unit;   // CV_LEN: css_unit of num (specified); U_PX once computed
    uint16_t kw;
    uint32_t n;
    float num;
    float pct;
    union {
        uint32_t rgb;
        const void* p;
    } u;
} css_value;

// A gradient (CSS Images 4). Stops in order; a hint has no color.
typedef struct {
    css_value color;  // CV_COLOR (possibly currentcolor); CV_NONE: a color hint
    css_value pos;    // a length-percentage (conic: CV_LEN, the turn as pct), or CV_NONE
} css_gstop;

enum { CG_LINEAR, CG_RADIAL, CG_CONIC };
enum { CG_FARTHEST_CORNER, CG_FARTHEST_SIDE, CG_CLOSEST_CORNER, CG_CLOSEST_SIDE, CG_EXPLICIT };

typedef struct {
    uint8_t kind;       // CG_*
    uint8_t repeating;
    uint8_t to;         // linear: 0 the angle; else 1 left, 2 right, 4 top, 8 bottom
    uint8_t circle;     // radial: a circle (else an ellipse)
    uint8_t size;       // radial: CG_FARTHEST_CORNER...; CG_EXPLICIT: rx (circle: both) and ry
    float angle;        // linear: degrees, 0 = to top; conic: the from angle
    css_value rx, ry;   // radial CG_EXPLICIT radii (lengths; ellipse: length-percentages)
    css_value px, py;   // radial/conic center: CV_LEN as background-position (kw 1: a percentage)
    uint32_t nstops;
    css_gstop* stops;
} css_gradient;

// calc(): a tree over the sum/product/min/max/clamp of numbers, lengths
// and percentages.
typedef enum { CALC_LEAF, CALC_SUM, CALC_PRODUCT, CALC_INVERT, CALC_NEGATE, CALC_MIN, CALC_MAX, CALC_CLAMP } calc_op;

typedef struct css_calc css_calc;
struct css_calc {
    uint8_t op;
    uint8_t kind;       // CALC_LEAF: 0 number, 1 length (unit), 2 percentage
    uint8_t unit;
    uint32_t n;         // children
    double num;
    css_calc** kids;
};

// What a length / number is resolved against at computed-value time.
typedef struct {
    float font_size;       // the element's (for em; for font-size itself: the parent's)
    float root_font_size;  // rem
    float line_height;     // lh, px
    float root_line_height;
    float vw, vh;          // viewport, px
} css_len_ctx;

// Parsing. Each takes the token range [i, end) holding exactly the value
// (whitespace trimmed) and fails on anything else. "negative" allows
// values below zero.
typedef enum {
    CSS_LP_LENGTH = 1,        // lengths
    CSS_LP_PERCENT = 2,       // percentages
    CSS_LP_NEGATIVE = 4,
    CSS_LP_UNITLESS_ZERO = 8, // a bare 0 is a length (always, except in calc)
    CSS_LP_QUIRKY = 16,       // unitless numbers are px (quirks mode)
} css_lp_flags;

bool css_parse_length(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, unsigned flags, css_value* out);
bool css_parse_number(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, bool negative, css_value* out);
bool css_parse_integer(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out);
bool css_parse_color(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out);
// The keyword in [i, end) if it's one ident from list (K_* ids, ends with 0).
uint16_t css_parse_keyword(const css_tokens* ts, uint32_t i, uint32_t end, const uint16_t* list);
uint16_t css_keyword_of(const css_token* t, const uint16_t* list);
#define KW_LIST(...) ((const uint16_t[]){__VA_ARGS__, 0})

// Length-percentage resolution: absolute units and font/viewport-relative
// ones to px; percentages stay (pct). A math function whose result is not
// linear in the percentage stays a CV_CALC tree with px leaves.
bool css_compute_length(arena* mem, const css_value* in, const css_len_ctx* ctx, css_value* out);
// Evaluates a math function to a number / px (percentages against basis).
double css_calc_eval(const css_calc* c, const css_len_ctx* ctx, double basis, int* kind);
float css_unit_to_px(float v, uint8_t unit, const css_len_ctx* ctx);

// Math without libm (radians), for gradients.
double css_sqrt(double x);
double css_pow(double b, double e);  // b > 0
double css_log(double x);
double css_sin(double x);
double css_cos(double x);
double css_atan2(double y, double x);

// The legacy color value parser (HTML: bgcolor, color attributes).
bool css_parse_legacy_color(const char* s, uint32_t len, uint32_t* rgb);
// A named or system color by name (lowercase).
bool css_named_color(const char* s, uint32_t len, uint32_t* rgb);

// Serialization in the shape getComputedStyle uses.
void css_fmt_number(hbuf* out, double v);
void css_fmt_color(hbuf* out, uint32_t rgb, float alpha);

#pragma GCC visibility pop
