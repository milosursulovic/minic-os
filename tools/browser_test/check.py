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
# And a `style` line: the browser styled the DOM (UA sheets, <style>,
# <link> and @import fetched over HTTP) at its window's size, and
# tools/css_test/css_host_test styles the same page at that size, its
# sheets read from the files the server sends. Element, distinct-style and
# rule counts, dump size and the dump's SHA-256 must match.
#
# usage: check.py <serial log> <build/tls_test dir> [html_host_test] [css_host_test]
import hashlib
import os
import re
import subprocess
import sys
import tempfile

log, certs = sys.argv[1], sys.argv[2]
HTML_HOST_TEST = sys.argv[3] if len(sys.argv) > 3 else "build/tools/html_host_test"
CSS_HOST_TEST = sys.argv[4] if len(sys.argv) > 4 else "build/tools/css_host_test"
HERE = os.path.dirname(os.path.abspath(__file__))
# Where server.py serves each page from, so its relative sheets resolve.
SERVED = {"/html/": os.path.join(HERE, "pages"), "/csspages/": os.path.join(HERE, "..", "css_test", "pages")}
CA = os.path.join(certs, "root_ec.crt")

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


def expected(url, got_style):
    host_url = url.replace("10.0.2.2", "127.0.0.1")
    with tempfile.TemporaryDirectory() as tmp:
        h, b, w = (os.path.join(tmp, n) for n in ("h", "b", "w"))
        code, final = curl(host_url, b, True, h)
        if code:
            return None, code, "", None, None
        curl(host_url, w, False)
        head, redirects = last_block(open(h, "rb").read())
        if not os.path.exists(b):
            open(b, "wb").close()
        body = open(b, "rb").read()
        wire = open(w, "rb").read() if os.path.exists(w) else b""
        dom = expected_dom(b)
        style = expected_style(url, b, got_style)
    line = "%d %d %d %d %d %s %s" % (int(head.split()[1]), redirects, len(head), len(body), len(wire),
                                     hashlib.sha256(head).hexdigest(), hashlib.sha256(body).hexdigest())
    return line, 0, final.replace("127.0.0.1", "10.0.2.2"), dom, style


got, finals, doms, styles = {}, {}, {}, {}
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
    m = re.search(r"browser: (\S+) style=(.*) end=0x0$", raw)
    if m:
        styles[m.group(1)] = m.group(2).strip()

failures = 0
for url, line in got.items():
    if url in MUST_FAIL:
        want = "error " + MUST_FAIL[url]
        code = curl(url.replace("10.0.2.2", "127.0.0.1"), os.devnull, True)[0] if url.startswith("http") else "-"
        ok = line == want
        print("%-4s %-45s %s (curl exit %s)" % ("ok" if ok else "FAIL", url, line, code))
    else:
        want, code, final, dom, style = expected(url, styles.get(url))
        ok = (line == want and finals.get(url) == final and doms.get(url) == dom
              and style is not None and styles.get(url) == style)
        print("%-4s %-45s %s  dom %s  style %s" % ("ok" if ok else "FAIL", url, line[:30], (doms.get(url) or "-")[:20],
                                                (styles.get(url) or "-")[:30]))
        if not ok:
            print("     want %s final=%s dom=%s style=%s" % (want, final, dom, style))
            print("     got  %s final=%s dom=%s style=%s" % (line, finals.get(url), doms.get(url), styles.get(url)))
    failures += not ok
print("%d loads, %d failures" % (len(got), failures))
sys.exit(1 if failures or not got else 0)
