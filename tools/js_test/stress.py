#!/usr/bin/env python3
"""Hostile inputs for the JavaScript parser, through js_host_test's stat mode:

  stress.py <js_host_test> <work dir>     (JS_STACK_KB: the stack, 1024)

Each case is a generated script that must finish within its time limit
(generous: the tool may run under ASan/UBSan) on the stack a browser thread
has (1MB; an ASan build gets more), keep the number of live html_pages_alloc
blocks well below the browser's 256 mappings, and end the way it says: "ok"
(parsed), "deep" (refused as too deeply nested - never a stack overflow) or
"error" (some SyntaxError). Exits 1 on the first case that does not.
"""
import os
import re
import subprocess
import sys
import time

MAX_BLOCKS = 64
K = 100000


def nest(n, a, b, inner="x"):
    return a * n + inner + b * n


CASES = [
    # name, source, module, seconds, expected
    ("100k nested array literals", nest(K, "[", "]"), False, 10, "deep"),
    ("100k nested parentheses", nest(K, "(", ")"), False, 10, "deep"),
    ("100k nested blocks", nest(K, "{", "}", ";"), False, 10, "deep"),
    ("100k nested object literals", "x = " + nest(K, "{a:", "}", "1"), False, 10, "deep"),
    ("100k unary operators", "!" * K + "x", False, 10, "deep"),
    ("100k chained assignments", "a=" * K + "1", False, 10, "deep"),
    ("100k nested arrows", "x=>" * K + "1", False, 10, "deep"),
    ("100k nested functions", nest(K, "function f(){", "}", ""), False, 10, "deep"),
    ("100k nested conditionals", "a?b:" * K + "c", False, 10, "deep"),
    ("100k nested templates", nest(K, "`${", "}`", "1"), False, 10, "deep"),
    ("100k nested array patterns", "var " + nest(K, "[", "]", "a") + " = x", False, 10, "deep"),
    ("100k nested classes", nest(K, "class A extends (", ") {}", "B"), False, 10, "deep"),
    ("100k else-if chain", "if (a) {} " + "else if (a) {} " * K, False, 10, "deep"),
    ("100k nested regexp groups", "/" + nest(K, "(", ")", "a") + "/", False, 10, "deep"),
    ("100k nested v-flag classes", "/" + nest(K, "[", "]", "a") + "/v", False, 10, "deep"),
    # within the limits: must parse on the browser's stack
    ("400 nested array literals", nest(400, "[", "]"), False, 10, "ok"),
    ("400 nested parentheses", nest(400, "(", ")"), False, 10, "ok"),
    ("300 nested functions", nest(300, "function f(){", "}", ""), False, 10, "ok"),
    ("300 nested arrow bodies", nest(300, "()=>{", "}", ""), False, 10, "ok"),
    ("300 nested object patterns", "var " + nest(300, "{a:", "}", "b") + " = x", False, 10, "ok"),
    ("400 nested regexp groups", "/" + nest(400, "(", ")", "a") + "/u", False, 10, "ok"),
    # wide and long
    ("1M-term + chain", "x = " + "a+" * 1000000 + "a", False, 20, "ok"),
    ("1M-member chain", "x = a" + ".b" * 1000000, False, 20, "ok"),
    ("1M-call chain", "f" + "()" * 1000000, False, 20, "ok"),
    ("100k let declarations in a block", "{" + "".join("let a%d=%d;" % (i, i) for i in range(K)) + "}", False, 20, "ok"),
    ("100k var redeclarations", "var a;" * K, False, 20, "ok"),
    ("100k parameters", "function f(" + ",".join("a%d" % i for i in range(K)) + "){}", False, 20, "ok"),
    ("100k arrow parameters, one duplicate", "(" + ",".join("a%d" % i for i in range(K)) + ",a7) => 1", False, 20, "error"),
    ("100k labels in sequence", "".join("L%d: ;" % i for i in range(K)), False, 20, "ok"),
    ("100k-case switch", "switch (x) {" + "".join("case %d: break;" % i for i in range(K)) + "}", False, 20, "ok"),
    ("100k-property object", "x = {" + ",".join("p%d: %d" % (i, i) for i in range(K)) + "}", False, 20, "ok"),
    ("100k private names", "class A {" + "".join("#p%d = this.#p%d;" % (i, (i + 1) % K) for i in range(K)) + "}", False, 20, "ok"),
    ("100k exports", "".join("export let e%d = 1;" % i for i in range(K)), True, 20, "ok"),
    ("20k vars under 500 nested blocks", "{" * 500 + "var v;" * 20000 + "}" * 500, False, 20, "ok"),
    ("10MB string literal", "x = '" + "a" * 10000000 + "'", False, 20, "ok"),
    ("1MB identifier", "x" * 1000000, False, 20, "ok"),
    ("1MB numeric literal", "x = " + "1" * 1000000, False, 20, "ok"),
    ("10MB of comments", "/*" + " " * 10000000 + "*/" + "//c\n" * 100000, False, 20, "ok"),
    ("100k regexp groups", "/" + "(a)" * K + "\\100000/u", False, 20, "ok"),
    ("100k duplicate named groups in alternatives", "/" + "|".join("(?<n>a)" for _ in range(K)) + "/", False, 20, "ok"),
    ("100k distinct named groups", "/" + "".join("(?<n%d>a)" % i for i in range(K)) + "\\k<n99999>/", False, 20, "ok"),
    ("100k-term v-flag class", "/[" + "a-z&&" * 0 + "\\q{ab}" * K + "]/v", False, 20, "ok"),
    ("100k {n,m} quantifiers with huge numbers", "/" + "a{99999999999999999999,99999999999999999999}" * 10000 + "/", False, 20, "ok"),
]


def main():
    tool, work = sys.argv[1:3]
    os.makedirs(work, exist_ok=True)
    stack_kb = int(os.environ.get("JS_STACK_KB", "1024"))
    failed = False
    for name, src, module, limit, expect in CASES:
        path = os.path.join(work, re.sub(r"[^a-z0-9]+", "_", name.lower())[:40] + ".js")
        with open(path, "w") as f:
            f.write(src)
        t = time.time()
        args = [tool, "stat"] + (["-m"] if module else []) + [path]
        r = subprocess.run(["bash", "-c", 'ulimit -s %d && exec "$0" "$@"' % stack_kb] + args,
                           capture_output=True, text=True)
        secs = time.time() - t
        out = r.stdout.strip()
        problems = []
        if r.returncode != 0:
            problems.append("exit %d: %s" % (r.returncode, r.stderr.strip()[-400:]))
        else:
            first = out.splitlines()[0] if out else ""
            got = "ok" if first == "ok" else "deep" if "too deeply nested" in first else "error"
            if got != expect:
                problems.append("expected %s, got: %s" % (expect, first))
            if secs > limit:
                problems.append("%.1fs > %ds" % (secs, limit))
            m = re.search(r"peak-blocks (\d+)", out)
            if not m or int(m.group(1)) > MAX_BLOCKS:
                problems.append("peak blocks: %s" % (m.group(1) if m else "?"))
        print("%-4s %-50s %5.1fs  %s" % ("FAIL" if problems else "ok", name, secs, out.replace("\n", "  ")))
        for p in problems:
            print("     " + p)
        failed = failed or bool(problems)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
