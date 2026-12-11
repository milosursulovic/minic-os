#!/usr/bin/env python3
"""Hostile inputs for the CSS engine, through css_host_test's stat mode:

  stress.py <css_host_test> <work dir>     (CSS_STACK_KB: the stack, 1024)

Each case is a generated page; it must finish within its time limit (the
host tool runs under ASan/UBSan, so the limits are generous) on the stack
a browser thread has (1MB; give an ASan build more), keep the
number of live html_pages_alloc blocks well below the browser's 256
mappings, and where it says so, spend the match budget or stay under it.
Exits 1 on the first case that does not.
"""
import os
import re
import subprocess
import sys
import time

MAX_BLOCKS = 64


def page(style, body, quirks=False):
    return ("" if quirks else "<!DOCTYPE html>") + "<html><head><style>" + style + "</style></head><body>" + body


def deep(n, inner="<span>x</span>", tag="div"):
    return "<%s>" % tag * n + inner + "</%s>" % tag * n


CASES = [
    # name, page, seconds, budget: None (don't care) / "under" / "spent"
    ("deep 100k, descendant chains",
     page("div div div div span { color: red } x div div { color: blue } div:nth-child(1) > div { margin: 1px }",
          deep(100000)), 20, "under"),
    ("deep 2k, failing 10-compound descendant chain (exponential without pruning)",
     page("a " + "div " * 10 + "span { color: red } a div ~ div div + div span { color: blue }", deep(2000)),
     10, "under"),
    ("wide 100k siblings, nth/of-type from the index",
     page("li:nth-child(2n+1) { color: red } li:nth-last-of-type(3) { color: blue } "
          "li:first-of-type, li:last-of-type, li:only-of-type { margin: 1px } li ~ li ~ li ~ x { color: green }",
          "<ul>" + "<li>a</li>" * 100000 + "</ul>"), 20, "under"),
    ("wide 50k siblings, nth-child(of S) (quadratic: budget)",
     page("li:nth-child(2 of .x) { color: red } li:nth-last-child(3 of li) { color: blue }",
          "<ul>" + "<li class=x>a</li>" * 50000 + "</ul>"), 30, "spent"),
    ("deep 20k, :has(descendant) with no match (quadratic: budget)",
     page("div:has(span) { color: red } div:has(> p) { color: blue }", deep(20000, "<b></b>")), 30, "spent"),
    ("20k rules x 20k elements, one class each",
     page("".join(".c%d { margin-left: %dpx }" % (k, k % 50) for k in range(20000)),
          "".join("<p class=c%d>x</p>" % k for k in range(20000))), 20, "under"),
    ("var() bomb",
     page(":root { --a: x x x x x x x x x x; " + " ".join(
         "--%s: var(--%s) var(--%s) var(--%s) var(--%s) var(--%s) var(--%s) var(--%s) var(--%s);"
         % ((chr(98 + k),) + (chr(97 + k),) * 8) for k in range(10)) + " } p { content: var(--k); }",
          "<p>x</p>" * 100), 10, None),
    ("var() cycle across 10k properties",
     page(":root { " + " ".join("--v%d: var(--v%d);" % (k, (k + 1) % 10000) for k in range(10000)) +
          " } p { width: var(--v0, 5px) }", "<p>x</p>"), 10, None),
    ("selector nesting :is( x 20000",
     page(":is(" * 20000 + "p" + ")" * 20000 + " { color: red }", "<p>x</p>"), 10, None),
    ("selector list of 50k selectors",
     page(", ".join("p.c%d" % k for k in range(50000)) + " { color: red }", "<p class=c49999>x</p>"), 10, None),
    ("style rule nesting 20000 deep",
     page("p { " * 20000 + "color: red;" + " }" * 20000, "<p>x</p>"), 10, None),
    ("@layer block nesting 20000 deep",
     page("@layer a { " * 20000 + "p { color: red }" + " }" * 20000, "<p>x</p>"), 10, None),
    ("complex selector of 20000 compounds",
     page("div " * 20000 + "p { color: red } " + "p " + "+ p " * 20000 + "{ color: blue }",
          deep(300, "<p>x</p><p>y</p>")), 10, None),
    ("complex selector of 20000 compounds matching a 20000-deep DOM",
     page("div " * 19999 + "div { color: red } " + "div > " * 19999 + "div { color: blue }", deep(20000)), 30, None),
    ("@media nesting 20000 deep",
     page("@media all { " * 20000 + "p { color: red }" + " }" * 20000, "<p>x</p>"), 10, None),
    ("calc() nesting 20000 deep",
     page("p { width: " + "calc(" * 20000 + "1px" + ")" * 20000 + " }", "<p>x</p>"), 10, None),
    ("@supports condition nesting 20000 deep",
     page("@supports " + "(" * 20000 + "color: red" + ")" * 20000 + " { p { color: red } } "
          "@supports " + "not (" * 20000 + "a: b" + ")" * 20000 + " { p { color: blue } }", "<p>x</p>"), 10, None),
    ("@media condition nesting 20000 deep",
     page("@media " + "(" * 20000 + "width > 1px" + ")" * 20000 + " { p { color: red } } "
          "@media " + "not (" * 20000 + "color" + ")" * 20000 + " { p { color: blue } }", "<p>x</p>"), 10, None),
    ("var() fallback nesting 20000 deep",
     page("p { width: " + "var(--a, " * 20000 + "1px" + ")" * 20000 + "; --b: " + "var(--c, " * 20000 + "x"
          + ")" * 20000 + " }", "<p>x</p>"), 10, None),
    ("10k @property (non-inheriting) x 20k elements",
     page("".join("@property --p%d { syntax: '<length>'; inherits: false; initial-value: %dpx }" % (k, k)
                  for k in range(10000)) + " p { width: var(--p9999) }", "<p>x</p>" * 20000), 30, "under"),
    ("10k root custom properties, every element declares one",
     page(":root { " + " ".join("--r%d: %d;" % (k, k) for k in range(10000)) + " } * { --x: 1 } p { order: var(--r5) }",
          "<p>x</p>" * 20000), 30, "under"),
    ("10k root custom properties, 100k elements read them",
     page(":root { " + " ".join("--r%d: %dpx;" % (k, k) for k in range(10000)) + " } p { width: var(--r9999) }",
          "<p>x</p>" * 100000), 30, "under"),
    ("20k-deep chain adding a name per level over 10k root properties (flattening: budget)",
     page(":root { " + " ".join("--r%d: %d;" % (k, k) for k in range(10000)) + " } "
          + "".join(".l%d { --v%d: %d }" % (k, k, k) for k in range(20000)) + " p { order: var(--r5) }",
          "".join("<div class=l%d>" % k for k in range(20000)) + "<p>x</p>" + "</div>" * 20000), 30, "spent"),
    (":not() chain of 20000 and :has() of 20000",
     page("p" + ":not(.a)" * 20000 + " { color: red } div:has(" + "> div " * 20000 + ") { color: blue }",
          "<p>x</p>" + deep(100)), 10, None),
    ("deep 100k, ancestor filter rejects every rule",
     page("".join("x%d div div { color: red } .c%d div { color: blue } #i%d > div { color: green }\n"
                  % (k, k, k) for k in range(200)), deep(100000)), 30, "under"),
    ("unbalanced openers x 200k",
     page("p { color: red } " + "([{" * 70000, "<p>x</p>"), 10, None),
    ("5MB stylesheet",
     page("".join("div#i%d.c%d > p[title~=\"t%d\"]:hover::before { margin: %dpx %dpx; color: #%06x }\n"
                  % (k, k, k, k % 9, k % 7, k * 2654435761 % 0xffffff) for k in range(60000)),
          "<div><p>x</p></div>" * 100), 20, "under"),
    ("@import of itself and a chain",
     None, 10, None),
    ("100k inline styles",
     page("", "".join("<p style=\"margin-left: %dpx; color: rgb(%d 0 0)\">x</p>" % (k % 97, k % 255)
                      for k in range(100000))), 30, "under"),
    ("100k distinct custom property values",
     page("p { width: var(--w) }", "".join("<p style=\"--w: %dpx\">x</p>" % k for k in range(100000))), 30, "under"),
]


