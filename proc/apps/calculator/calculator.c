// Calculator (Faza II point 30, core app 2/10): a standard calculator
// on the application framework (proc/gui_toolkit/app.h).
//
// Arithmetic is decimal, not binary floating point: every value is a
// 17-digit decimal mantissa and a power-of-ten exponent (dec below), so
// 0.1 + 0.2 is exactly 0.3 and what the user typed is what gets
// computed. (Ring3 code here is built -mgeneral-regs-only with no libgcc
// either, so there is no float to fall back on.) Results show 16
// significant digits, rounded; switching to scientific notation past
// 16 integer digits or below 1e-6.
//
// Evaluation is immediate, like a desk calculator: 2 + 3 x 4 = gives 20.
// "=" again repeats the last operation (2 + 3 = = gives 8). % works the
// usual way: after + or - it is a percentage of the first operand
// (200 + 10 % = 220), otherwise it divides by 100.
//
// Keyboard: digits, + - * /, Enter or =, Backspace, Delete (CE), c (C),
// . or , (decimal point), % , n (+/-), r (1/x), q (x^2), @ (square
// root), Ctrl+C / Ctrl+V (copy the display / paste a number).
//
// _start must be at offset 0 - see ring3prog.c's own comment on this.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define WINDOW_W 320
#define WINDOW_H 450
#define DISPLAY_H 90
#define BUTTON_H 44
#define BUTTON_FONT 18
#define ENTRY_DIGITS 16

#define D_MIN 10000000000000000ULL   // 1e16: a nonzero mantissa is in [D_MIN, D_MAX)
#define D_MAX 100000000000000000ULL  // 1e17
#define EXP_LIMIT 9000               // |exponent| beyond this is an overflow

// value = (neg ? -1 : 1) * m * 10^e; m == 0 means zero.
typedef struct {
    bool neg;
    uint64_t m;
    int32_t e;
} dec;

static gt_app g_app;
static gt_widget* g_display;

static dec g_acc;           // left operand of the pending operation
static dec g_cur;           // the value on the display
static dec g_last_operand;  // for a repeated "="
static char g_pending;      // '+', '-', '*', '/' or 0
static char g_last_op;
static bool g_typing;       // g_entry is being edited
static char g_entry[ENTRY_DIGITS + 4];
static char g_expr[96];     // the small line above the result
static bool g_error;
static const char* g_error_msg;

// --- decimal arithmetic ---

static uint64_t pow10u(int n) {
    uint64_t p = 1;
    while (n-- > 0) {
        p *= 10;
    }
    return p;
}

static dec dec_zero(void) {
    dec z = {false, 0, 0};
    return z;
}

// Brings m (any size up to ~1.8e19) into [D_MIN, D_MAX), rounding half
// away from zero.
static dec dec_norm(bool neg, uint64_t m, int32_t e) {
    if (m == 0) {
        return dec_zero();
    }
    int d = 0;
    for (uint64_t t = m; t >= D_MAX; t /= 10) {
        d++;
    }
    if (d > 0) {
        uint64_t p = pow10u(d);
        uint64_t rem = m % p;
        m = m / p + (rem >= p - rem ? 1 : 0);
        e += d;
        if (m >= D_MAX) {
            m /= 10;
            e++;
        }
    }
    while (m < D_MIN) {
        m *= 10;
        e--;
    }
    dec r = {neg, m, e};
    return r;
}

static dec dec_from_int(int64_t v) {
    bool neg = v < 0;
    return dec_norm(neg, (uint64_t) (neg ? -v : v), 0);
}

static dec dec_negate(dec a) {
    if (a.m != 0) {
        a.neg = !a.neg;
    }
    return a;
}

static dec dec_add(dec a, dec b) {
    if (a.m == 0) {
        return b;
    }
    if (b.m == 0) {
        return a;
    }
    if (a.e < b.e) {
        dec t = a;
        a = b;
        b = t;
    }
    int32_t diff = a.e - b.e;
    if (diff > 18) {
        return a;  // b is below a's last digit
    }
    // One guard digit: both sides scaled to exponent a.e - 1.
    uint64_t big = a.m * 10;
    uint64_t small;
    if (diff == 0) {
        small = b.m * 10;
    } else {
        uint64_t p = pow10u(diff - 1);
        uint64_t rem = b.m % p;
        small = b.m / p + (rem >= p - rem && p > 1 ? 1 : 0);
    }
    if (a.neg == b.neg) {
        return dec_norm(a.neg, big + small, a.e - 1);
    }
    if (big >= small) {
        return dec_norm(a.neg, big - small, a.e - 1);
    }
    return dec_norm(b.neg, small - big, a.e - 1);
}

