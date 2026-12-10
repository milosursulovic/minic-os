#!/usr/bin/env python3
"""Downloads the official test vectors for proc/lib/crypto/ and converts
them into one line-based text format both test runners read
(proc/demo/crypto_test/runner.c - built into the host harness and into
the ring3 `cryptotest` program).

    python3 tools/crypto_test/vectors.py            # build/vectors/all.txt
    python3 tools/crypto_test/vectors.py --subset   # + proc/demo/crypto_test/vectors.h

Sources: Wycheproof (C2SP/wycheproof, testvectors_v1), NIST CAVP SHA
byte vectors, and the RFC 7748 / RFC 8439 examples. The
downloads are cached in build/vectors/ and never committed; they are test
data for measuring the hand-written code, nothing from them is linked
into the OS. --subset writes an evenly spaced sample (every RFC example
included) that the in-OS run checks.

Line format, fields separated by one space, hex bytes, '-' for empty:
    <kind> <expect> <fields...>
expect: v (must succeed with exactly this output), i (must be rejected),
a (acceptable either way). Kinds and their fields:
    hash     alg msg digest
    hmac     alg key msg tag          (tag may be truncated)
    hkdf     alg ikm salt info size okm
    gcm      key iv aad msg ct tag
    chapoly  key iv aad msg ct tag
    poly1305 key msg tag
    x25519   private public shared
    x25519it count result             (RFC 7748 5.2 iteration)
    ecdh     curve private public shared
    ecdsa    curve alg public msg der_sig
    pkcs1    alg n e msg sig
    pss      alg salt_len n e msg sig
alg is 256/384/512 (SHA-2), curve is 256/384 (P-256 / P-384).
"""

import io
import json
import os
import sys
import urllib.error
import urllib.request
import zipfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CACHE = os.path.join(ROOT, "build", "vectors")
WYCHEPROOF = "https://raw.githubusercontent.com/C2SP/wycheproof/main/testvectors_v1/"
CAVP = "https://csrc.nist.gov/CSRC/media/Projects/Cryptographic-Algorithm-Validation-Program/documents/"

WYCHEPROOF_FILES = [
    "aes_gcm_test", "chacha20_poly1305_test", "x25519_test",
    "hkdf_sha256_test", "hkdf_sha384_test", "hkdf_sha512_test",
    "hmac_sha256_test", "hmac_sha384_test", "hmac_sha512_test",
    "ecdh_secp256r1_ecpoint_test", "ecdh_secp384r1_ecpoint_test",
    "ecdsa_secp256r1_sha256_test", "ecdsa_secp256r1_sha512_test",
    "ecdsa_secp384r1_sha384_test", "ecdsa_secp384r1_sha512_test",
    "rsa_signature_2048_sha256_test", "rsa_signature_2048_sha384_test", "rsa_signature_2048_sha512_test",
    "rsa_signature_3072_sha256_test", "rsa_signature_3072_sha384_test", "rsa_signature_3072_sha512_test",
    "rsa_signature_4096_sha256_test", "rsa_signature_4096_sha384_test", "rsa_signature_4096_sha512_test",
    "rsa_pss_2048_sha256_mgf1_32_test", "rsa_pss_2048_sha384_mgf1_48_test",
    "rsa_pss_3072_sha256_mgf1_32_test", "rsa_pss_4096_sha256_mgf1_32_test",
    "rsa_pss_4096_sha384_mgf1_48_test", "rsa_pss_4096_sha512_mgf1_32_test",
    "rsa_pss_4096_sha512_mgf1_64_test",
]

EXPECT = {"valid": "v", "invalid": "i", "acceptable": "a"}
SHA = {"SHA-256": "256", "SHA-384": "384", "SHA-512": "512"}
CURVE = {"secp256r1": "256", "secp384r1": "384"}


def fetch(url, name):
    path = os.path.join(CACHE, name)
    if not os.path.exists(path):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        try:
            with urllib.request.urlopen(url) as r:
                data = r.read()
        except urllib.error.HTTPError as e:
            sys.exit("%s: HTTP %d - download it by hand into %s" % (url, e.code, path))
        with open(path, "wb") as f:
            f.write(data)
    with open(path, "rb") as f:
        return f.read()


def h(s):
    return s if s else "-"


def fixed(hexstr, size):
    """Big-endian integer hex -> exactly `size` bytes (Wycheproof private
    keys carry a sign byte or drop leading zeros). Longer values stay as
    they are so the runner rejects them."""
    v = hexstr.lstrip("0")
    if len(v) % 2:
        v = "0" + v
    return v.rjust(2 * size, "0")


def wycheproof(name):
    d = json.loads(fetch(WYCHEPROOF + name + ".json", "wycheproof/" + name + ".json"))
    out = []
    for g in d["testGroups"]:
        for t in g["tests"]:
            e = EXPECT[t["result"]]
            rfc = "RFC" in t.get("comment", "")
            line = convert(name, g, t, e)
            if line:
                out.append((line, rfc))
    return out


