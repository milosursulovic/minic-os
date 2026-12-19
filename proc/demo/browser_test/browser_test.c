// The browser (proc/apps/browser) driven over its app port, spawned by
// the shell's `browsertest`, which passes its arguments in BROWSER_ARGS:
//
//   browsertest suite        every case of tools/browser_test/server.py,
//                            served by the host (10.0.2.2) on 8100 (http),
//                            8443 (https, test PKI) and 8444 (expired cert)
//   browsertest clicks       just the link clicks on /html/links.html and
//                            the window resizes on /html/responsive.html
//   browsertest <url>...     just these
//
// For each URL it prints the browser's own `check` line - status,
// redirects, head/body/wire byte counts and the SHA-256 of the header
// block and of the decoded body - or the error's name, plus the final URL
// the `dom` line (node count, quirks mode, size and SHA-256 of the
// DOM's html5lib-format dump) and the `style` line (viewport, element,
// distinct-style and rule counts, size and SHA-256 of the computed-style
// dump, linked and @imported sheets included), the `layout` line
// (viewport, size and SHA-256 of the geometry dump; "none" for anything
// not HTML) and the `render` line (the whole document painted: size and
// SHA-256 of its pixels) and the `jsrun` line (the scripts run - counts,
// size and SHA-256 of the document after them as Chrome's --dump-dom prints
// it; "off" when loaded without scripts: the suite runs scripts only on
// the tools/dom_test pages, /dompages/). The suite then clicks links on
// /html/links.html and prints where each click went, and resizes the
// window on /html/responsive.html, printing the style, layout and render
// lines at each size ("resized<N>").
// tools/browser_test/check.py fetches the same URLs with curl on the host
// (parses the bodies with tools/html_test/html_host_test, styles them with
// tools/css_test/css_host_test, lays out and paints them with
// tools/layout_test/layout_host_test, runs the /dompages/ scripts with
// tools/dom_test/dom_host_test) and compares the lines.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define APP_BROWSER 15
#define LOAD_TICKS 12000

static char g_line[512];