static dec dec_sub(dec a, dec b) {
    return dec_add(a, dec_negate(b));
}

// 17 x 17 digits in base-1e9 limbs (every partial product fits in 64
// bits), then the top 17 digits of the 33-34 digit product, rounded.
static dec dec_mul(dec a, dec b) {
    if (a.m == 0 || b.m == 0) {
        return dec_zero();
    }
    const uint64_t B9 = 1000000000ULL;
    uint64_t ah = a.m / B9;
    uint64_t al = a.m % B9;
    uint64_t bh = b.m / B9;
    uint64_t bl = b.m % B9;
    uint64_t p0 = al * bl;
    uint64_t p1 = ah * bl + al * bh;
    uint64_t p2 = ah * bh;
    uint64_t l0 = p0 % B9;
    uint64_t t = p1 + p0 / B9;
    uint64_t l1 = t % B9;
    t = p2 + t / B9;
    uint64_t l2 = t % B9;
    uint64_t l3 = t / B9;
    uint64_t q18 = l3 * B9 + l2;  // product / 1e18
    uint64_t r18 = l1 * B9 + l0;  // product % 1e18
    int k = q18 >= 1000000000000000ULL ? 17 : 16;  // 34 or 33 digits
    uint64_t pk = pow10u(k);
    uint64_t top = q18 * pow10u(18 - k) + r18 / pk;
    uint64_t rem = r18 % pk;
    if (rem >= pk - rem) {
        top++;
    }
    return dec_norm(a.neg != b.neg, top, a.e + b.e + k);
}

// Long division, one decimal digit at a time, to 17 digits plus a
// rounding digit.
static dec dec_div(dec a, dec b, bool* ok) {
    if (b.m == 0) {
        *ok = false;
        return dec_zero();
    }
    if (a.m == 0) {
        return dec_zero();
    }
    uint64_t q = a.m / b.m;
    uint64_t r = a.m % b.m;
    int32_t n = 0;
    while (q < D_MIN) {
        r *= 10;
        q = q * 10 + r / b.m;
        r %= b.m;
        n++;
    }
    r *= 10;
    if (r / b.m >= 5) {
        q++;
    }
    return dec_norm(a.neg != b.neg, q, a.e - b.e - n);
}

static bool dec_equal(dec a, dec b) {
    return a.m == b.m && (a.m == 0 || (a.neg == b.neg && a.e == b.e));
}

// Newton's iteration x = (x + a/x) / 2 from 10^(exponent/2).
static dec dec_sqrt(dec a, bool* ok) {
    if (a.m == 0) {
        return a;
    }
    if (a.neg) {
        *ok = false;
        return dec_zero();
    }
    int32_t magnitude = a.e + 16;  // a is about 10^magnitude
    dec x = dec_norm(false, 1, magnitude / 2);
    dec half = dec_norm(false, 5, -1);
    dec previous = dec_zero();
    for (int i = 0; i < 200; i++) {
        dec next = dec_mul(dec_add(x, dec_div(a, x, ok)), half);
        if (dec_equal(next, x) || dec_equal(next, previous)) {
            x = next;
            break;
        }
        previous = x;
        x = next;
    }
    return x;
}

static bool dec_in_range(dec a) {
    return a.m == 0 || (a.e < EXP_LIMIT && a.e > -EXP_LIMIT);
}

// "-12.5" (the entry buffer's form: '.', at most ENTRY_DIGITS digits).
static dec dec_parse(const char* s) {
    bool neg = false;
    if (*s == '-') {
        neg = true;
        s++;
    }
    uint64_t m = 0;
    int32_t e = 0;
    bool fraction = false;
    for (; *s != '\0'; s++) {
        if (*s == '.') {
            fraction = true;
        } else if (*s >= '0' && *s <= '9') {
            m = m * 10 + (uint64_t) (*s - '0');
            if (fraction) {
                e--;
            }
        }
    }
    return dec_norm(neg, m, e);
}

// --- text ---

