#!/usr/bin/env python3
# Test server for the browser (`browsertest suite` in QEMU, check.py on
# the host). Every response is written byte for byte here - no Date or Server
# header - so the browser in QEMU and curl on the host get identical header
# blocks and bodies, and check.py can compare their SHA-256s.
#
#   8100  http
#   8443  https, the test PKI's good chain (leaf_ec + inter_ec)
#   8444  https, an expired leaf (the browser must refuse it)
#
# usage: server.py <build/tls_test dir>
import gzip
import os
import random
import socket
import ssl
import sys
import threading
import time
import zlib

D = sys.argv[1] if len(sys.argv) > 1 else "build/tls_test"

TEXT = b"".join(b"%05d Hello from the MiniC-OS browser test server.\n" % i for i in range(100))
UTF8 = "Ћирилица и latinica: šđčćž ŠĐČĆŽ - пробни текст. Ünïcödé €\n".encode() * 30
rng = random.Random(42)
WORDS = [b"alpha", b"beta", b"gamma", b"delta", b"epsilon", b"zeta", b"eta", b"theta", b"\n"]
BIG = b" ".join(rng.choice(WORDS) for _ in range(500000))[: 3 * 1024 * 1024]
PAGES = os.path.join(os.path.dirname(os.path.abspath(__file__)), "pages")
# The CSS engine's test pages (and their sheets, under css/), served as is.
CSS_PAGES = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "css_test", "pages")
LAYOUT_PAGES = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "layout_test", "pages")
PAINT_PAGES = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "layout_test", "paint")
DOM_PAGES = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "dom_test", "pages")
DOM_TYPES = {".html": b"text/html; charset=utf-8", ".js": b"text/javascript", ".mjs": b"text/javascript",
             ".json": b"application/json"}


def generated_page():
    # A larger page for the DOM check: a long table, lists, forms and
    # misnested markup, deterministic.
    r = random.Random(7)
    rows = []
    for i in range(3000):
        cells = "".join("<td class=c%d>%s" % (j, r.choice(["x", "&amp;", "<b>b</i>", "&lt;", "\u0161"])) for j in range(4))
        rows.append("<tr id=r%d>%s" % (i, cells))
    items = "".join("<li><a href=/p/%d>item %d</a>" % (i, i) for i in range(2000))
    html = ("<!doctype html><title>generated</title><table>" + "".join(rows) + "</table><ul>" + items +
            "</ul><p>" + "<b><i><u>nested formatting " * 50 + "</p>end")
    return html.encode()


def head(status, fields):
    lines = [b"HTTP/1.1 " + status]
    lines += [k + b": " + v for k, v in fields]
    return b"\r\n".join(lines) + b"\r\n\r\n"


def fixed(status, body, ctype=b"text/plain", extra=()):
    return head(status, [(b"Content-Type", ctype), (b"Content-Length", b"%d" % len(body)), *extra,
                         (b"Connection", b"close")]) + body


def chunked(status, body, size, extra=(), ext=False):
    out = head(status, [(b"Content-Type", b"text/plain"), (b"Transfer-Encoding", b"chunked"), *extra,
                        (b"Connection", b"close")])
    for i in range(0, len(body), size):
        piece = body[i:i + size]
        out += b"%x" % len(piece) + (b";n=%d" % i if ext and i % 3 == 0 else b"") + b"\r\n" + piece + b"\r\n"
    return out + b"0\r\n" + (b"X-Trailer: done\r\n" if ext else b"") + b"\r\n"