static size_t text_len(const char* s) {
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static void join(char* out, size_t cap, const char* a, const char* b, const char* c, const char* d) {
    const char* parts[4] = {a, b, c, d};
    size_t n = 0;
    for (int i = 0; i < 4; i++) {
        for (const char* p = parts[i]; p && *p && n + 1 < cap; p++) {
            out[n++] = *p;
        }
    }
    out[n] = 0;
}

static bool starts_with(const char* s, const char* prefix) {
    while (*prefix) {
        if (*s++ != *prefix++) {
            return false;
        }
    }
    return true;
}

static int send(const char* msg, char* reply, uint32_t cap) {
    int n = gt_app_send("browser", msg, (uint32_t) text_len(msg), reply, cap - 1);
    reply[n < 0 ? 0 : n] = 0;
    return n;
}

// Waits until the browser's port answers (it was just started).
static bool browser_ready(void) {
    char reply[64];
    uint64_t start = gt_get_ticks();
    while (gt_get_ticks() - start < 3000) {
        if (send("state", reply, sizeof(reply)) >= 0) {
            return true;
        }
        gt_sleep_ticks(10);
    }
    return false;
}

static bool wait_done(void) {
    char reply[64];
    uint64_t start = gt_get_ticks();
    while (gt_get_ticks() - start < LOAD_TICKS) {
        send("state", reply, sizeof(reply));
        if (starts_with(reply, "done")) {
            return true;
        }
        gt_sleep_ticks(5);
    }
    return false;
}

// The kernel appends the value in hex: " end=0x0" marks where the line ends.
static void print_line(void) {
    size_t n = text_len(g_line);
    join(g_line + n, sizeof(g_line) - n, " end=0x", NULL, NULL, NULL);
    gt_debug_print(g_line, 0);
}

static void run(const char* url, bool stop_early) {
    char msg[300];
    char reply[260];
    join(msg, sizeof(msg), "load ", url, NULL, NULL);
    send(msg, reply, sizeof(reply));
    if (stop_early) {
        gt_sleep_ticks(50);
        send("stop", reply, sizeof(reply));
    }
    if (!wait_done()) {
        join(g_line, sizeof(g_line), "browser: ", url, " => no answer", NULL);
        print_line();
        return;
    }
    send("check", reply, sizeof(reply));
    join(g_line, sizeof(g_line), "browser: ", url, " => ", reply);
    print_line();
    if (!starts_with(reply, "error")) {
        send("url", reply, sizeof(reply));
        join(g_line, sizeof(g_line), "browser: ", url, " final=", reply);
        print_line();
        send("timing", reply, sizeof(reply));
        join(g_line, sizeof(g_line), "browser: ", url, " ticks=", reply);
        print_line();
        send("dom", reply, sizeof(reply));
        join(g_line, sizeof(g_line), "browser: ", url, " dom=", reply);
        print_line();
        send("js", reply, sizeof(reply));
        join(g_line, sizeof(g_line), "browser: ", url, " js=", reply);
        print_line();
        send("jsrun", reply, sizeof(reply));
        join(g_line, sizeof(g_line), "browser: ", url, " jsrun=", reply);
        print_line();
        send("style", reply, sizeof(reply));
        join(g_line, sizeof(g_line), "browser: ", url, " style=", reply);
        print_line();
        send("layout", reply, sizeof(reply));
        join(g_line, sizeof(g_line), "browser: ", url, " layout=", reply);
        print_line();
        send("render", reply, sizeof(reply));
        join(g_line, sizeof(g_line), "browser: ", url, " render=", reply);
        print_line();
    }
}

// Clicks at (x, y) in the page area of the page last loaded; prints the
// URL loaded ("none": no link, not http(s), or a same-page fragment) and,
// after a load, the URL it ended at.
static void click(const char* name, const char* xy) {
    char msg[64];
    char reply[260];
    join(msg, sizeof(msg), "click ", xy, NULL, NULL);
    send(msg, reply, sizeof(reply));
    join(g_line, sizeof(g_line), "browser: click ", name, " => ", reply);
    print_line();
    if (!starts_with(reply, "none")) {
        wait_done();
        send("url", reply, sizeof(reply));
        join(g_line, sizeof(g_line), "browser: click ", name, " final=", reply);
        print_line();
    }
}

static void load_quiet(const char* url) {
    char msg[300];
    char reply[64];
    join(msg, sizeof(msg), "load ", url, NULL, NULL);
    send(msg, reply, sizeof(reply));
    wait_done();
}

// Prints the style, layout and render lines of the page on screen as
// "browser: <tag> <url> ...".
static void describe_one(const char* tag, const char* url, const char* what) {
    char reply[260];
    send(what, reply, sizeof(reply));
    join(g_line, sizeof(g_line), "browser: ", tag, " ", url);
    size_t n = text_len(g_line);
    join(g_line + n, sizeof(g_line) - n, " ", what, "=", reply);
    print_line();
}

static void describe(const char* tag, const char* url) {
    describe_one(tag, url, "style");
    describe_one(tag, url, "layout");
    describe_one(tag, url, "render");
}

// /html/responsive.html at two more window sizes: styled and laid out
// again each time (narrow.css only loads once the window is narrow).
static void resize_suite(void) {
    const char* page = "http://10.0.2.2:8100/html/responsive.html";
    char reply[64];
    load_quiet(page);
    describe("resized0", page);
    send("resize 540 420", reply, sizeof(reply));
    wait_done();
    describe("resized1", page);
    send("resize 760 560", reply, sizeof(reply));
    wait_done();
    describe("resized2", page);
}

// /html/links.html: a 100px block link, then one line each (19px at 16px
// DejaVu Sans) for a relative link, a javascript: one and "#end", which
// lies past 2000px of filler.
static void click_suite(void) {
    const char* page = "http://10.0.2.2:8100/html/links.html";
    load_quiet(page);
    click("block", "50 50");
    load_quiet(page);
    click("relative", "10 109");
    load_quiet(page);
    click("javascript", "10 128");
    click("fragment", "10 147");
    click("after-fragment", "50 50");  // scrolled to the end: the filler is under it now
}

// Paths on the test server (tools/browser_test/server.py).
static const char suite_http[] =
    "/plain /chunked /gzip /gzip-chunked /deflate /big /binary /utf8 /lf /interim /close /redirect/3 "
    "/redirect-rel/a/b /notfound /empty /loop /truncated /badchunk /badlength /dot/../plain?x=1 "
    "/html/doc.html /html/crlf.html /html/quirks.html /html/limited.html /html/gen "
    // The CSS engine's pages (tools/css_test/pages), with their linked sheets.
    "/csspages/background.html /csspages/cascade.html /csspages/colors.html /csspages/display.html /csspages/hints.html "
    "/csspages/linked.html /csspages/media.html /csspages/nesting.html /csspages/quirks.html "
    "/csspages/selectors.html /csspages/shorthands.html /csspages/structural.html "
    "/csspages/ua_defaults.html /csspages/units.html /csspages/vars.html /csspages/vars2.html "
    // The layout engine's pages (tools/layout_test/pages).
    "/layoutpages/blocks.html /layoutpages/inline.html /layoutpages/lists.html /layoutpages/tables.html "
    "/layoutpages/inlineblock.html /layoutpages/quirks.html /layoutpages/document.html /layoutpages/images.html "
    "/layoutpages/backgrounds.html /layoutpages/fonts.html /layoutpages/positioned.html /paintpages/gradients.html "
    "/paintpages/positioned.html /layoutpages/floats.html /paintpages/floats.html /layoutpages/floatband.html "
    "/layoutpages/flex.html /paintpages/flex.html /paintpages/opacity.html /layoutpages/flexsizing.html /layoutpages/tablepct.html "
    "/paintpages/opacity_blend.html /paintpages/table_opacity.html /paintpages/table_borders.html /csspages/transforms.html "
    "/layoutpages/transforms.html /paintpages/transforms.html /paintpages/filters.html /paintpages/filter_colors.html "
    "/paintpages/root_effects.html /csspages/grid.html /layoutpages/grid.html /layoutpages/gridsizing.html "
    "/paintpages/grid.html /layoutpages/gridabs.html /csspages/align.html /layoutpages/subgrid.html "
    "/paintpages/subgrid.html /layoutpages/gridstretch.html /csspages/lanes.html /layoutpages/lanes.html "
    "/paintpages/lanes.html /html/links.html /html/scripts.html ";
// Loaded with scripts on (the rest with scripts off: the host tools the
// other lines are compared with parse without them).
static const char suite_scripts[] =
    "/dompages/tree.html /dompages/attrs.html /dompages/markup.html /dompages/scripts.html /dompages/events.html "
    "/dompages/select.html /dompages/text.html /dompages/quirks.html /dompages/modules.html ";
static const char suite_https[] = "/plain /gzip-chunked /big /redirect/3 /to-http /html/doc.html /csspages/linked.html ";

static void run_list(const char* base, const char* list) {
    char path[96];
    const char* p = list;
    while (*p) {
        size_t n = 0;
        while (*p && *p != ' ' && n + 1 < sizeof(path)) {
            path[n++] = *p++;
        }
        path[n] = 0;
        while (*p == ' ') {
            p++;
        }
        if (n) {
            char url[160];
            join(url, sizeof(url), base, path, NULL, NULL);
            run(url, false);
        }
    }
}

__attribute__((section(".text.start"))) void _start(void) {
    char args[400];
    if (gt_env_get("BROWSER_ARGS", args, sizeof(args)) < 0) {
        args[0] = 0;
    }
    char reply[64];
    if (send("state", reply, sizeof(reply)) < 0) {
        gt_spawn_app(APP_BROWSER);
    }
    if (!browser_ready()) {
        gt_debug_print("browser: the app didn't start", 0);
        gt_syscall(12, 0, 0, 0);
    }
    if (starts_with(args, "suite")) {
        send("testroots", reply, sizeof(reply));
        send("scripts off", reply, sizeof(reply));
        run_list("http://10.0.2.2:8100", suite_http);
        run_list("https://10.0.2.2:8443", suite_https);
        send("scripts on", reply, sizeof(reply));
        run_list("http://10.0.2.2:8100", suite_scripts);
        send("scripts off", reply, sizeof(reply));
        run("http://10.0.2.2:8100/stall", true);     // Stop in the middle of a response
        run("http://10.0.2.2:8199/", false);         // nothing listens: refused
        run("http://no-such-host.invalid/", false);  // NXDOMAIN
        run("https://10.0.2.2:8444/plain", false);   // expired certificate
        run("ftp://10.0.2.2/", false);               // not ours
        click_suite();
        resize_suite();
    } else if (starts_with(args, "clicks")) {
        click_suite();
        resize_suite();
    } else {
        char* p = args;
        while (*p) {
            while (*p == ' ') {
                p++;
            }
            char* start = p;
            while (*p && *p != ' ') {
                p++;
            }
            if (*p) {
                *p++ = 0;
            }
            if (*start) {
                run(start, false);
            }
        }
    }
    gt_debug_print("browser: finished", 0);
    gt_syscall(12, 0, 0, 0);
}
