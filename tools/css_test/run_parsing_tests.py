#!/usr/bin/env python3
"""Runs css-parsing-tests (github.com/SimonSapin/css-parsing-tests, 203ce36)
against css_host_test:

  run_parsing_tests.py <css_host_test> <css-parsing-tests dir>

component_value_list.json: the tokenizer (number representations are not
compared - the tokenizer keeps only the value). The expectations predate
the current CSS Syntax 3, so they are brought up to it first: parse errors
that are not tokens (eof-in-string, eof-in-url) are dropped, the removed
match tokens (~= |= ^= $= *= ||) become their two delims, and the tests
for the removed unicode-range token are skipped. An+B.json: :nth-child()
arguments; the color_*.json files: parsing plus serialization in the
rgb()/rgba() form getComputedStyle uses, with 8-bit channels as in
Chromium (the expectations keep fractions: a channel matches within 0.5,
alpha within half a step of 1/255). lab()/lch()/oklab()/oklch()/color()
expectations stay in their own space; this browser paints in sRGB and
keeps only that, so those expectations are converted here (CSS Color 4's
sample code: parse-time clamps of L and chroma, then clipping to the sRGB
gamut, as Chromium paints) and compared within 1 per channel.
color_functions_5.json (device-cmyk, @color-profile) is reported only -
Chromium supports neither. Fails if the tokenizer or An+B pass rate is
below 100%, or either color group's below 95%.
"""
import json
import math
import os
import struct
import subprocess
import sys

TYPES = ["ident", "function", "at-keyword", "hash", "string", "bad-string", "url", "bad-url", "delim", "number",
         "percentage", "dimension", "ws", "<!--", "-->", ":", ";", ",", "[", "]", "(", ")", "{", "}", "eof"]
CLOSE = {"[": "]", "(": ")", "{": "}", "function": ")"}


def run(tool, mode, inputs):
    data = b"".join(struct.pack("<I", len(s.encode())) + s.encode() for s in inputs)
    out = subprocess.run([tool, mode], input=data, capture_output=True, check=True).stdout.decode()
    recs = out.split("\n\x1e\n")
    return [json.loads(r.replace("nan", "null").replace("inf", "1e999")) for r in recs[: len(inputs)]]


def num(v):
    return int(v) if v == int(v) and abs(v) < 1e15 else v


def tree(tokens):
    """Component values from flat tokens, in css-parsing-tests' format."""
    pos = 0

    def value(t):
        kind = TYPES[t[0]]
        s, unit, n, flags, cp = t[1], t[2], t[3], t[4], t[5]
        typ = "integer" if flags & 2 else "number"
        if kind == "ident":
            return ["ident", s]
        if kind == "at-keyword":
            return ["at-keyword", s]
        if kind == "hash":
            return ["hash", s, "id" if flags & 1 else "unrestricted"]
        if kind == "string":
            return ["string", s]
        if kind == "url":
            return ["url", s]
        if kind in ("bad-string", "bad-url"):
            return ["error", kind]
        if kind == "delim":
            return chr(cp)
        if kind == "number":
            return ["number", None, num(n), typ]
        if kind == "percentage":
            return ["percentage", None, num(n), typ]
        if kind == "dimension":
            return ["dimension", None, num(n), typ, unit]
        if kind == "ws":
            return " "
        return kind

    def block(end_kind):
        nonlocal pos
        items = []
        while pos < len(tokens):
            t = tokens[pos]
            kind = TYPES[t[0]]
            pos += 1
            if end_kind is not None and kind == end_kind:
                return items
            if kind in ("[", "(", "{"):
                items.append([kind + CLOSE[kind]] + block(CLOSE[kind]))
            elif kind == "function":
                items.append(["function", t[1]] + block(")"))
            elif kind in ("]", ")", "}"):
                items.append(["error", kind])
            else:
                items.append(value(t))
        return items

    return block(None)


def strip_repr(v):
    if isinstance(v, list):
        if v and v[0] in ("number", "percentage", "dimension") and len(v) >= 4:
            return [v[0], None, num(v[2]) if isinstance(v[2], (int, float)) else v[2]] + v[3:]
        return [strip_repr(x) for x in v]
    return v


def close(a, b):
    if isinstance(a, list) and isinstance(b, list):
        return len(a) == len(b) and all(close(x, y) for x, y in zip(a, b))
    if isinstance(a, (int, float)) and isinstance(b, (int, float)):
        return a == b or (math.isfinite(a) and abs(a - b) <= 1e-6 * max(1, abs(b)))
    return a == b


MATCH_TOKENS = {"~=", "|=", "^=", "$=", "*=", "||"}


def modernize(v):
    """An old expectation in current CSS Syntax 3 terms (see the top)."""
    if not isinstance(v, list):
        return v
    out = []
    for x in v:
        if isinstance(x, list) and len(x) == 2 and x[0] == "error" and str(x[1]).startswith("eof-in-"):
            continue
        if isinstance(x, str) and x in MATCH_TOKENS:
            out.extend([x[0], x[1]])
            continue
        out.append(modernize(x))
    return out