static uint32_t str_len(const char* s) {
    uint32_t n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static void str_append(char* dst, uint32_t max, const char* src) {
    uint32_t n = str_len(dst);
    while (*src != '\0' && n + 1 < max) {
        dst[n++] = *src++;
    }
    dst[n] = '\0';
}

static void str_append_char(char* dst, uint32_t max, char c) {
    char s[2] = {c, '\0'};
    str_append(dst, max, s);
}

// Formats with '.' as the decimal separator, 16 significant digits.
static void dec_format(dec a, char* out, uint32_t max) {
    out[0] = '\0';
    if (a.m == 0) {
        str_append(out, max, "0");
        return;
    }
    uint64_t m = a.m / 10 + (a.m % 10 >= 5 ? 1 : 0);
    int32_t e = a.e + 1;
    if (m == D_MIN) {  // rounded up to 17 digits
        m /= 10;
        e++;
    }
    char d[16];
    for (int i = 15; i >= 0; i--) {
        d[i] = (char) ('0' + m % 10);
        m /= 10;
    }
    int last = 15;  // last significant digit
    while (last > 0 && d[last] == '0') {
        last--;
    }
    int32_t x = e + 15;  // power of ten of the first digit
    if (a.neg) {
        str_append(out, max, "-");
    }
    if (x >= 16 || x < -6) {
        str_append_char(out, max, d[0]);
        if (last > 0) {
            str_append(out, max, ".");
            for (int i = 1; i <= last; i++) {
                str_append_char(out, max, d[i]);
            }
        }
        str_append(out, max, x < 0 ? "e-" : "e+");
        int32_t v = x < 0 ? -x : x;
        char digits[8];
        int n = 0;
        do {
            digits[n++] = (char) ('0' + v % 10);
            v /= 10;
        } while (v != 0);
        while (n > 0) {
            str_append_char(out, max, digits[--n]);
        }
        return;
    }
    if (x >= 0) {
        for (int i = 0; i <= x; i++) {
            str_append_char(out, max, d[i]);
        }
        if (last > x) {
            str_append(out, max, ".");
            for (int i = x + 1; i <= last; i++) {
                str_append_char(out, max, d[i]);
            }
        }
        return;
    }
    str_append(out, max, "0.");
    for (int i = 0; i < -x - 1; i++) {
        str_append(out, max, "0");
    }
    for (int i = 0; i <= last; i++) {
        str_append_char(out, max, d[i]);
    }
}

static const char* op_symbol(char op) {
    if (op == '+') {
        return "+";
    }
    if (op == '-') {
        return "\xE2\x88\x92";  // U+2212 minus sign
    }
    if (op == '*') {
        return "\xC3\x97";  // U+00D7 multiplication sign
    }
    return "\xC3\xB7";  // U+00F7 division sign
}

// What the big line shows right now.
static void display_text(char* out, uint32_t max) {
    out[0] = '\0';
    if (g_error) {
        str_append(out, max, g_error_msg);
        return;
    }
    if (!g_typing) {
        dec_format(g_cur, out, max);
        return;
    }
    for (const char* p = g_entry; *p != '\0'; p++) {
        str_append_char(out, max, *p);
    }
}

// --- the display ---

static void display_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int id = w->window->id;
    gt_rect r = w->r;
    gt_fill(id, r, 0xFFFFFF);
    gt_fill(id, gt_make_rect(r.x, r.y + (int32_t) r.height - 1, r.width, 1), 0xC8CDD4);
    uint32_t width;
    uint32_t line;
    if (g_expr[0] != '\0' && gt_text_measure(14, g_expr, &width, &line)) {
        gt_window_draw_text_ttf(id, r.x + (int32_t) r.width - 10 - (int32_t) width, r.y + 8, 14, 0x707780, g_expr);
    }
    char text[64];
    display_text(text, sizeof(text));
    // The biggest size that fits the width.
    uint32_t size = g_error ? 20 : 36;
    while (size > 14 && gt_text_measure(size, text, &width, &line) && width + 20 > r.width) {
        size -= 2;
    }
    gt_text_measure(size, text, &width, &line);
    gt_window_draw_text_ttf(id, r.x + (int32_t) r.width - 10 - (int32_t) width,
                            r.y + (int32_t) r.height - 8 - (int32_t) line, size, 0x101010, text);
}

// --- the calculator ---

static void clear_all(void) {
    g_acc = dec_zero();
    g_cur = dec_zero();
    g_last_operand = dec_zero();
    g_pending = 0;
    g_last_op = 0;
    g_typing = false;
    g_entry[0] = '\0';
    g_expr[0] = '\0';
    g_error = false;
}