def convert(name, g, t, e):
    if name == "aes_gcm_test":
        return "gcm %s %s %s %s %s %s %s" % (e, t["key"], h(t["iv"]), h(t["aad"]), h(t["msg"]), h(t["ct"]), h(t["tag"]))
    if name == "chacha20_poly1305_test":
        return "chapoly %s %s %s %s %s %s %s" % (e, t["key"], h(t["iv"]), h(t["aad"]), h(t["msg"]), h(t["ct"]), h(t["tag"]))
    if name == "x25519_test":
        return "x25519 %s %s %s %s" % (e, t["private"], t["public"], t["shared"])
    if name.startswith("hkdf_"):
        alg = name[8:11]
        return "hkdf %s %s %s %s %s %d %s" % (e, alg, h(t["ikm"]), h(t["salt"]), h(t["info"]), t["size"], h(t["okm"]))
    if name.startswith("hmac_"):
        alg = name[8:11]
        return "hmac %s %s %s %s %s" % (e, alg, h(t["key"]), h(t["msg"]), h(t["tag"]))
    if name.startswith("ecdh_"):
        curve = CURVE[g["curve"]]
        size = 32 if curve == "256" else 48
        return "ecdh %s %s %s %s %s" % (e, curve, fixed(t["private"], size), h(t["public"]), h(t["shared"]))
    if name.startswith("ecdsa_"):
        curve = CURVE[g["publicKey"]["curve"]]
        return "ecdsa %s %s %s %s %s %s" % (e, curve, SHA[g["sha"]], g["publicKey"]["uncompressed"], h(t["msg"]), h(t["sig"]))
    if name.startswith("rsa_signature_"):
        pk = g["publicKey"]
        return "pkcs1 %s %s %s %s %s %s" % (e, SHA[g["sha"]], pk["modulus"], pk["publicExponent"], h(t["msg"]), h(t["sig"]))
    if name.startswith("rsa_pss_"):
        if g["mgf"] != "MGF1" or g["mgfSha"] != g["sha"]:
            return None
        pk = g["publicKey"]
        return "pss %s %s %d %s %s %s %s" % (e, SHA[g["sha"]], g["sLen"], pk["modulus"], pk["publicExponent"], h(t["msg"]), h(t["sig"]))
    raise ValueError(name)


def cavp_rsp(text):
    """Yields (section dict, record dict) from a CAVP .rsp file."""
    section = {}
    rec = {}
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            if rec:
                yield dict(section), rec
                rec = {}
            continue
        if line.startswith("["):
            if rec:
                yield dict(section), rec
                rec = {}
            k, _, v = line.strip("[]").partition("=")
            section[k.strip()] = v.strip()
            continue
        k, _, v = line.partition("=")
        if not _:
            rec[line] = ""
        else:
            rec[k.strip()] = v.strip()
    if rec:
        yield dict(section), rec


def cavp_sha():
    z = zipfile.ZipFile(io.BytesIO(fetch(CAVP + "shs/shabytetestvectors.zip", "shabytetestvectors.zip")))
    out = []
    for alg in ("256", "384", "512"):
        for kind in ("ShortMsg", "LongMsg"):
            text = z.read("shabytetestvectors/SHA%s%s.rsp" % (alg, kind)).decode()
            for _, r in cavp_rsp(text):
                if "Len" not in r:
                    continue
                msg = r["Msg"] if int(r["Len"]) else ""
                out.append(("hash v %s %s %s" % (alg, h(msg), r["MD"]), False))
    return out


def rfc_examples():
    # RFC 8439 2.5.2 (Poly1305) and RFC 7748 5.2 (X25519 iterated
    # 1 and 1000 times from k = u = 9).
    return [
        ("poly1305 v 85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b "
         "43727970746f6772617068696320466f72756d2052657365617263682047726f7570 "
         "a8061dc1305136c6c22b8baf0c0127a9", True),
        ("x25519it v 1 422c8e7a6227d7bca1350b3e2bb7279f7897b87bb6854b783c60e80311ae3079", True),
        ("x25519it v 1000 684cf59ba83309552800ef566f2f4d3c1c3887c49360e3875f2eb94d99532c51", True),
    ]


def collect():
    groups = [("rfc", rfc_examples()), ("cavp-sha", cavp_sha())]
    for name in WYCHEPROOF_FILES:
        groups.append((name, wycheproof(name)))
    return groups


def pick(items, k):
    """k evenly spaced items."""
    if len(items) <= k:
        return items
    return [items[i * len(items) // k] for i in range(k)]


def write_subset(groups, path, per_kind=6, max_line=2200):
    """Every RFC example plus per_kind evenly spaced valid, invalid and
    acceptable lines from each source (one each from the RSA files, whose
    lines are kilobytes long), lines over max_line characters left out.
    Written as one C string: no pointers, ring3 images have no
    relocations."""
    lines = []
    for name, items in groups:
        k = 1 if name.startswith("rsa_") else per_kind
        lines += [line for line, rfc in items if rfc]
        for expect in "via":
            same = [line for line, rfc in items if not rfc and line.split(" ")[1] == expect and len(line) <= max_line]
            lines += pick(same, k)
    with open(path, "w") as f:
        f.write("// Generated by tools/crypto_test/vectors.py --subset - do not edit.\n")
        f.write("// %d test vectors (Wycheproof, NIST CAVP, RFC 7748 / 8439).\n\n" % len(lines))
        f.write("static const char g_vectors[] =\n")
        for line in lines:
            f.write('    "%s\\n"\n' % line)
        f.write("    ;\n")
    return len(lines)


def main():
    groups = collect()
    os.makedirs(CACHE, exist_ok=True)
    total = 0
    with open(os.path.join(CACHE, "all.txt"), "w") as f:
        for name, items in groups:
            for line, _ in items:
                f.write(line + "\n")
            total += len(items)
    print("build/vectors/all.txt: %d vectors" % total)
    if "--subset" in sys.argv:
        n = write_subset(groups, os.path.join(ROOT, "proc", "demo", "crypto_test", "vectors.h"))
        print("proc/demo/crypto_test/vectors.h: %d vectors" % n)


if __name__ == "__main__":
    main()
