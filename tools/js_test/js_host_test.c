// Host harness for the browser's JavaScript front end
// (proc/apps/browser/js/), built with ASan/UBSan by `make jstest-host`.
//
//   js_host_test parse [-m|-s] <file>   parse one file: "ok" or "error L:C message"
//                                       (-m module, -s strict script)
//   js_host_test batch                  stdin: lines "<mode> <path>" (mode s, S
//                                       strict - "use strict"; prepended - or m
//                                       module); one result line each
//   js_host_test stat [-m] <file>       parse time, arena bytes, peak live blocks
//   js_host_test regexp <pattern> <flags>  "ok" or the error
//   js_host_test dump [-m] <file>       the AST as S-expressions
//   js_host_test selfcheck              parse trees of chosen snippets
//   js_host_test scripts <html file>    the page's scripts as the browser port's
//                                       `js` sees them: the dump on stdout, counts
//                                       on stderr
//
//   js_host_test run [-s] <file>...     run the files as one script in a fresh
//                                       realm with $262: print() output, then
//                                       "ok" or "exc <ctor>|<message>"
//   js_host_test runbatch [steps]       stdin: lines "<s|S> <file>..." (S
//                                       strict); one result line each
//
// run_test262.py drives batch and runbatch over test262.

#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "proc/apps/browser/js/js.h"
#include "proc/apps/browser/js/js_int.h"
#include "proc/apps/browser/js/scripts.h"
#include "proc/apps/browser/js/js_lib.h"
#include "proc/apps/browser/html/tree.h"

static long g_live, g_peak;

// The collector scans the C stack for references: locals must live on it, not
// on AddressSanitizer's heap-allocated fake frames.
const char* __asan_default_options(void);
const char* __asan_default_options(void) {
    return "detect_stack_use_after_return=0";
}

void* html_pages_alloc(uint64_t bytes) {
    void* p = calloc(1, bytes ? bytes : 1);
    if (p && ++g_live > g_peak) g_peak = g_live;
    return p;
}

void html_pages_free(void* p, uint64_t bytes) {
    (void) bytes;
    if (p) {
        g_live--;
        free(p);
    }
}

static unsigned char* read_file(const char* path, long* len) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *len = ftell(f);
    struct stat st;
    if (*len < 0 || fstat(fileno(f), &st) < 0 || !S_ISREG(st.st_mode)) {  // a directory, say
        fclose(f);
        return NULL;
    }
    fseek(f, 0, SEEK_SET);
    unsigned char* b = malloc(*len ? *len : 1);
    if (fread(b, 1, *len, f) != (size_t) *len) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    return b;
}

static void report(js_program* prog, bool ok) {
    if (ok) printf("ok\n");
    else printf("error %u:%u %s\n", prog->err_line, prog->err_col, prog->err);
}

static int parse_file(const char* path, int flags, bool stat) {
    long len;
    unsigned char* src = read_file(path, &len);
    if (!src) {
        printf("cannot read %s\n", path);
        return 2;
    }
    js_program prog;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    bool ok = js_parse(src, (uint32_t) len, flags, &prog);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    report(&prog, ok);
    if (stat) {
        double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
        printf("ms %.1f arena %llu peak-blocks %ld\n", ms, (unsigned long long) prog.mem.total, g_peak);
    }
    js_program_free(&prog);
    free(src);
    return 0;
}

static int batch(void) {
    char line[4096];
    while (fgets(line, sizeof line, stdin)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (n < 3) continue;
        // S: a strict script, as test262 runs one: "use strict"; prepended
        int flags = line[0] == 'm' ? JS_PARSE_MODULE : 0;
        long len;
        unsigned char* src = read_file(line + 2, &len);
        if (src && line[0] == 'S') {
            static const char prefix[] = "\"use strict\";\n";
            unsigned char* b = malloc(len + sizeof prefix);
            memcpy(b, prefix, sizeof prefix - 1);
            memcpy(b + sizeof prefix - 1, src, len);
            free(src);
            src = b;
            len += sizeof prefix - 1;
        }
        if (!src) {
            printf("missing\n");
        } else {
            js_program prog;
            bool ok = js_parse(src, (uint32_t) len, flags, &prog);
            report(&prog, ok);
            js_program_free(&prog);
            free(src);
        }
        fflush(stdout);
    }
    return 0;
}