def main():
    tool, work = sys.argv[1:3]
    os.makedirs(work, exist_ok=True)
    # The @import case: a sheet importing itself, and a chain of 300.
    with open(os.path.join(work, "self.css"), "w") as f:
        f.write('@import "self.css"; @import "c0.css"; p { color: red }')
    for k in range(300):
        with open(os.path.join(work, "c%d.css" % k), "w") as f:
            f.write('@import "c%d.css"; p { margin-left: %dpx }' % (k + 1, k))
    failed = False
    for name, html, limit, budget in CASES:
        if html is None:
            html = page("", "<p>x</p>").replace("<style></style>", '<link rel=stylesheet href="self.css">')
        path = os.path.join(work, re.sub(r"[^a-z0-9]+", "_", name.lower())[:40] + ".html")
        with open(path, "w") as f:
            f.write(html)
        t = time.time()
        # With the stack a browser thread has (USTACK_THREAD_RESERVE, 1MB);
        # ASan's frames are bigger, so its builds get more.
        stack_kb = int(os.environ.get("CSS_STACK_KB", "1024"))
        r = subprocess.run(["bash", "-c", 'ulimit -s %d && exec "$0" "$@"' % stack_kb, tool, "stat", path, "800", "600"],
                           capture_output=True, text=True)
        secs = time.time() - t
        out = r.stdout.strip()
        problems = []
        if r.returncode != 0:
            problems.append("exit %d: %s" % (r.returncode, r.stderr.strip()[-400:]))
        else:
            if secs > limit:
                problems.append("%.1fs > %ds" % (secs, limit))
            blocks = int(re.search(r"peak-blocks (\d+)", out).group(1))
            if blocks > MAX_BLOCKS:
                problems.append("%d blocks live > %d" % (blocks, MAX_BLOCKS))
            spent = "budget spent" in out
            if budget == "under" and spent:
                problems.append("match budget spent")
            if budget == "spent" and not spent:
                problems.append("match budget not spent")
        print("%-4s %-75s %5.1fs  %s" % ("FAIL" if problems else "ok", name, secs, out))
        for p in problems:
            print("     " + p)
        failed = failed or bool(problems)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
