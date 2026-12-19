#!/usr/bin/env python3
# Compares `browsertest suite` (the QEMU serial log) against curl on the
# host. For every URL the browser loaded, curl fetches the same thing from
# tools/browser_test/server.py (127.0.0.1 here, 10.0.2.2 from the guest)
# and the expected line is built the way the browser builds its `check`
# reply: status, redirects, header block bytes, decoded body bytes, body
# bytes as sent (content coding still on), SHA-256 of the final header
# block, SHA-256 of the decoded body. Cases that must fail list the
# browser's error name; curl's exit code is shown next to it.
#
# Every page loaded also has a `dom` line: the browser parsed the body
# into a DOM in QEMU, and tools/html_test/html_host_test (the same parser,
# built for the host) parses curl's copy of it; node count, quirks mode,
# dump size and the dump's SHA-256 must match.
#
# And a `js` line: the page's inline scripts parsed by the JavaScript
# front end, against tools/js_test/js_host_test scripts on curl's copy -
# script, external and ok counts, AST dump size and SHA-256 must match.
#
# And a `style` line: the browser styled the DOM (UA sheets, <style>,
# <link> and @import fetched over HTTP) at its window's size, and
# tools/css_test/css_host_test styles the same page at that size, its
# sheets read from the files the server sends. Element, distinct-style and
# rule counts, dump size and the dump's SHA-256 must match.
#
# And, for HTML, a `layout` line (the geometry dump's size and SHA-256,
# against tools/layout_test/layout_host_test geom at the browser's
# viewport) and a `render` line (the whole document painted, against
# layout_host_test render); anything else must answer "none". The clicks on
# /html/links.html must go where CLICKS says.
#
# And a `jsrun` line: "off" for pages loaded without scripts (all but
# /dompages/); for /dompages/ the scripts ran in QEMU (inline, external,
# modules fetched over HTTP) and tools/dom_test/dom_host_test runs them on
# the served files - counts, size and SHA-256 of the document after them
# must match. Those pages' other lines aren't compared (the host tools
# parse without scripts).
#
# usage: check.py <serial log> <build/tls_test dir> [html_host_test] [css_host_test] [layout_host_test]
#                 [js_host_test] [dom_host_test]
import hashlib
import os
import re
import subprocess
import sys
import tempfile

log, certs = sys.argv[1], sys.argv[2]
HTML_HOST_TEST = sys.argv[3] if len(sys.argv) > 3 else "build/tools/html_host_test"
CSS_HOST_TEST = sys.argv[4] if len(sys.argv) > 4 else "build/tools/css_host_test"
LAYOUT_HOST_TEST = sys.argv[5] if len(sys.argv) > 5 else "build/tools/layout_host_test"
JS_HOST_TEST = sys.argv[6] if len(sys.argv) > 6 else "build/tools/js_host_test"
DOM_HOST_TEST = sys.argv[7] if len(sys.argv) > 7 else "build/tools/dom_host_test"
HERE = os.path.dirname(os.path.abspath(__file__))
# Where server.py serves each page from, so its relative sheets resolve.
SERVED = {"/html/": os.path.join(HERE, "pages"), "/csspages/": os.path.join(HERE, "..", "css_test", "pages"),
          "/layoutpages/": os.path.join(HERE, "..", "layout_test", "pages"),
          "/paintpages/": os.path.join(HERE, "..", "layout_test", "paint"),
          "/dompages/": os.path.join(HERE, "..", "dom_test", "pages")}
CA = os.path.join(certs, "root_ec.crt")

CLICKS = {
    "block": ("http://10.0.2.2:8100/plain", "http://10.0.2.2:8100/plain"),
    "relative": ("http://10.0.2.2:8100/html/doc.html", "http://10.0.2.2:8100/html/doc.html"),
    "javascript": ("none", None),
    "fragment": ("none", None),
    "after-fragment": ("none", None),
}

MUST_FAIL = {
    "http://10.0.2.2:8100/loop": "redirects",
    "http://10.0.2.2:8100/truncated": "truncated",
    "http://10.0.2.2:8100/badchunk": "protocol",
    "http://10.0.2.2:8100/badlength": "protocol",
    "http://10.0.2.2:8100/stall": "stopped",
    "http://10.0.2.2:8199/": "connect",
    "http://no-such-host.invalid/": "dns",
    "https://10.0.2.2:8444/plain": "cert",
    "ftp://10.0.2.2/": "url",
}


def curl(url, out, compressed, headers=None):
    args = ["curl", "-s", "-L", "--max-redirs", "20", "--cacert", CA, "-o", out, "-w", "%{url_effective}"]
    if compressed:
        args.append("--compressed")
    if headers:
        args += ["-D", headers]
    if url.startswith("http://10.0.2.2:8100/stall"):
        args += ["--max-time", "2"]
    r = subprocess.run(args + [url], capture_output=True)
    return r.returncode, r.stdout.decode()