static void fail(const char* msg) {
    clear_all();
    g_error = true;
    g_error_msg = msg;
    gt_debug_print("calc: error ", 0);
}

static bool apply(dec a, char op, dec b, dec* out) {
    bool ok = true;
    if (op == '+') {
        *out = dec_add(a, b);
    } else if (op == '-') {
        *out = dec_sub(a, b);
    } else if (op == '*') {
        *out = dec_mul(a, b);
    } else {
        *out = dec_div(a, b, &ok);
        if (!ok) {
            fail("Cannot divide by zero");
            return false;
        }
    }
    if (!dec_in_range(*out)) {
        fail("Overflow");
        return false;
    }
    return true;
}

// "a op b =" into g_expr.
static void set_expr(dec a, char op, const dec* b, bool equals) {
    char num[48];
    g_expr[0] = '\0';
    dec_format(a, num, sizeof(num));
    str_append(g_expr, sizeof(g_expr), num);
    str_append(g_expr, sizeof(g_expr), " ");
    str_append(g_expr, sizeof(g_expr), op_symbol(op));
    if (b != NULL) {
        dec_format(*b, num, sizeof(num));
        str_append(g_expr, sizeof(g_expr), " ");
        str_append(g_expr, sizeof(g_expr), num);
    }
    if (equals) {
        str_append(g_expr, sizeof(g_expr), " =");
    }
}

static void log_result(void) {
    char msg[128];
    msg[0] = '\0';
    str_append(msg, sizeof(msg), "calc: ");
    str_append(msg, sizeof(msg), g_expr);
    str_append(msg, sizeof(msg), " ");
    char text[64];
    display_text(text, sizeof(text));
    str_append(msg, sizeof(msg), text);
    str_append(msg, sizeof(msg), " ");
    gt_debug_print(msg, 0);
}

static uint32_t entry_digits(void) {
    uint32_t n = 0;
    for (const char* p = g_entry; *p != '\0'; p++) {
        if (*p >= '0' && *p <= '9') {
            n++;
        }
    }
    return n;
}

static void start_entry(void) {
    if (!g_typing) {
        g_typing = true;
        g_entry[0] = '0';
        g_entry[1] = '\0';
        if (g_pending == 0) {
            g_expr[0] = '\0';  // a new calculation after "="
        }
    }
}

// Applies a one-operand function (square root, square, 1/x) to the display.
static void unary(char code) {
    bool ok = true;
    dec r;
    const char* name;
    if (code == 'S') {
        r = dec_sqrt(g_cur, &ok);
        name = "\xE2\x88\x9A(";  // U+221A square root
        if (!ok) {
            fail("Invalid input");
            return;
        }
    } else if (code == 'Q') {
        r = dec_mul(g_cur, g_cur);
        name = "sqr(";
    } else {
        r = dec_div(dec_from_int(1), g_cur, &ok);
        name = "1/(";
        if (!ok) {
            fail("Cannot divide by zero");
            return;
        }
    }
    if (!dec_in_range(r)) {
        fail("Overflow");
        return;
    }
    char num[48];
    dec_format(g_cur, num, sizeof(num));
    if (g_pending != 0) {
        set_expr(g_acc, g_pending, NULL, false);
        str_append(g_expr, sizeof(g_expr), " ");
    } else {
        g_expr[0] = '\0';
    }
    str_append(g_expr, sizeof(g_expr), name);
    str_append(g_expr, sizeof(g_expr), num);
    str_append(g_expr, sizeof(g_expr), ")");
    g_cur = r;
    g_typing = false;
}

