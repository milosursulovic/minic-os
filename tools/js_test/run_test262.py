#!/usr/bin/env python3
# Runs the browser's JavaScript parser (js_host_test batch) over test262's
# parse-relevant expectations: a test must parse in every mode it runs in
# (sloppy and strict unless flagged onlyStrict / noStrict / raw / module),
# and a test whose negative phase is `parse` must fail in each of them.
# Tests of syntax proposals the engine doesn't implement are skipped.
#
#   run_test262.py <js_host_test> <test262 dir> [--min PCT] [-v] [--filter SUBSTR]
#
# Prints the pass rate per top-level directory (two levels under
# language/ and built-ins/) and fails below --min percent overall.
import os, re, subprocess, sys, collections

SKIP_FEATURES = {'decorators', 'source-phase-imports', 'source-phase-imports-module-source', 'import-defer'}


def meta(src):
    m = re.search(r'/\*---(.*?)---\*/', src, re.S)
    return m.group(1) if m else ''


def listfield(md, name):
    m = re.search(name + r':\s*\[(.*?)\]', md, re.S)
    if m:
        return [x.strip() for x in m.group(1).split(',') if x.strip()]
    m = re.search(name + r':\s*\n((?:\s+-.*\n?)+)', md)
    if m:
        return [x.strip()[1:].strip() for x in m.group(1).splitlines() if x.strip().startswith('-')]
    return []


def main():
    args = sys.argv[1:]
    verbose = '-v' in args
    minpct = None
    filt = None
    if '--min' in args:
        minpct = float(args[args.index('--min') + 1])
    if '--filter' in args:
        filt = args[args.index('--filter') + 1]
    exe, root = [a for a in args if not a.startswith('-') and a != (str(minpct) if minpct is not None else None) and a != filt][:2]
    jobs = []  # (category, path, mode, expect_ok, run_path)
    skipped = 0
    for d, _, fs in os.walk(os.path.join(root, 'test')):
        for f in sorted(fs):
            if not f.endswith('.js') or '_FIXTURE' in f:
                continue
            path = os.path.join(d, f)
            rel = os.path.relpath(path, os.path.join(root, 'test'))
            if filt and filt not in rel:
                continue
            src = open(path, encoding='utf-8', errors='surrogateescape').read()
            md = meta(src)
            if set(listfield(md, 'features')) & SKIP_FEATURES:
                skipped += 1
                continue
            flags = set(listfield(md, 'flags'))
            neg = bool(re.search(r'phase:\s*parse', md))
            parts = rel.split(os.sep)
            cat = '/'.join(parts[:2]) if parts[0] in ('language', 'built-ins', 'annexB') else parts[0]
            if 'module' in flags:
                modes = ['m']
            elif 'raw' in flags or 'noStrict' in flags:
                modes = ['s']
            elif 'onlyStrict' in flags:
                modes = ['S']
            else:
                modes = ['s', 'S']
            for mode in modes:
                jobs.append((cat, rel, mode, not neg, path))
    proc = subprocess.run([exe, 'batch'], input=''.join('%s %s\n' % (j[2], j[4]) for j in jobs),
                          capture_output=True, text=True)
    out = proc.stdout.splitlines()
    if len(out) != len(jobs):
        print('harness output has %d lines for %d jobs' % (len(out), len(jobs)))
        print(proc.stderr[-3000:])
        sys.exit(1)
    per = collections.defaultdict(lambda: [0, 0])
    fails = []
    for job, res in zip(jobs, out):
        ok = res == 'ok'
        good = ok == job[3]
        per[job[0]][0] += good
        per[job[0]][1] += 1
        if not good:
            fails.append((job, res))
    tp = sum(v[0] for v in per.values())
    tt = sum(v[1] for v in per.values())
    for k in sorted(per):
        v = per[k]
        if v[0] != v[1] or verbose:
            print('%-50s %6d/%-6d %.2f%%' % (k, v[0], v[1], 100.0 * v[0] / v[1]))
    if verbose:
        for job, res in fails:
            print('FAIL %s [%s] expected %s: %s' % (job[1], job[2], 'ok' if job[3] else 'error', res))
    pct = 100.0 * tp / tt if tt else 0
    print('test262 parse: %d/%d = %.2f%% (%d skipped: unimplemented proposals)' % (tp, tt, pct, skipped))
    if minpct is not None and pct < minpct:
        sys.exit(1)


main()