def last_block(raw):
    # curl -D writes every response's header block, one after another.
    blocks, cur = [], b""
    for line in raw.splitlines(keepends=True):
        cur += line
        if line in (b"\r\n", b"\n"):
            blocks.append(cur)
            cur = b""
    finals = [b for b in blocks if not re.match(rb"HTTP/1\.\d 1\d\d", b)]
    return blocks[-1], len(finals) - 1


def expected_dom(body_path):
    out = subprocess.run([HTML_HOST_TEST, body_path], stdout=subprocess.PIPE, check=True).stdout
    dump, _, stats = out.rstrip(b"\n").rpartition(b"\n")
    m = re.match(rb"nodes (\d+) quirks (\d+)$", stats)
    dump += b"\n" if dump else b""
    return "%s %s %d %s" % (m.group(1).decode(), m.group(2).decode(), len(dump), hashlib.sha256(dump).hexdigest())


def expected_js(body_path):
    r = subprocess.run([JS_HOST_TEST, "scripts", body_path], stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True)
    c = re.search(rb"scripts (\d+) external (\d+) ok (\d+)", r.stderr)
    return "%s %s %s %d %s" % (c.group(1).decode(), c.group(2).decode(), c.group(3).decode(), len(r.stdout),
                               hashlib.sha256(r.stdout).hexdigest())


def expected_jsrun(url):
    if "/dompages/" not in url:
        return "off"
    r = subprocess.run([DOM_HOST_TEST, "jsrun", served_file(url)], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       check=True)
    c = re.search(rb"run (\d+) external (\d+) failed (\d+) errors (\d+) modules (\d+) stopped (\d+)", r.stderr)
    return "%s %d %s" % (" ".join(x.decode() for x in c.groups()), len(r.stdout), hashlib.sha256(r.stdout).hexdigest())


def served_file(url):
    path = re.sub(r"^https?://[^/]+", "", url)
    for prefix, root in SERVED.items():
        if path.startswith(prefix):
            name = os.path.join(root, *path[len(prefix):].split("/"))
            if os.path.isfile(name):
                return name
    return None


def expected_style(url, body_path, got):
    # The browser's line starts with the viewport it styled at.
    m = re.match(r"(\d+) (\d+) ", got or "")
    if not m:
        return None
    vw, vh = m.group(1), m.group(2)
    r = subprocess.run([CSS_HOST_TEST, "style", served_file(url) or body_path, vw, vh],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True)
    c = re.search(rb"elements (\d+) styles (\d+) rules (\d+)", r.stderr)
    return "%s %s %s %s %s %d %s" % (vw, vh, c.group(1).decode(), c.group(2).decode(), c.group(3).decode(),
                                     len(r.stdout), hashlib.sha256(r.stdout).hexdigest())


def expected_layout(url, body_path, head, got):
    # HTML only: Content-Type text/html or application/xhtml+xml, or none.
    m = re.search(rb"(?im)^content-type:[ \t]*([^;\r\n \t]*)", head)
    if m and m.group(1).lower() not in (b"text/html", b"application/xhtml+xml"):
        return "none", "none"
    m = re.match(r"(\d+) (\d+) ", got or "")
    if not m:
        return None, None
    vw, vh = m.group(1), m.group(2)
    page = served_file(url) or body_path
    geom = subprocess.run([LAYOUT_HOST_TEST, "geom", page, vw, vh], stdout=subprocess.PIPE, check=True).stdout
    r = subprocess.run([LAYOUT_HOST_TEST, "render", page, vw, vh], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                       check=True).stdout.decode().split()
    return "%s %s %d %s" % (vw, vh, len(geom), hashlib.sha256(geom).hexdigest()), " ".join(r[1:])


def expected(url, got_style, got_layout):
    host_url = url.replace("10.0.2.2", "127.0.0.1")
    with tempfile.TemporaryDirectory() as tmp:
        h, b, w = (os.path.join(tmp, n) for n in ("h", "b", "w"))
        code, final = curl(host_url, b, True, h)
        if code:
            return None, code, "", None, None, None, None, None
        curl(host_url, w, False)
        head, redirects = last_block(open(h, "rb").read())
        if not os.path.exists(b):
            open(b, "wb").close()
        body = open(b, "rb").read()
        wire = open(w, "rb").read() if os.path.exists(w) else b""
        dom = expected_dom(b)
        js = expected_js(b)
        style = expected_style(url, b, got_style)
        layout, render = expected_layout(url, b, head, got_layout)
    line = "%d %d %d %d %d %s %s" % (int(head.split()[1]), redirects, len(head), len(body), len(wire),
                                     hashlib.sha256(head).hexdigest(), hashlib.sha256(body).hexdigest())
    return line, 0, final.replace("127.0.0.1", "10.0.2.2"), dom, js, style, layout, render