static void calc_key(char code) {
    if (g_error) {
        bool digit = (code >= '0' && code <= '9') || code == '.';
        clear_all();
        if (!digit) {
            gt_widget_redraw(g_display);
            return;
        }
    }
    if (code >= '0' && code <= '9') {
        start_entry();
        if (g_entry[0] == '0' && g_entry[1] == '\0') {
            g_entry[0] = code;
        } else if (g_entry[0] == '-' && g_entry[1] == '0' && g_entry[2] == '\0') {
            g_entry[1] = code;
        } else if (entry_digits() < ENTRY_DIGITS) {
            str_append_char(g_entry, sizeof(g_entry), code);
        }
        g_cur = dec_parse(g_entry);
    } else if (code == '.') {
        start_entry();
        bool has_point = false;
        for (const char* p = g_entry; *p != '\0'; p++) {
            has_point = has_point || *p == '.';
        }
        if (!has_point) {
            str_append_char(g_entry, sizeof(g_entry), '.');
        }
    } else if (code == 'B') {
        if (g_typing) {
            uint32_t n = str_len(g_entry);
            g_entry[n - 1] = '\0';
            if (g_entry[0] == '\0' || (g_entry[0] == '-' && g_entry[1] == '\0')) {
                g_entry[0] = '0';
                g_entry[1] = '\0';
            }
            g_cur = dec_parse(g_entry);
        } else if (g_pending == 0) {
            g_expr[0] = '\0';
        }
    } else if (code == 'E') {
        g_cur = dec_zero();
        g_typing = false;
    } else if (code == 'C') {
        clear_all();
    } else if (code == 'N') {
        if (g_typing) {
            if (g_entry[0] == '-') {
                for (uint32_t i = 0; g_entry[i] != '\0'; i++) {
                    g_entry[i] = g_entry[i + 1];
                }
            } else if (!(g_entry[0] == '0' && g_entry[1] == '\0')) {
                for (uint32_t i = str_len(g_entry) + 1; i > 0; i--) {
                    g_entry[i] = g_entry[i - 1];
                }
                g_entry[0] = '-';
            }
            g_cur = dec_parse(g_entry);
        } else {
            g_cur = dec_negate(g_cur);
        }
    } else if (code == '+' || code == '-' || code == '*' || code == '/') {
        if (g_pending != 0 && g_typing) {
            dec r;
            if (!apply(g_acc, g_pending, g_cur, &r)) {
                gt_widget_redraw(g_display);
                return;
            }
            g_acc = r;
        } else if (g_pending == 0) {
            g_acc = g_cur;
        }
        g_pending = code;
        g_typing = false;
        g_cur = g_acc;
        set_expr(g_acc, code, NULL, false);
    } else if (code == '=') {
        dec r;
        if (g_pending != 0) {
            if (!apply(g_acc, g_pending, g_cur, &r)) {
                gt_widget_redraw(g_display);
                return;
            }
            set_expr(g_acc, g_pending, &g_cur, true);
            g_last_op = g_pending;
            g_last_operand = g_cur;
            g_pending = 0;
        } else if (g_last_op != 0) {
            if (!apply(g_cur, g_last_op, g_last_operand, &r)) {
                gt_widget_redraw(g_display);
                return;
            }
            set_expr(g_cur, g_last_op, &g_last_operand, true);
        } else {
            r = g_cur;
        }
        g_cur = r;
        g_acc = r;
        g_typing = false;
        log_result();
    } else if (code == '%') {
        dec hundredth = dec_norm(false, 1, -2);
        if (g_pending == '+' || g_pending == '-') {
            g_cur = dec_mul(dec_mul(g_acc, g_cur), hundredth);
        } else {
            g_cur = dec_mul(g_cur, hundredth);
        }
        g_typing = false;
    } else if (code == 'S' || code == 'Q' || code == 'I') {
        unary(code);
    } else {
        return;
    }
    gt_widget_redraw(g_display);
}

static void copy_display(void) {
    char text[64];
    display_text(text, sizeof(text));
    gt_clipboard_set_text(text);
}

// Accepts "-1234,5" / "1234.5" (surrounding spaces ignored); anything
// else is left alone.
static void paste_number(void) {
    char buf[64];
    uint32_t type = 0;
    int n = gt_clipboard_get(buf, sizeof(buf) - 1, &type);
    if (n <= 0 || type != GT_CLIP_TEXT) {
        return;
    }
    buf[n] = '\0';
    char entry[sizeof(g_entry)];
    uint32_t len = 0;
    uint32_t digits = 0;
    bool point = false;
    for (int i = 0; i < n; i++) {
        char c = buf[i];
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
            if (len > 0) {
                break;
            }
        } else if (c == '-' && len == 0) {
            entry[len++] = c;
        } else if ((c == '.' || c == ',') && !point) {
            point = true;
            entry[len++] = '.';
        } else if (c >= '0' && c <= '9' && digits < ENTRY_DIGITS) {
            entry[len++] = c;
            digits++;
        } else {
            return;  // not a number
        }
    }
    if (digits == 0) {
        return;
    }
    entry[len] = '\0';
    if (g_error) {
        clear_all();
    }
    g_typing = true;
    for (uint32_t i = 0; i <= len; i++) {
        g_entry[i] = entry[i];
    }
    g_cur = dec_parse(g_entry);
    gt_widget_redraw(g_display);
}

