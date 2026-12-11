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
# usage: check.py <serial log> <build/tls_test dir>
import hashlib
import os
import re
import subprocess
import sys
import tempfile

log, certs = sys.argv[1], sys.argv[2]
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


def expected(url):
    host_url = url.replace("10.0.2.2", "127.0.0.1")
    with tempfile.TemporaryDirectory() as tmp:
        h, b, w = (os.path.join(tmp, n) for n in ("h", "b", "w"))
        code, final = curl(host_url, b, True, h)
        if code:
            return None, code, ""
        curl(host_url, w, False)
        head, redirects = last_block(open(h, "rb").read())
        body = open(b, "rb").read() if os.path.exists(b) else b""
        wire = open(w, "rb").read() if os.path.exists(w) else b""
    line = "%d %d %d %d %d %s %s" % (int(head.split()[1]), redirects, len(head), len(body), len(wire),
                                     hashlib.sha256(head).hexdigest(), hashlib.sha256(body).hexdigest())
    return line, 0, final.replace("127.0.0.1", "10.0.2.2")


got, finals = {}, {}
for raw in open(log, "rb").read().decode(errors="replace").splitlines():
    raw = re.sub(r" \[task=[^]]*\]", "", raw).strip()
    m = re.search(r"browser: (\S+) => (.*) end=0x0$", raw)
    if m:
        got[m.group(1)] = m.group(2).strip()
    m = re.search(r"browser: (\S+) final=(.*) end=0x0$", raw)
    if m:
        finals[m.group(1)] = m.group(2).strip()

failures = 0
for url, line in got.items():
    if url in MUST_FAIL:
        want = "error " + MUST_FAIL[url]
        code = curl(url.replace("10.0.2.2", "127.0.0.1"), os.devnull, True)[0] if url.startswith("http") else "-"
        ok = line == want
        print("%-4s %-45s %s (curl exit %s)" % ("ok" if ok else "FAIL", url, line, code))
    else:
        want, code, final = expected(url)
        ok = line == want and finals.get(url) == final
        print("%-4s %-45s %s" % ("ok" if ok else "FAIL", url, line[:60]))
        if not ok:
            print("     want %s final=%s" % (want, final))
            print("     got  %s final=%s" % (line, finals.get(url)))
    failures += not ok
print("%d loads, %d failures" % (len(got), failures))
sys.exit(1 if failures or not got else 0)