got, finals, doms, jss, styles, layouts, renders, clicks, click_finals = {}, {}, {}, {}, {}, {}, {}, {}, {}
jsruns = {}
resized = {}  # (tag, url) -> {"style": ..., "layout": ..., "render": ...}
for raw in open(log, "rb").read().decode(errors="replace").splitlines():
    raw = re.sub(r" \[task=[^]]*\]", "", raw).strip()
    m = re.search(r"browser: (\S+) => (.*) end=0x0$", raw)
    if m:
        got[m.group(1)] = m.group(2).strip()
    m = re.search(r"browser: (\S+) final=(.*) end=0x0$", raw)
    if m:
        finals[m.group(1)] = m.group(2).strip()
    m = re.search(r"browser: (\S+) dom=(.*) end=0x0$", raw)
    if m:
        doms[m.group(1)] = m.group(2).strip()
    m = re.search(r"browser: (\S+) jsrun=(.*) end=0x0$", raw)
    if m:
        jsruns[m.group(1)] = m.group(2).strip()
        continue
    m = re.search(r"browser: (\S+) js=(.*) end=0x0$", raw)
    if m:
        jss[m.group(1)] = m.group(2).strip()
    m = re.search(r"browser: (\S+) style=(.*) end=0x0$", raw)
    if m:
        styles[m.group(1)] = m.group(2).strip()
    m = re.search(r"browser: (\S+) layout=(.*) end=0x0$", raw)
    if m:
        layouts[m.group(1)] = m.group(2).strip()
    m = re.search(r"browser: (\S+) render=(.*) end=0x0$", raw)
    if m:
        renders[m.group(1)] = m.group(2).strip()
    m = re.search(r"browser: (resized\d+) (\S+) (style|layout|render)=(.*) end=0x0$", raw)
    if m:
        resized.setdefault((m.group(1), m.group(2)), {})[m.group(3)] = m.group(4).strip()
        continue
    m = re.search(r"browser: click (\S+) => (.*) end=0x0$", raw)
    if m:
        clicks[m.group(1)] = m.group(2).strip()
    m = re.search(r"browser: click (\S+) final=(.*) end=0x0$", raw)
    if m:
        click_finals[m.group(1)] = m.group(2).strip()

failures = 0
for url, line in got.items():
    if url in MUST_FAIL:
        want = "error " + MUST_FAIL[url]
        code = curl(url.replace("10.0.2.2", "127.0.0.1"), os.devnull, True)[0] if url.startswith("http") else "-"
        ok = line == want
        print("%-4s %-45s %s (curl exit %s)" % ("ok" if ok else "FAIL", url, line, code))
    else:
        want, code, final, dom, js, style, layout, render = expected(url, styles.get(url), layouts.get(url))
        jsrun = expected_jsrun(url)
        if "/dompages/" in url:  # scripts ran: only the response and the document after them
            ok = line == want and finals.get(url) == final and jsruns.get(url) == jsrun
        else:
            ok = (line == want and finals.get(url) == final and doms.get(url) == dom and jss.get(url) == js
                  and style is not None and styles.get(url) == style
                  and layout is not None and layouts.get(url) == layout and renders.get(url) == render
                  and jsruns.get(url) == jsrun)
        print("%-4s %-45s %s  dom %s  style %s  layout %s  render %s" % (
            "ok" if ok else "FAIL", url, line[:30], (doms.get(url) or "-")[:20], (styles.get(url) or "-")[:30],
            (layouts.get(url) or "-")[:24], (renders.get(url) or "-")[:24]))
        if not ok:
            print("     want %s final=%s dom=%s js=%s style=%s layout=%s render=%s jsrun=%s" % (
                want, final, dom, js, style, layout, render, jsrun))
            print("     got  %s final=%s dom=%s js=%s style=%s layout=%s render=%s jsrun=%s" % (
                line, finals.get(url), doms.get(url), jss.get(url), styles.get(url), layouts.get(url), renders.get(url),
                jsruns.get(url)))
    failures += not ok
# After each resize the page was styled and laid out again for the new
# viewport: the host does the same at that size.
for (tag, url), lines in sorted(resized.items()):
    page = served_file(url)
    want_style = expected_style(url, page, lines.get("style"))
    head = b"Content-Type: text/html\r\n"
    want_layout, want_render = expected_layout(url, page, head, lines.get("layout"))
    ok = (want_style is not None and lines.get("style") == want_style and lines.get("layout") == want_layout
          and lines.get("render") == want_render)
    print("%-4s %s %-36s style %s  layout %s" % ("ok" if ok else "FAIL", tag, url, (lines.get("style") or "-")[:24],
                                               (lines.get("layout") or "-")[:24]))
    if not ok:
        print("     want style=%s layout=%s render=%s" % (want_style, want_layout, want_render))
        print("     got  style=%s layout=%s render=%s" % (lines.get("style"), lines.get("layout"), lines.get("render")))
    failures += not ok
if not resized:
    print("FAIL no resize lines")
    failures += 1

for name, (want, want_final) in CLICKS.items():
    ok = clicks.get(name) == want and click_finals.get(name) == want_final
    print("%-4s click %-36s %s final=%s" % ("ok" if ok else "FAIL", name, clicks.get(name), click_finals.get(name)))
    failures += not ok
print("%d loads, %d clicks, %d failures" % (len(got), len(CLICKS), failures))
sys.exit(1 if failures or not got else 0)