static void display_event(gt_widget* w, const gt_input_event_t* evt, void* ctx) {
    (void) w;
    (void) ctx;
    if (evt->type != GT_INPUT_EVENT_KEY_DOWN) {
        return;
    }
    if ((evt->modifiers & GT_INPUT_MODIFIER_EXTENDED) != 0) {
        if (evt->scancode == GT_KEY_DELETE) {
            calc_key('E');
        }
        return;
    }
    char c = evt->ascii;
    if ((evt->modifiers & GT_INPUT_MODIFIER_CTRL) != 0) {
        if (c == 'c' || c == 'C') {
            copy_display();
        } else if (c == 'v' || c == 'V') {
            paste_number();
        }
        return;
    }
    if ((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '*' || c == '/' || c == '%' || c == '=') {
        calc_key(c);
    } else if (c == '\n') {
        calc_key('=');
    } else if (c == 0x08) {
        calc_key('B');
    } else if (c == '.' || c == ',') {
        calc_key('.');
    } else if (c == 'c' || c == 'C') {
        calc_key('C');
    } else if (c == 'n' || c == 'N') {
        calc_key('N');
    } else if (c == 'r' || c == 'R') {
        calc_key('I');
    } else if (c == 'q' || c == 'Q') {
        calc_key('Q');
    } else if (c == '@') {
        calc_key('S');
    }
}

static void on_button(gt_widget* w, void* ctx) {
    (void) w;
    calc_key((char) (uintptr_t) ctx);
}

#define KIND_DIGIT 0
#define KIND_FUNCTION 1
#define KIND_EQUALS 2

static void add_button(gt_widget* row, const char* label, char code, int kind) {
    gt_widget* b = gt_button(row, label, on_button, (void*) (uintptr_t) (uint8_t) code);
    if (b == NULL) {
        return;
    }
    gt_widget_stretch(b);
    gt_widget_set_height(b, BUTTON_H);
    gt_widget_set_font_size(b, BUTTON_FONT);
    if (kind == KIND_DIGIT) {
        gt_widget_set_colors(b, 0xFFFFFF, 0x1A1A1A);
    } else if (kind == KIND_FUNCTION) {
        gt_widget_set_colors(b, 0xE4E7EC, 0x1A1A1A);
    } else {
        gt_widget_set_colors(b, 0x3875D7, 0xFFFFFF);
    }
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "calculator");
    gt_app_window* w = gt_app_window_create(&g_app, "Calculator", WINDOW_W, WINDOW_H);
    if (w != NULL) {
        gt_app_window_set_icon(w, GT_ICON_CALCULATOR);
    }
    if (w == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    clear_all();
    gt_widget* root = gt_app_window_root(w);
    g_display = gt_canvas(root, display_draw, display_event, NULL, NULL, NULL);
    gt_widget_set_height(g_display, DISPLAY_H);

    // One '|'-separated string rather than an array of string pointers:
    // a pointer table (static, or a local one gcc initializes from
    // .rodata) needs 64-bit absolute relocations the ELF32 container
    // can't hold. U+2190 (backspace), U+221A, x U+00B2, U+00F7, U+00D7,
    // U+2212, U+00B1.
    const char* labels =
        "%|CE|C|\xE2\x86\x90|"
        "\xE2\x88\x9A|x\xC2\xB2|1/x|\xC3\xB7|"
        "7|8|9|\xC3\x97|"
        "4|5|6|\xE2\x88\x92|"
        "1|2|3|+|"
        "\xC2\xB1|0|.|=";
    const char* codes = "%ECBSQI/789*456-123+N0.=";
    for (int r = 0; r < 6; r++) {
        gt_widget* row = gt_row(root);
        for (int c = 0; c < 4; c++) {
            int i = r * 4 + c;
            char code = codes[i];
            char label[12];
            int n = 0;
            while (*labels != '|' && *labels != '\0' && n < 11) {
                label[n++] = *labels++;
            }
            label[n] = '\0';
            if (*labels == '|') {
                labels++;
            }
            int kind = KIND_FUNCTION;
            if ((code >= '0' && code <= '9') || code == '.' || code == 'N') {
                kind = KIND_DIGIT;
            } else if (code == '=') {
                kind = KIND_EQUALS;
            }
            add_button(row, label, code, kind);
        }
    }
    gt_app_window_show(w);
    gt_debug_print("calc: ready ", 0);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
