#!/usr/bin/env python3
"""Hostile pages for the DOM bindings and script runner.

Each page is written to <dir>, run by dom_host_test ("stat", built like the
browser at -O2) on a 1MB stack (the browser's threads have 1MB), and must
finish within its time limit with peak-blocks (live html_pages_alloc
blocks) <= 64 - a process may hold 256 mappings. The stat line is checked
for what the case expects (scripts stopped by the step limit, errors).

  stress.py <dom_host_test> <dir>
"""
import os
import re
import subprocess
import sys
import time


def page(script, body=""):
    return "<!DOCTYPE html><html><body>" + body + "<script>" + script + "</script></body></html>"


CASES = [
    # name, page, seconds, expectation on the stat line (regex)
    ("infinite_loop", page("while (true) {}"), 20, r"stopped 1"),
    ("loop_then_more", page("for(;;){}") + "<script>x=1</script>", 20, r"stopped 1"),
    ("deep_recursion", page("function f() { f(); } f();"), 10, r"errors 1 .*stopped 0"),
    ("append_100k", page("var b = document.body; for (var i = 0; i < 100000; i++) b.appendChild(document.createElement('p'));"
                         "document.querySelectorAll('p:nth-child(2n+1)').length;"), 20, r"errors 0"),
    ("deep_100k_innerhtml", page("var d = document.createElement('div'); d.innerHTML = '<b>'.repeat(100000);"
                                 "document.body.appendChild(d); var s = d.innerHTML.length; d.outerHTML = d.innerHTML;"),
     20, r"errors 0"),
    ("deep_10k_append", page("var p = document.body; for (var i = 0; i < 10000; i++) p = p.appendChild(document.createElement('i'));"
                             "p.contains(document.body); document.body.contains(p);"), 20, r"errors 0"),
    ("text_10mb", page("var s = 'x'.repeat(10 << 20); document.body.textContent = s; var t = document.body.textContent;"
                       "document.body.innerHTML = '<p>' + s;"), 20, r"errors 0"),
    ("listeners_100k", page("var b = document.body, f = []; for (var i = 0; i < 100000; i++) { f.push(function(){});"
                            " b.addEventListener('x', f[i]); }"
                            "for (var i = 0; i < 100000; i++) b.removeEventListener('x', f[i]);"
                            "b.dispatchEvent(new Event('x'));"), 20, r"errors 0"),
    ("dispatch_recursion", page("var b = document.body; b.addEventListener('x', function () { b.dispatchEvent(new Event('x')); });"
                                "b.dispatchEvent(new Event('x'));"), 10, r"stopped 0"),
    ("script_inserts_script", page("var n = 0; function go() { n++; var s = document.createElement('script');"
                                   " s.textContent = 'go()'; document.body.appendChild(s); } go();"), 10, r"errors 1"),
    ("listener_adds_listener", page("var b = document.body; function f() { b.addEventListener('x', function () { f(); }); }"
                                    "f(); for (var i = 0; i < 200; i++) b.dispatchEvent(new Event('x'));"), 20, r"errors 0"),
    ("qsa_hostile", page("var b = document.body; for (var i = 0; i < 20000; i++) b.appendChild(document.createElement('div'));"
                         "for (var i = 0; i < 20; i++) document.querySelectorAll(':has(:has(:has(*))) :is(div div div div)');"),
     20, r"errors 0"),
    ("wrappers_200k", page("var a = []; var b = document.body; for (var i = 0; i < 200000; i++) a.push(document.createTextNode('t'));"
                           "for (var i = 0; i < 200000; i++) b.appendChild(a[i]); b.childNodes.length;"), 30, r"errors 0"),
    ("attrs_100k", page("var d = document.body; for (var i = 0; i < 100000; i++) d.setAttribute('a' + i, i);"
                        "for (var i = 0; i < 100000; i++) d.removeAttribute('a' + i);"), 60, r"errors 0"),
    ("scripts_10k", "".join("<script>var x%d = %d;</script>" % (i, i) for i in range(10000)), 30, r"run 10000 .*errors 0"),
    ("parser_scripts_mutate", page("", "<div id=a>") + "<script>document.body.innerHTML = '';</script>" +
     "<p>after<script>document.body.appendChild(document.createElement('b'))</script><table><tr><td>x<script>"
     "document.querySelector('table') && document.querySelector('table').remove()</script></td></tr></table>",
     10, r"errors 0"),
    ("remove_parser_parent", "<div id=d><script>document.getElementById('d').remove()</script><p>orphan</p>" * 1000,
     20, r"errors 0"),
    ("clone_deep_100k", page("var d = document.createElement('div'); d.innerHTML = '<i>'.repeat(100000);"
                             "var c = d.cloneNode(true); document.body.appendChild(c);"), 20, r"errors 0"),
    ("normalize_100k", page("var d = document.body; for (var i = 0; i < 100000; i++) d.appendChild(document.createTextNode(i % 3 ? 'x' : ''));"
                            "d.normalize();"), 20, r"errors 0"),
    ("microtask_flood", page("function f() { Promise.resolve().then(f); } f();"), 20, r"stopped 1"),
    ("modules_cycle", page("") + "<script type=module>import './cycle_a.mjs';</script>", 10, r"modules 1"),
    ("many_modules", "".join("<script type=module>export const x%d = %d;</script>" % (i, i) for i in range(3000)),
     30, r"errors 0 modules 3000"),
    ("garbage_events", page("for (var i = 0; i < 300000; i++) new Event('x');"), 20, r"errors 0"),
]

EXTRA = {
    "cycle_a.mjs": "import './cycle_b.mjs'; export const a = 1;",
    "cycle_b.mjs": "import './cycle_a.mjs'; export const b = 2;",
}


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    tool, d = sys.argv[1], sys.argv[2]
    os.makedirs(d, exist_ok=True)
    for n, text in EXTRA.items():
        with open(os.path.join(d, n), "w") as f:
            f.write(text)
    bad = 0
    for name, text, limit, expect in CASES:
        path = os.path.join(d, name + ".html")
        with open(path, "w") as f:
            f.write(text)
        t = time.time()
        try:
            r = subprocess.run(["bash", "-c", 'ulimit -s 1024; exec "$0" stat "$1"', tool, path],
                               capture_output=True, timeout=limit * 4)
            out = r.stdout.decode(errors="replace").strip()
            rc = r.returncode
        except subprocess.TimeoutExpired:
            out, rc = "killed at 4x the limit", -1
        dt = time.time() - t
        m = re.search(r"peak-blocks (\d+)", out)
        peak = int(m.group(1)) if m else -1
        ok = rc == 0 and dt <= limit and 0 <= peak <= 64 and re.search(expect, out)
        if not ok:
            bad += 1
        print(f"{'ok  ' if ok else 'FAIL'} {name:24s} {dt:6.2f}s  {out}" + ("" if rc == 0 else f"  rc {rc}"))
    print(f"{len(CASES) - bad}/{len(CASES)} ok")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