def has_unicode_range(v):
    return isinstance(v, list) and (v[:1] == ["unicode-range"] or any(has_unicode_range(x) for x in v))


def color_parts(s):
    if not isinstance(s, str) or not s.startswith(("rgb(", "rgba(")) or not s.endswith(")"):
        return None
    try:
        return [float(x) for x in s[s.index("(") + 1:-1].split(",")]
    except ValueError:
        return None


def color_match(want, got, slack=0.5):
    if want == got or (isinstance(want, str) and isinstance(got, str) and want.lower() == got.lower()):
        return True
    w, g = color_parts(want), color_parts(got)
    if w is None or g is None or len(w) != len(g) or want.startswith("rgba") != got.startswith("rgba"):
        return False
    if any(abs(a - b) > slack + 1e-6 for a, b in zip(w[:3], g[:3])):
        return False
    return len(w) == 3 or abs(w[3] - g[3]) <= 0.5 / 255 + 1e-6


def mat(m, v):
    return [sum(a * b for a, b in zip(row, v)) for row in m]


def signed(f):
    return lambda c: math.copysign(f(abs(c)), c)


D50_TO_D65 = [[0.9554734527042182, -0.023098536874261423, 0.0632593086610217],
              [-0.028369706963208136, 1.0099954580058226, 0.021041398966943008],
              [0.012314001688319899, -0.020507696433477912, 1.3303659366080753]]
XYZ_TO_LSRGB = [[3.2409699419045226, -1.537383177570094, -0.4986107602930034],
                [-0.9692436362808796, 1.8759675015077202, 0.04155505740717559],
                [0.05563007969699366, -0.20397695888897652, 1.0569715142428786]]
SRGB_LIN = signed(lambda a: a / 12.92 if a <= 0.04045 else ((a + 0.055) / 1.055) ** 2.4)
SPACES = {  # name: (to linear, matrix to XYZ, white point)
    "srgb": (SRGB_LIN, None, 65),
    "srgb-linear": (lambda c: c, None, 65),
    "display-p3": (SRGB_LIN, [[0.4865709486482162, 0.26566769316909306, 0.1982172852343625],
                               [0.2289745640697488, 0.6917385218365064, 0.079286914093745],
                               [0, 0.04511338185890264, 1.043944368900976]], 65),
    "a98-rgb": (signed(lambda a: a ** (563 / 256)), [[0.5766690429101305, 0.1855582379065463, 0.1882286462349947],
                                                    [0.29734497525053605, 0.6273635662554661, 0.0752914584939978],
                                                    [0.02703136138641234, 0.07068885253582723, 0.9913375368376388]], 65),
    "prophoto-rgb": (signed(lambda a: a / 16 if a <= 16 / 512 else a ** 1.8),
                     [[0.7977604896723027, 0.13518583717574031, 0.0313493495815248],
                      [0.2880711282292934, 0.7118432178101014, 0.00008565396060525902],
                      [0, 0, 0.8251046025104601]], 50),
    "rec2020": (signed(lambda a: a / 4.5 if a < 0.018053968510807 * 4.5
                       else ((a + 1.09929682680944 - 1) / 1.09929682680944) ** (1 / 0.45)),
                [[0.6369580483012914, 0.14461690358620832, 0.1688809751641721],
                 [0.2627002120112671, 0.6779980715188708, 0.05930171646986196],
                 [0, 0.028072693049087428, 1.060985057710791]], 65),
    "xyz": (lambda c: c, "xyz", 65),
    "xyz-d65": (lambda c: c, "xyz", 65),
    "xyz-d50": (lambda c: c, "xyz", 50),
}


def xyz_to_srgb8(xyz, white):
    if white == 50:
        xyz = mat(D50_TO_D65, xyz)
    return [min(max(signed(lambda a: 12.92 * a if a <= 0.0031308 else 1.055 * a ** (1 / 2.4) - 0.055)(c), 0), 1) * 255
            for c in mat(XYZ_TO_LSRGB, xyz)]


def lab_to_xyz50(L, a, b):
    e, k = 216 / 24389, 24389 / 27
    fy = (L + 16) / 116
    fx, fz = fy + a / 500, fy - b / 200
    x = fx ** 3 if fx ** 3 > e else (116 * fx - 16) / k
    y = fy ** 3 if L > k * e else L / k
    z = fz ** 3 if fz ** 3 > e else (116 * fz - 16) / k
    return [x * 0.3457 / 0.3585, y, z * (1 - 0.3457 - 0.3585) / 0.3585]


