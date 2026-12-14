// transform, transform-origin and filter (CSS Transforms 1/2, Filter
// Effects 1): parsing, computed values, the getComputedStyle form, and the
// matrix and filter list layout and paint use.
#pragma once

#include "values.h"

#pragma GCC visibility push(hidden)

enum {
    CSS_TF_MATRIX = 1,
    CSS_TF_MATRIX3D,
    CSS_TF_TRANSLATE,
    CSS_TF_TRANSLATEX,
    CSS_TF_TRANSLATEY,
    CSS_TF_TRANSLATEZ,
    CSS_TF_TRANSLATE3D,
    CSS_TF_SCALE,
    CSS_TF_SCALEX,
    CSS_TF_SCALEY,
    CSS_TF_SCALEZ,
    CSS_TF_SCALE3D,
    CSS_TF_ROTATE,
    CSS_TF_ROTATEX,
    CSS_TF_ROTATEY,
    CSS_TF_ROTATEZ,
    CSS_TF_ROTATE3D,
    CSS_TF_SKEW,
    CSS_TF_SKEWX,
    CSS_TF_SKEWY,
    CSS_TF_PERSPECTIVE,
    CSS_TF_COUNT
};

// One transform function: lengths are CV_LEN / CV_CALC (px once computed),
// numbers CV_NUM, angles CV_NUM in degrees, perspective(none) CV_KW.
typedef struct {
    uint8_t fn;
    uint8_t n;
    css_value a[16];
} css_tfn;

enum {
    CSS_FF_BLUR = 1,
    CSS_FF_BRIGHTNESS,
    CSS_FF_CONTRAST,
    CSS_FF_DROP_SHADOW,
    CSS_FF_GRAYSCALE,
    CSS_FF_HUE_ROTATE,
    CSS_FF_INVERT,
    CSS_FF_OPACITY,
    CSS_FF_SATURATE,
    CSS_FF_SEPIA,
    CSS_FF_URL,
    CSS_FF_COUNT
};

// One filter function: blur a[0] a length; the amounts a[0] a number;
// hue-rotate a[0] degrees; drop-shadow a[0] the color (CV_NONE:
// currentcolor), a[1..3] x, y, blur; url a[0] the CV_URL.
typedef struct {
    uint8_t fn;
    css_value a[4];
} css_ffn;

// transform: none (CV_KW) or CV_TRANSFORM (u.p = css_tfn array, n items).
bool css_parse_transform(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out);
// transform-origin: CV_LIST of 3 (x, y: length-percentage, z: length).
bool css_parse_transform_origin(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out);
// filter: none (CV_KW) or CV_FILTER (u.p = css_ffn array, n items).
bool css_parse_filter(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out);

// Computed values: every length to px (percentages stay).
bool css_compute_transform(arena* mem, const css_value* in, const css_len_ctx* ctx, css_value* out);
bool css_compute_transform_origin(arena* mem, const css_value* in, const css_len_ctx* ctx, css_value* out);
bool css_compute_filter(arena* mem, const css_value* in, const css_len_ctx* ctx, css_value* out);

// getComputedStyle's form. A transform without percentages is its matrix
// (matrix() when it is 2D-affine, else matrix3d()); with them the
// functions (Chrome resolves those against the box).
void css_put_transform(hbuf* out, const css_value* v);
void css_put_transform_origin(hbuf* out, const css_value* v);
// color: the element's color (for currentcolor in drop-shadow).
void css_put_filter(hbuf* out, const css_value* v, uint32_t color_rgb, float color_alpha);

// The transform's matrix, m[row][col], percentages against a w x h px box
// (identity for none).
void css_transform_matrix(const css_value* v, double w, double h, double m[4][4]);
// The origin's x, y, z in px against a w x h px box.
void css_transform_origin_px(const css_value* v, double w, double h, double* x, double* y, double* z);
// m = m * f
void css_matrix_mul(double m[4][4], const double f[4][4]);
// sin / cos of degrees, exact at multiples of 90.
void css_sincos_deg(double deg, double* s, double* c);
// The 3x3 homography (row-major) a 4x4 matrix m (row-major, 16 doubles)
// maps the z = 0 plane with: (x, y, 1) -> (X, Y, W).
void css_matrix_plane(const double* m, double h[9]);
// o = m^-1 for a 3x3 matrix; false when it is singular.
bool css_invert3(const double* m, double* o);

#pragma GCC visibility pop
