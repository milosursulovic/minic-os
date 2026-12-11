#!/usr/bin/env python3
# Compressed samples for the host test of proc/lib/inflate/gzip.c
# (tools/http_test/http_host_test.c): every file is <name>.orig plus the
# same bytes as Python's gzip / zlib made them, in build/http_test/.
#
# usage: make_vectors.py <out dir>
import gzip
import os
import random
import sys
import zlib

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
rng = random.Random(1234)

samples = {
    "empty": b"",
    "hello": b"Hello, MiniC-OS!\n",
    "prose": b"".join(b"line %d: the quick brown fox jumps over the lazy dog\n" % i for i in range(3000)),
    "noise": bytes(rng.getrandbits(8) for _ in range(70000)),
}

for name, data in samples.items():
    with open(os.path.join(out, name + ".orig"), "wb") as f:
        f.write(data)
    with open(os.path.join(out, name + ".gz"), "wb") as f:
        f.write(gzip.compress(data, compresslevel=9, mtime=0))
    with open(os.path.join(out, name + ".zlib"), "wb") as f:
        f.write(zlib.compress(data, 6))
    # gzip with every optional header field: FEXTRA, FNAME, FCOMMENT, FHCRC.
    body = zlib.compressobj(9, zlib.DEFLATED, -15)
    raw = body.compress(data) + body.flush()
    header = bytearray(b"\x1f\x8b\x08\x1e\x00\x00\x00\x00\x00\x03")
    header += (4).to_bytes(2, "little") + b"XYZW"
    header += name.encode() + b".txt\x00"
    header += b"a comment\x00"
    header += (zlib.crc32(bytes(header)) & 0xFFFF).to_bytes(2, "little")
    trailer = (zlib.crc32(data) & 0xFFFFFFFF).to_bytes(4, "little") + (len(data) & 0xFFFFFFFF).to_bytes(4, "little")
    with open(os.path.join(out, name + ".gzfull"), "wb") as f:
        f.write(bytes(header) + raw + trailer)
