#!/usr/bin/env python3
"""Runs html5lib-tests against the browser's HTML parser (host build).

  run_tests.py <html_host_test> <tokenizer dir> <tree-construction dir> [-v] [-f FILTER]

Tokenizer tests compare the token stream (parse errors are not compared;
adjacent Character tokens are merged on both sides). Tree-construction
tests compare the html5lib tree dump. Prints the pass rate of each suite;
-v prints every failing case (with -f only those whose file or input
contains FILTER).
"""

import glob
import json
import os
import struct
import subprocess
import sys

STATES = {
    "Data state": 0,
    "RCDATA state": 1,
    "RAWTEXT state": 2,
    "Script data state": 3,
    "PLAINTEXT state": 4,
    "CDATA section state": 5,
}


def normalize_newlines(s):
    return s.replace("\r\n", "\n").replace("\r", "\n")


def unescape(s):
    # doubleEscaped: \uXXXX sequences stand for code points, lone surrogates too.
    out = []
    i = 0
    while i < len(s):
        if s.startswith("\\u", i) and i + 6 <= len(s):
            out.append(chr(int(s[i + 2:i + 6], 16)))
            i += 6
        else:
            out.append(s[i])
            i += 1
    return "".join(out)


def encode_case(header, text):
    cps = [ord(c) for c in text]
    return header.encode() + b"\n" + struct.pack("<I", len(cps)) + struct.pack("<%dI" % len(cps), *cps)


def run(binary, cases):
    data = b"".join(encode_case(h, t) for h, t in cases)
    out = subprocess.run([binary], input=data, stdout=subprocess.PIPE, check=True).stdout
    parts = out.split(b"\n\x01\n")
    return [p.decode("utf-8", "surrogatepass") for p in parts[:len(cases)]]


def merge_chars(tokens):
    out = []
    for t in tokens:
        if t[0] == "Character" and out and out[-1][0] == "Character":
            out[-1] = ["Character", out[-1][1] + t[1]]
        else:
            out.append(list(t))
    return out


def tokenizer_cases(path):
    cases = []
    for f in sorted(glob.glob(os.path.join(path, "*.test"))):
        with open(f, encoding="utf-8") as fh:
            doc = json.load(fh)
        for i, test in enumerate(doc.get("tests", [])):
            inp = test["input"]
            expected = test["output"]
            if test.get("doubleEscaped"):
                inp = unescape(inp)
                expected = [[unescape(x) if isinstance(x, str) else x for x in t] for t in expected]
                for t in expected:
                    if t[0] == "StartTag":
                        t[2] = {unescape(k): unescape(v) for k, v in t[2].items()}
            inp = normalize_newlines(inp)
            last = test.get("lastStartTag", "-")
            for state in test.get("initialStates", ["Data state"]):
                cases.append({
                    "file": os.path.basename(f),
                    "desc": test.get("description", str(i)),
                    "input": inp,
                    "header": "T %d %s" % (STATES[state], last),
                    "expected": merge_chars(expected),
                    "state": state,
                })
    return cases


def parse_dat(f):
    tests = []
    with open(f, encoding="utf-8", newline="") as fh:
        lines = fh.read().split("\n")
    cur = None
    section = None
    for line in lines:
        if line == "#data" and (cur is None or section == "document"):
            if cur is not None:
                tests.append(cur)
            cur = {"data": [], "document": [], "fragment": None, "script": None}
            section = "data"
            continue
        if line.startswith("#") and section != "data" or line in ("#errors", "#new-errors"):
            name = line[1:]
            if name in ("errors", "new-errors"):
                section = "errors"
            elif name == "document-fragment":
                section = "fragment"
            elif name == "script-on":
                cur["script"] = True
                section = "flag"
            elif name == "script-off":
                cur["script"] = False
                section = "flag"
            elif name == "document":
                section = "document"
            else:
                if section == "document":
                    cur["document"].append(line)
                continue
            continue
        if section == "data":
            cur["data"].append(line)
        elif section == "fragment":
            cur["fragment"] = line.strip()
        elif section == "document":
            cur["document"].append(line)
    if cur is not None:
        tests.append(cur)
    return tests


def tree_cases(path):
    cases = []
    for f in sorted(glob.glob(os.path.join(path, "*.dat"))):
        for i, t in enumerate(parse_dat(f)):
            data = normalize_newlines("\n".join(t["data"]))
            doc = t["document"]
            while doc and doc[-1] == "":
                doc.pop()
            ns, ctx = "html", "-"
            if t["fragment"]:
                parts = t["fragment"].split(" ")
                if len(parts) == 2:
                    ns, ctx = parts
                else:
                    ctx = parts[0]
            scripting = 1 if t["script"] else 0
            cases.append({
                "file": os.path.basename(f),
                "desc": "#%d" % i,
                "input": data,
                "header": "D %d %s %s" % (scripting, ns, ctx),
                "expected": "\n".join(doc),
                "fragment": t["fragment"],
            })
    return cases


def main():
    args = sys.argv[1:]
    verbose = "-v" in args
    filt = None
    if "-f" in args:
        filt = args[args.index("-f") + 1]
        args.remove("-f")
        args.remove(filt)
    args = [a for a in args if a != "-v"]
    binary, tok_dir, tree_dir = args

    def show(c, got):
        if not verbose:
            return
        if filt and filt not in c["file"] and filt not in c["input"]:
            return
        print("FAIL %s %s %s" % (c["file"], c["desc"], c.get("state", c.get("fragment") or "")))
        print("  input:    %r" % c["input"])
        print("  expected:\n%s" % c["expected"] if isinstance(c["expected"], str) else "  expected: %r" % c["expected"])
        print("  got:\n%s" % got if isinstance(got, str) else "  got:      %r" % got)

    tok = tokenizer_cases(tok_dir)
    results = run(binary, [(c["header"], c["input"]) for c in tok])
    passed = 0
    for c, r in zip(tok, results):
        try:
            got = merge_chars(json.loads(r))
        except ValueError:
            got = r
        if got == c["expected"]:
            passed += 1
        else:
            show(c, got)
    print("tokenizer: %d/%d passed (%.2f%%)" % (passed, len(tok), 100.0 * passed / len(tok)))
    tok_rate = passed / len(tok)

    tree = tree_cases(tree_dir)
    results = run(binary, [(c["header"], c["input"]) for c in tree])
    passed = 0
    per_file = {}
    for c, r in zip(tree, results):
        got = r.rstrip("\n")
        ok = got == c["expected"]
        stats = per_file.setdefault(c["file"], [0, 0])
        stats[1] += 1
        if ok:
            passed += 1
            stats[0] += 1
        else:
            show(c, got)
    for f, (p, n) in sorted(per_file.items()):
        if p != n:
            print("  %-36s %d/%d" % (f, p, n))
    print("tree-construction: %d/%d passed (%.2f%%)" % (passed, len(tree), 100.0 * passed / len(tree)))
    return 0 if tok_rate >= 0.9 and passed >= 0.9 * len(tree) else 1


if __name__ == "__main__":
    sys.exit(main())