def respond(path, host, https, conn):
    path = path.split("?", 1)[0]
    if path == "/plain":
        return fixed(b"200 OK", TEXT)
    if path == "/chunked":
        return chunked(b"200 OK", TEXT, 777, ext=True)
    if path == "/gzip":
        return fixed(b"200 OK", gzip.compress(TEXT, mtime=0), extra=[(b"Content-Encoding", b"gzip")])
    if path == "/gzip-chunked":
        return chunked(b"200 OK", gzip.compress(UTF8 + TEXT, mtime=0), 1000, extra=[(b"Content-Encoding", b"gzip")])
    if path == "/deflate":
        return fixed(b"200 OK", zlib.compress(TEXT * 3), extra=[(b"Content-Encoding", b"deflate")])
    if path == "/big":
        return chunked(b"200 OK", gzip.compress(BIG, mtime=0), 7919, extra=[(b"Content-Encoding", b"gzip")])
    if path == "/binary":
        return fixed(b"200 OK", bytes(range(256)) * 64, b"application/octet-stream")
    if path == "/utf8":
        return fixed(b"200 OK", UTF8, b"text/plain; charset=utf-8")
    if path == "/lf":
        return b"HTTP/1.1 200 OK\nContent-Length: 6\nConnection: close\n\nlf ok\n"
    if path == "/interim":
        return b"HTTP/1.1 100 Continue\r\n\r\n" + fixed(b"200 OK", b"after an interim response\n")
    if path == "/close":
        return head(b"200 OK", [(b"Content-Type", b"text/plain"), (b"Connection", b"close")]) + TEXT
    if path.startswith("/redirect/"):
        n = int(path[len("/redirect/"):])
        if n > 1:
            return fixed(b"302 Found", b"moved\n", extra=[(b"Location", b"/redirect/%d" % (n - 1))])
        # The last hop: a scheme-relative reference.
        return fixed(b"301 Moved Permanently", b"moved\n", extra=[(b"Location", b"//" + host + b"/plain")])
    if path == "/redirect-rel/a/b":
        return fixed(b"307 Temporary Redirect", b"", extra=[(b"Location", b"../../plain")])
    if path == "/notfound":
        return fixed(b"404 Not Found", b"<html><body><h1>Not Found</h1></body></html>\n", b"text/html")
    if path == "/empty":
        return head(b"204 No Content", [(b"Connection", b"close")])
    if path == "/loop":
        return fixed(b"302 Found", b"", extra=[(b"Location", b"/loop")])
    if path == "/truncated":
        return head(b"200 OK", [(b"Content-Length", b"1000"), (b"Connection", b"close")]) + TEXT[:500]
    if path == "/badchunk":
        return head(b"200 OK", [(b"Transfer-Encoding", b"chunked")]) + b"5\r\nhello\r\nzz\r\n"
    if path == "/badlength":
        return head(b"200 OK", [(b"Content-Length", b"5, 6")]) + b"hello!"
    if path == "/stall":
        conn.sendall(head(b"200 OK", [(b"Content-Length", b"100000")]) + TEXT[:1000])
        time.sleep(20)
        return b""
    if path.startswith("/html/"):
        name = path[len("/html/"):]
        if name == "gen":
            # gzip and chunked too, so the DOM check covers decoded bodies.
            return chunked(b"200 OK", gzip.compress(generated_page(), mtime=0), 4093,
                           extra=[(b"Content-Encoding", b"gzip"), (b"Content-Type", b"text/html; charset=utf-8")])
        if "/" not in name and os.path.isfile(os.path.join(PAGES, name)):
            ctype = b"text/css" if name.endswith(".css") else b"text/html; charset=utf-8"
            with open(os.path.join(PAGES, name), "rb") as f:
                return fixed(b"200 OK", f.read(), ctype)
    if path.startswith("/csspages/"):
        parts = path[len("/csspages/"):].split("/")
        name = os.path.join(CSS_PAGES, *parts)
        if all(x not in ("", ".", "..") for x in parts) and os.path.isfile(name):
            ctype = b"text/css" if name.endswith(".css") else b"text/html; charset=utf-8"
            with open(name, "rb") as f:
                return fixed(b"200 OK", f.read(), ctype)
    if path.startswith("/layoutpages/"):
        name = path[len("/layoutpages/"):]
        if "/" not in name and name.endswith(".html") and os.path.isfile(os.path.join(LAYOUT_PAGES, name)):
            with open(os.path.join(LAYOUT_PAGES, name), "rb") as f:
                return fixed(b"200 OK", f.read(), b"text/html; charset=utf-8")
        # The pages' images (layout_test/pages/img/).
        image_types = {".png": b"image/png", ".jpg": b"image/jpeg", ".gif": b"image/gif"}
        parts = name.split("/")
        ext = os.path.splitext(name)[1]
        if len(parts) == 2 and parts[0] == "img" and parts[1] not in ("", ".", "..") and ext in image_types \
                and os.path.isfile(os.path.join(LAYOUT_PAGES, "img", parts[1])):
            with open(os.path.join(LAYOUT_PAGES, "img", parts[1]), "rb") as f:
                return fixed(b"200 OK", f.read(), image_types[ext])
    if path.startswith("/paintpages/"):
        name = path[len("/paintpages/"):]
        if "/" not in name and name.endswith(".html") and os.path.isfile(os.path.join(PAINT_PAGES, name)):
            with open(os.path.join(PAINT_PAGES, name), "rb") as f:
                return fixed(b"200 OK", f.read(), b"text/html; charset=utf-8")
    if path.startswith("/dompages/"):
        # tools/dom_test/pages: the pages whose scripts run, their scripts and modules
        parts = path[len("/dompages/"):].split("/")
        name = os.path.join(DOM_PAGES, *parts)
        ext = os.path.splitext(name)[1]
        if all(x not in ("", ".", "..") for x in parts) and ext in DOM_TYPES and os.path.isfile(name):
            with open(name, "rb") as f:
                return fixed(b"200 OK", f.read(), DOM_TYPES[ext])
    if path == "/to-http" and https:
        name = host.split(b":")[0]
        return fixed(b"302 Found", b"", extra=[(b"Location", b"http://" + name + b":8100/plain")])
    return fixed(b"404 Not Found", b"no such test\n")


def handle(conn, context):
    https = context is not None
    try:
        conn.settimeout(30)
        if https:
            conn = context.wrap_socket(conn, server_side=True)
        data = b""
        while b"\r\n\r\n" not in data and len(data) < 65536:
            piece = conn.recv(4096)
            if not piece:
                return
            data += piece
        request_line, *fields = data.split(b"\r\n\r\n")[0].split(b"\r\n")
        path = request_line.split(b" ")[1].decode()
        host = b""
        for f in fields:
            if f.lower().startswith(b"host:"):
                host = f[5:].strip()
        reply = respond(path, host, https, conn)
        if reply:
            conn.sendall(reply)
        if https:
            try:
                conn.unwrap()
            except (ssl.SSLError, OSError):
                pass
    except (OSError, ssl.SSLError, IndexError, ValueError):
        pass
    finally:
        conn.close()


def serve(port, context):
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("0.0.0.0", port))
    s.listen(16)
    while True:
        conn, _ = s.accept()
        threading.Thread(target=handle, args=(conn, context), daemon=True).start()


def tls(chain, key):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(f"{D}/{chain}", f"{D}/{key}")
    return ctx


threads = [
    threading.Thread(target=serve, args=(8100, None), daemon=True),
    threading.Thread(target=serve, args=(8443, tls("good_ec.pem", "leaf_ec.key")), daemon=True),
    threading.Thread(target=serve, args=(8444, tls("expired.pem", "leaf_expired.key")), daemon=True),
]
for t in threads:
    t.start()
print("browser test server on 8100, 8443, 8444", flush=True)
for t in threads:
    t.join()