static uint32_t to_u16(const char* s, uint16_t* out) {
    // UTF-8 to UTF-16
    uint32_t n = 0;
    const unsigned char* p = (const unsigned char*) s;
    while (*p) {
        uint32_t c = *p++;
        if (c >= 0xF0) {
            c = ((c & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63);
            p += 3;
        } else if (c >= 0xE0) {
            c = ((c & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63);
            p += 2;
        } else if (c >= 0xC0) {
            c = ((c & 31) << 6) | (p[0] & 63);
            p += 1;
        }
        if (c >= 0x10000) {
            c -= 0x10000;
            out[n++] = 0xD800 + (c >> 10);
            out[n++] = 0xDC00 + (c & 0x3FF);
        } else {
            out[n++] = c;
        }
    }
    return n;
}

// ---- AST dump (js_dump.c), for selfcheck ----

static const char* dump_program(const char* src, int flags) {
    static char text[1 << 16];
    js_program prog;
    hbuf b = {0};
    if (!js_parse((const uint8_t*) src, (uint32_t) strlen(src), flags, &prog)) {
        snprintf(text, sizeof text, "error: %s", prog.err);
    } else {
        js_dump(&prog, (const uint8_t*) src, &b);
        snprintf(text, sizeof text, "%.*s", (int) b.len, b.p ? (const char*) b.p : "");
    }
    hbuf_free(&b);
    js_program_free(&prog);
    return text;
}

// ---- a page's scripts (scripts.c), as the browser port's `js` ----

static int page_scripts(const char* path) {
    long len;
    unsigned char* data = read_file(path, &len);
    if (!data) return 2;
    uint32_t* cps = malloc(((size_t) len + 1) * 4);
    dom_document doc;
    if (!dom_document_init(&doc)) return 2;
    html_parse_options opt = {0};
    uint32_t n = html_decode_utf8(data, (uint32_t) len, cps);
    if (!html_parse(&doc, cps, n, &opt, NULL)) return 2;
    hbuf out = {0};
    js_page_scripts st;
    if (!js_scripts_dump(doc.root, &out, &st)) return 2;
    fwrite(out.p ? out.p : (uint8_t*) "", 1, out.len, stdout);
    fprintf(stderr, "scripts %u external %u ok %u\n", st.scripts, st.external, st.ok);
    hbuf_free(&out);
    dom_document_free(&doc);
    free(cps);
    free(data);
    return 0;
}

// Parse trees of chosen snippets: precedence, associativity, ASI, the
// regexp / division choice, cover grammars, templates.
static const struct { const char* src; int flags; const char* tree; } SELFCHECK[] = {
    {"a + b * c", 0, "(expr (bin + (id a) (bin * (id b) (id c))))"},
    {"a - b - c", 0, "(expr (bin - (bin - (id a) (id b)) (id c)))"},
    {"a ** b ** c", 0, "(expr (bin ** (id a) (bin ** (id b) (id c))))"},
    {"(-a) ** b", 0, "(expr (bin ** (unary - paren prefix (id a)) (id b)))"},
    {"a ?? b ?? c", 0, "(expr (logic ?? (logic ?? (id a) (id b)) (id c)))"},
    {"a || b && c | d ^ e & f", 0,
     "(expr (logic || (id a) (logic && (id b) (bin | (id c) (bin ^ (id d) (bin & (id e) (id f)))))))"},
    {"a == b < c << d", 0, "(expr (bin == (id a) (bin < (id b) (bin << (id c) (id d)))))"},
    {"a ? b : c ? d : e", 0, "(expr (cond (id a) (id b) (cond (id c) (id d) (id e))))"},
    {"x = y = z", 0, "(expr (assign = (id x) (assign = (id y) (id z))))"},
    {"x ?\?= y", 0, "(expr (assign ?\?= (id x) (id y)))"},
    {"a, b, c", 0, "(expr (seq [(id a) (id b) (id c)]))"},
    {"new a.b(c)", 0, "(expr (new (member (id a) (id b)) (id c)))"},
    {"new a()()", 0, "(expr (call (new (id a))))"},
    {"new new a()()", 0, "(expr (new (new (id a))))"},
    {"a?.b.c()", 0, "(expr (chain (call (member (member ?. (id a) (id b)) (id c)))))"},
    {"a?.[0]?.(1)", 0, "(expr (chain (call ?. (member computed ?. (id a) (num 0)) (num 1))))"},
    {"a / b / c", 0, "(expr (bin / (bin / (id a) (id b)) (id c)))"},
    {"x = /=/g", 0, "(expr (assign = (id x) (re \"=\" \"g\")))"},
    {"a\n/b/g", 0, "(expr (bin / (bin / (id a) (id b)) (id g)))"},
    {"{}\n/b/g", 0, "(block) (expr (re \"b\" \"g\"))"},
    {"a\n++b", 0, "(expr (id a)) (expr (update ++ prefix (id b)))"},
    {"return\nx", 0, "error: illegal return statement"},
    {"function f(){return\nx}", 0, "(fn (id f) _ (block [(return) (expr (id x))]))"},
    {"x\n=>1", 0, "error: unexpected token"},
    {"(a, b) => a + b", 0, "(expr (fn arrow expr-body _ [(id a) (id b)] (bin + (id a) (id b))))"},
    {"async (a) => await a", 0, "(expr (fn async arrow expr-body _ (id a) (await (id a))))"},
    {"async(a)", 0, "(expr (call (id async) (id a)))"},
    {"[a, {b: [c = 1]}] = d", 0,
     "(expr (assign = (apat [(id a) (opat (prop (id b) (apat (default (id c) (num 1)))))]) (id d)))"},
    {"({a = 1} = b)", 0, "(expr (assign = paren (opat (prop shorthand (id a) (default (id a) (num 1)))) (id b)))"},
    {"({a = 1})", 0, "error: invalid shorthand property initializer"},
    {"`a${b}c${d}e`", 0, "(expr (tpl [(q \"a\" \"a\") (q \"c\" \"c\") (q \"e\" \"e\")] [(id b) (id d)]))"},
    {"t`\\u{`", 0, "(expr (tagged (id t) (tpl (q undefined \"\\u005cu{\"))))"},
    {"`\\u{`", 0, "error: invalid escape sequence in template"},
    {"'\\x41\\u{1F600}\\101'", 0, "(expr directive (str \"A\\ud83d\\ude00A\"))"},
    {"'use strict'; '\\101'", 0, "error: octal escape sequences are not allowed in strict mode"},
    {"0x1_0 + 1e-3 + 10n + .5", 0, "(expr (bin + (bin + (bin + (num 0x1_0) (num 1e-3)) (bigint 10n)) (num .5)))"},
    {"let\nx = 1", 0, "(var let (decl (id x) (num 1)))"},
    {"if (a) let\nx", 0, "(if (id a) (expr (id let))) (expr (id x))"},
    {"let [a] = b", 0, "(var let (decl (apat (id a)) (id b)))"},
    {"for (let of of x);", 0, "(for-of (var let (decl (id of))) (id x) _ (empty))"},
    {"for (async of => 1;;);", 0, "(for (fn async arrow expr-body _ (id of) (num 1)) _ _ (empty))"},
    {"for (async of x);", 0, "error: unexpected token"},
    {"for ((async) of x);", 0, "(for-of (id async paren) (id x) _ (empty))"},
    {"a: b: while (1) continue a;", 0, "(label a _ _ _ (label b _ _ _ (while (num 1) _ _ (continue a))))"},
    {"a: { continue a; }", 0, "error: continue must refer to a loop label"},
    {"class A extends B { static #x = 1; get #y() {} static { this.#x; } constructor() { super(); } }", 0,
     "(class (id A) (id B) [(elem field static (# x) (num 1)) (elem get (# y) (fn method strict _ _ (block))) "
     "(elem static-block static _ (block (expr (member (this) (# x))))) "
     "(elem constructor (id constructor) (fn method strict _ _ (block (expr (call (super))))))])"},
    {"class A { m() { super(); } }", 0, "error: 'super' call is not allowed here"},
    {"function* g() { yield* a; yield\nb }", 0,
     "(fn gen (id g) _ (block [(expr (yield * (id a))) (expr (yield)) (expr (id b))]))"},
    {"import a, {b as c, 'd e' as f} from 'm' with {type: 'json'}; export {c as default}; export * as n from 'x'",
     JS_PARSE_MODULE,
     "(import [(ispec _ (id a)) (ispec (id b) (id c)) (ispec (str \"d e\") (id f))] (str \"m\") (attr (id type) (str \"json\"))) "
     "(export _ (espec (id c) (id default))) (export-all (id n) _ (str \"x\"))"},
    {"export {x}", JS_PARSE_MODULE, "error: export of an undeclared name"},
    {"await x", JS_PARSE_MODULE, "(expr (await (id x)))"},
    {"await x", 0, "error: unexpected token"},
    {"<!-- c\nx --> y\n--> z", 0, "(expr (bin > (update -- (id x)) (id y)))"},
    {"x = function f(a, a) {}", 0, "(expr (assign = (id x) (fn (id f) [(id a) (id a)] (block))))"},
    {"x = function f(a, a) { 'use strict' }", 0, "error: duplicate parameter name"},
    {"f() = 1", 0, "(expr (assign = (call (id f)) (num 1)))"},
    {"'use strict'; f() = 1", 0, "error: invalid assignment target"},
    {"{ function f(){} function f(){} }", 0, "(block [(fn (id f) _ (block)) (fn (id f) _ (block))])"},
    {"'use strict'; { function f(){} function f(){} }", 0, "error: identifier has already been declared"},
    {"try {} catch (e) { var e; }", 0, "(try (block) (id e) (block (var var (decl (id e)))))"},
    {"try {} catch ([e]) { var e; }", 0, "error: identifier has already been declared"},
    {"/(?<a>x)|(?<a>y)/; /[\\p{RGI_Emoji}--\\q{x}]/v", 0,
     "(expr (re \"(?<a>x)|(?<a>y)\" \"\")) (expr (re \"[\\u005cp{RGI_Emoji}--\\u005cq{x}]\" \"v\"))"},
    {"/(?<a>x)(?<a>y)/", 0, "error: duplicate capture group name"},
    {"/[^\\p{RGI_Emoji}]/v", 0, "error: invalid property name"},
};

static int selfcheck(void) {
    int bad = 0, n = (int) (sizeof SELFCHECK / sizeof *SELFCHECK);
    for (int i = 0; i < n; i++) {
        const char* got = dump_program(SELFCHECK[i].src, SELFCHECK[i].flags);
        if (strcmp(got, SELFCHECK[i].tree)) {
            printf("FAIL %s\n  want %s\n  got  %s\n", SELFCHECK[i].src, SELFCHECK[i].tree, got);
            bad++;
        }
    }
    printf("selfcheck: %d/%d\n", n - bad, n);
    return bad ? 1 : 0;
}


// ---- running scripts ----

static double wall_ms(void* ctx) {
    (void) ctx;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double) ts.tv_sec * 1000.0 + (double) (ts.tv_nsec / 1000000);
}

static void print_out(void* ctx, const char* s, uint32_t len) {
    (void) ctx;
    fwrite(s, 1, len, stdout);
}

// test262 async tests report through print() (harness/doneprintHandle.js)
static int g_async;            // 0 nothing yet, 1 complete, 2 failure
static char g_async_msg[256];

static void print_none(void* ctx, const char* s, uint32_t len) {
    (void) ctx;
    static const char ok[] = "Test262:AsyncTestComplete", bad[] = "Test262:AsyncTestFailure:";
    if (len >= sizeof ok - 1 && !memcmp(s, ok, sizeof ok - 1)) {
        if (!g_async) g_async = 1;
    } else if (len >= sizeof bad - 1 && !memcmp(s, bad, sizeof bad - 1)) {
        g_async = 2;
        uint32_t n = len - (sizeof bad - 1);
        if (n >= sizeof g_async_msg) n = sizeof g_async_msg - 1;
        memcpy(g_async_msg, s + sizeof bad - 1, n);
        g_async_msg[n] = 0;
        for (uint32_t i = 0; i < n; i++)
            if (g_async_msg[i] == '\n') g_async_msg[i] = ' ';
    }
}

// "<ctor name>: <ToString>" of an exception, for reports
static void describe_exc(js_vm* vm, jsv exc, char* out, uint32_t cap) {
    char name[128] = "?";
    if (jsv_is_obj(exc)) {
        jsv c = js_get_simple(vm, exc, JS_A(vm, JS_ATOM_CONSTRUCTOR));
        if (jsv_is_obj(c)) {
            jsv n = js_get_simple(vm, c, JS_A(vm, JS_ATOM_NAME));
            if (jsv_is_str(n)) name[js_str_to_utf8(n, name, sizeof name - 1)] = 0;
        }
    }
    jsv s = js_error_to_string_simple(vm, exc);
    uint32_t n = (uint32_t) snprintf(out, cap, "%s|", name);
    if (jsv_is_str(s) && n < cap) n += js_str_to_utf8(s, out + n, cap - n - 1);
    out[n < cap ? n : cap - 1] = 0;
    for (char* p = out; *p; p++)
        if (*p == '\n' || *p == '\r') *p = ' ';
}

// ---- module loading: file paths, resolved against the referrer's directory ----

static int host_resolve(js_vm* vm, void* ctx, jsv referrer, jsv spec, jsv* url) {
    (void) ctx;
    static char ref[4096], sp[4096], path[8192];
    ref[jsv_is_str(referrer) ? js_str_to_utf8(referrer, ref, sizeof ref - 1) : 0] = 0;
    sp[js_str_to_utf8(spec, sp, sizeof sp - 1)] = 0;
    if (sp[0] == '/') {
        snprintf(path, sizeof path, "%s", sp);
    } else {
        char* slash = strrchr(ref, '/');
        int dl = slash ? (int) (slash - ref) : 0;
        snprintf(path, sizeof path, "%.*s/%s", dl, ref, sp);
    }
    // normalize "." and ".." segments
    char* seg[512];
    int n = 0;
    for (char* t = strtok(path, "/"); t && n < 512; t = strtok(NULL, "/")) {
        if (!strcmp(t, ".")) continue;
        if (!strcmp(t, "..")) {
            if (n) n--;
            continue;
        }
        seg[n++] = t;
    }
    static char out[8192];
    size_t len = 0;
    for (int i = 0; i < n && len + 2 < sizeof out; i++) len += (size_t) snprintf(out + len, sizeof out - len, "/%s", seg[i]);
    *url = js_str_from_utf8(vm, out, (uint32_t) len);
    return *url == JSV_UNDEF ? -1 : 0;
}

static int host_fetch(js_vm* vm, void* ctx, jsv url, jsv* source) {
    (void) ctx;
    static char path[8192];
    path[js_str_to_utf8(url, path, sizeof path - 1)] = 0;
    long len;
    unsigned char* f = read_file(path, &len);
    if (!f) return js_throw_error_v(vm, JS_ERR_TYPE, "Cannot load module ", url);
    *source = js_str_from_utf8(vm, (const char*) f, (uint32_t) len);
    free(f);
    return *source == JSV_UNDEF ? -1 : 0;
}

// Runs the files concatenated as one script in a fresh realm with $262.
// Prints "ok" or "exc <ctor>|<message>" (also for early errors).
// module: the last file is a module (the others a script run first).
static int run_files(char** files, int nfiles, bool strict, uint64_t steps, bool quiet, bool async, bool module, char* line,
                     uint32_t cap) {
    g_async = 0;
    uint64_t total = 0;
    unsigned char* src = NULL;
    for (int i = 0; i < nfiles - (module ? 1 : 0); i++) {
        long len;
        unsigned char* f = read_file(files[i], &len);
        if (!f) {
            snprintf(line, cap, "io %s", files[i]);
            free(src);
            return 2;
        }
        src = (unsigned char*) realloc(src, total + (uint64_t) len + 2);
        memcpy(src + total, f, (size_t) len);
        total += (uint64_t) len;
        src[total++] = '\n';
        free(f);
    }
    js_vm* vm = (js_vm*) calloc(1, sizeof(js_vm));
    if (!js_vm_init(vm)) {
        snprintf(line, cap, "init failed");
        free(vm);
        free(src);
        return 2;
    }
    vm->print = quiet ? print_none : print_out;
    vm->now = wall_ms;
    vm->step_limit = steps;
    vm->module_resolve = host_resolve;
    vm->module_fetch = host_fetch;
    static char abs[8192];
    if (nfiles && realpath(files[nfiles - 1], abs)) vm->script_url = js_str_from_utf8(vm, abs, (uint32_t) strlen(abs));
    js_object* host = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
    jsv hv = JSV_MK(JSV_TAG_OBJ, (uintptr_t) host);
    bool ok = host && js_lib_host_init(vm, host) &&
              js_define_value(vm, host, lib_atom(vm, "global"), JSV_MK(JSV_TAG_OBJ, (uintptr_t) vm->global), JS_P_DEFAULT) &&
              js_define_value(vm, vm->global, lib_atom(vm, "$262"), hv, JS_P_DEFAULT);
    if (!ok) {
        snprintf(line, cap, "init failed");
    } else {
        js_result r = js_eval_script(vm, src ? src : (const uint8_t*) "", (uint32_t) total, strict);
        if (r.ok && js_run_jobs(vm) < 0) r.ok = false;  // the microtasks after the script
        if (r.ok && module) {
            jsv p;
            if (js_module_run(vm, JSV_UNDEF, vm->script_url, &p) < 0) {
                r.ok = false;
                r.value = vm->exc;
            } else if (js_run_jobs(vm) < 0) {
                r.ok = false;
            } else {
                js_promise* pr = (js_promise*) jsv_ptr(p);
                if (pr->state == JS_PROMISE_REJECTED) {
                    r.ok = false;
                    r.value = pr->result;
                }
            }
        }
        if (r.ok && async && g_async != 1) {
            snprintf(line, cap, "exc async|%s", g_async == 2 ? g_async_msg : "$DONE never called");
        } else if (r.ok) {
            snprintf(line, cap, "ok");
        } else if (vm->interrupted) {
            snprintf(line, cap, "timeout");
        } else {
            char d[512];
            describe_exc(vm, r.value, d, sizeof d);
            snprintf(line, cap, "exc %s", d);
        }
    }
    js_vm_free(vm);
    free(vm);
    free(src);
    return 0;
}

// stdin lines "<s|S> <file> [<file>...]" (S: strict); one result line each
static int run_batch(uint64_t steps) {
    static char buf[1 << 16];
    while (fgets(buf, sizeof buf, stdin)) {
        char* files[64];
        int n = 0;
        char* save;
        char* mode = strtok_r(buf, " \n", &save);
        if (!mode) continue;
        char* t;
        while (n < 64 && (t = strtok_r(NULL, " \n", &save))) files[n++] = t;
        char line[1024];
        // modes: s / S sloppy / strict, a / A the same for an async test, m / M a module test (sync / async)
        char m = mode[0];
        run_files(files, n, m == 'S' || m == 'A', steps, true, m == 'a' || m == 'A' || m == 'M', m == 'm' || m == 'M', line,
                  sizeof line);
        printf("%s\n", line);
        fflush(stdout);
    }
    return 0;
}
int main(int argc, char** argv) {
    if (argc >= 2 && !strcmp(argv[1], "batch")) return batch();
    if (argc >= 2 && !strcmp(argv[1], "selfcheck")) return selfcheck();
    if (argc >= 2 && !strcmp(argv[1], "runbatch")) return run_batch(argc >= 3 ? strtoull(argv[2], 0, 10) : 100000000);
    if (argc >= 3 && !strcmp(argv[1], "run")) {
        int i = 2;
        bool strict = false, module = false;
        if (!strcmp(argv[i], "-s")) strict = true, i++;
        if (i < argc && !strcmp(argv[i], "-m")) module = true, i++;  // the last file is a module
        char line[1024];
        int rc = run_files(argv + i, argc - i, strict, 0, false, false, module, line, sizeof line);
        printf("%s\n", line);
        return rc ? rc : strcmp(line, "ok") ? 1 : 0;
    }
    if (argc == 3 && !strcmp(argv[1], "scripts")) return page_scripts(argv[2]);
    if (argc >= 3 && !strcmp(argv[1], "dump")) {
        long len;
        char* src = (char*) read_file(argv[argc - 1], &len);
        if (!src) return 2;
        js_program prog;
        hbuf b = {0};
        if (js_parse((const uint8_t*) src, (uint32_t) len, !strcmp(argv[2], "-m") ? JS_PARSE_MODULE : 0, &prog))
            js_dump(&prog, (const uint8_t*) src, &b);
        else
            printf("error: %s", prog.err);
        fwrite(b.p ? b.p : (uint8_t*) "", 1, b.len, stdout);
        printf("\n");
        hbuf_free(&b);
        js_program_free(&prog);
        free(src);
        return 0;
    }
    if (argc >= 3 && (!strcmp(argv[1], "parse") || !strcmp(argv[1], "stat"))) {
        int flags = 0;
        int i = 2;
        if (!strcmp(argv[i], "-m")) flags = JS_PARSE_MODULE, i++;
        else if (!strcmp(argv[i], "-s")) flags = JS_PARSE_STRICT, i++;
        if (i >= argc) return 2;
        return parse_file(argv[i], flags, !strcmp(argv[1], "stat"));
    }
    if (argc >= 4 && !strcmp(argv[1], "regexp")) {
        static uint16_t pat[1 << 16], fl[64];
        uint32_t pn = to_u16(argv[2], pat), fn = to_u16(argv[3], fl);
        const char* e = js_regexp_check(pat, pn, fl, fn);
        printf("%s\n", e ? e : "ok");
        return 0;
    }
    fprintf(stderr, "usage: js_host_test parse|stat|dump [-m|-s] <file> | scripts <html file> | batch | selfcheck | regexp <pattern> <flags>\n");
    return 2;
}