def oklab_to_srgb8(L, a, b):
    lms = [c ** 3 for c in mat([[1, 0.3963377773761749, 0.2158037573099136],
                                [1, -0.1055613458156586, -0.0638541728258133],
                                [1, -0.0894841775298119, -1.2914855480194092]], [L, a, b])]
    lin = mat([[4.0767416621, -3.3077115913, 0.2309699292],
               [-1.2684380046, 2.6097574011, -0.3413193965],
               [-0.0041960863, -0.7034186147, 1.7076147010]], lms)
    lsrgb_to_xyz = [[0.41239079926595934, 0.357584339383878, 0.1804807884018343],
                    [0.21263900587151027, 0.715168678767756, 0.07219231536073371],
                    [0.01933081871559182, 0.11919477979462598, 0.9505321522496607]]
    return xyz_to_srgb8(mat(lsrgb_to_xyz, lin), 65)


def wide_to_rgb(want):
    """An expectation in its own color space as the rgb()/rgba() text."""
    if not isinstance(want, str) or "(" not in want:
        return want
    fn, body = want[:-1].split("(", 1)
    alpha = 1.0
    if "/" in body:
        body, al = body.split("/")
        alpha = float(al)
    parts = body.split()
    v = [0.0 if x == "none" else float(x) for x in (parts[1:] if fn == "color" else parts)]
    if fn == "color":
        if parts[0] not in SPACES:
            return want
        lin, m, white = SPACES[parts[0]]
        v = [lin(c) for c in v]
        if m is None:
            to_xyz = [[0.41239079926595934, 0.357584339383878, 0.1804807884018343],
                      [0.21263900587151027, 0.715168678767756, 0.07219231536073371],
                      [0.01933081871559182, 0.11919477979462598, 0.9505321522496607]]
            rgb = xyz_to_srgb8(mat(to_xyz, v), 65)
        else:
            rgb = xyz_to_srgb8(v if m == "xyz" else mat(m, v), white)
    elif fn in ("lab", "lch"):
        L = min(max(v[0], 0), 100)
        if fn == "lch":
            C, H = max(v[1], 0), math.radians(v[2])
            v = [L, C * math.cos(H), C * math.sin(H)]
        rgb = xyz_to_srgb8(lab_to_xyz50(L, v[1], v[2]), 50)
    elif fn in ("oklab", "oklch"):
        L = min(max(v[0], 0), 1)
        if fn == "oklch":
            C, H = max(v[1], 0), math.radians(v[2])
            v = [L, C * math.cos(H), C * math.sin(H)]
        rgb = oklab_to_srgb8(L, v[1], v[2])
    else:
        return want
    nums = ", ".join("%.4f" % c for c in rgb)
    return "rgb(%s)" % nums if alpha == 1 else "rgba(%s, %g)" % (nums, alpha)


def pairs(path):
    d = json.load(open(path, encoding="utf-8"))
    return list(zip(d[0::2], d[1::2]))


def main():
    tool, root = sys.argv[1:3]
    ok = True
    # Tokenizer.
    tests = pairs(os.path.join(root, "component_value_list.json"))
    skipped = [t for t in tests if has_unicode_range(t[1])]
    tests = [(i, modernize(w)) for i, w in tests if not has_unicode_range(w)]
    got = run(tool, "tokens", [t[0] for t in tests])
    passed = 0
    for (inp, want), toks in zip(tests, got):
        mine = tree(toks)
        if close(strip_repr(mine), strip_repr(want)):
            passed += 1
        else:
            print("tokens %r:\n  want %s\n  got  %s" % (inp, json.dumps(want), json.dumps(mine)))
    print("component_value_list: %d/%d (%d unicode-range tests skipped)" % (passed, len(tests), len(skipped)))
    ok = ok and passed == len(tests)
    # An+B.
    tests = pairs(os.path.join(root, "An+B.json"))
    got = run(tool, "anb", [t[0] for t in tests])
    passed = sum(1 for (inp, want), g in zip(tests, got) if g == want)
    for (inp, want), g in zip(tests, got):
        if g != want:
            print("An+B %r: want %s got %s" % (inp, want, g))
    print("An+B: %d/%d" % (passed, len(tests)))
    ok = ok and passed == len(tests)
    # Colors.
    totals = {False: [0, 0], True: [0, 0]}  # wide gamut?: [passed, total]
    for name in sorted(os.listdir(root)):
        if not name.startswith("color_"):
            continue
        tests = pairs(os.path.join(root, name))
        got = run(tool, "color", [t[0] for t in tests])
        wide = any(x in name for x in ("lab", "lch", "function"))
        report_only = name == "color_functions_5.json"
        passed = 0
        for (inp, want), g in zip(tests, got):
            if wide:
                want = wide_to_rgb(want)
            if color_match(want, g, 1 if wide else 0.5):
                passed += 1
            elif not report_only:
                print("  %s %r: want %r got %r" % (name, inp, want, g))
        print("%s: %d/%d%s" % (name, passed, len(tests), " (reported only)" if report_only else ""))
        if not report_only:
            totals[wide][0] += passed
            totals[wide][1] += len(tests)
    for wide, label in ((False, "sRGB colors"), (True, "lab/lch/oklab/oklch/color()")):
        p, t = totals[wide]
        rate = 100.0 * p / max(t, 1)
        print("%s: %d/%d = %.2f%%" % (label, p, t, rate))
        ok = ok and rate >= 95
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
