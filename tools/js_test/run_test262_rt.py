#!/usr/bin/env python3
# Runs test262 through the browser's JavaScript engine (js_host_test
# runbatch): each test is the harness (assert.js, sta.js and its includes)
# plus the test, run as one script in a fresh realm, in every mode it runs in
# (sloppy and strict unless flagged onlyStrict / noStrict / raw). A negative
# test must throw its error type (an early error is a SyntaxError thrown
# before anything runs). An async test also gets doneprintHandle.js and passes
# once it prints Test262:AsyncTestComplete (after the job queue drained).
# A module test (mode m / M) runs the harness as a script, then the test
# file as a module. Tests of features listed in SKIP_FEATURES are skipped.
#
#   run_test262_rt.py <js_host_test> <test262 dir> [--filter SUBSTR] [-j N]
#                     [--steps N] [--fails FILE] [--min PCT] [-v]
#
# Prints the pass rate per category (two levels under language/ and
# built-ins/), the overall rate, and writes every failure with its result
# line to --fails.
import os, re, subprocess, sys, collections, threading, queue, selectors, time

# not implemented yet (B7b runs ES5 + ES2015 built-ins as they come)
SKIP_FEATURES = {
    'decorators', 'source-phase-imports', 'source-phase-imports-module-source', 'import-defer',
    'Atomics', 'SharedArrayBuffer', 'Temporal', 'ShadowRealm', 'FinalizationRegistry', 'WeakRef',
    'cross-realm', 'IsHTMLDDA', 'host-gc-required', 'Atomics.waitAsync', 'Intl.Locale',
    'caller',  # an implementation extension (Function.prototype.caller throws here, as the spec says)
    'legacy-regexp',  # RegExp.$1 and friends: a proposal, never in any engine's standard surface here
}
TIMEOUT = 60.0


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


def collect(root, filt):
    jobs = []  # (cat, rel, mode, files, neg_type)
    skipped = 0
    tdir = os.path.join(root, 'test')
    harness = os.path.join(root, 'harness')
    for d, _, fs in os.walk(tdir):
        rel_d = os.path.relpath(d, tdir)
        if rel_d.split(os.sep)[0] in ('intl402', 'staging'):
            continue
        for f in sorted(fs):
            if not f.endswith('.js') or '_FIXTURE' in f:
                continue
            path = os.path.join(d, f)
            rel = os.path.relpath(path, tdir)
            if filt and filt not in rel:
                continue
            src = open(path, encoding='utf-8', errors='surrogateescape').read()
            md = meta(src)
            flags = set(listfield(md, 'flags'))
            if set(listfield(md, 'features')) & SKIP_FEATURES:
                skipped += 1
                continue
            neg = None
            m = re.search(r'negative:\s*\n\s*phase:\s*(\w+)\s*\n\s*type:\s*(\w+)', md)
            if not m:
                m2 = re.search(r'negative:\s*\n\s*type:\s*(\w+)\s*\n\s*phase:\s*(\w+)', md)
                if m2:
                    m = (None, m2.group(2), m2.group(1))
            if m:
                neg = m[2] if isinstance(m, tuple) else m.group(2)
            files = []
            if 'raw' not in flags:
                files = [os.path.join(harness, 'assert.js'), os.path.join(harness, 'sta.js')]
                files += [os.path.join(harness, i) for i in listfield(md, 'includes')]
                if 'async' in flags:
                    files.insert(2, os.path.join(harness, 'doneprintHandle.js'))
            files.append(path)
            parts = rel.split(os.sep)
            cat = '/'.join(parts[:min(3, len(parts) - 1)]) if parts[0] in ('language', 'built-ins', 'annexB') else parts[0]
            modes = ['s', 'S']
            if 'onlyStrict' in flags:
                modes = ['S']
            elif 'noStrict' in flags or 'raw' in flags:
                modes = ['s']
            if 'async' in flags:
                modes = [m.replace('s', 'a').replace('S', 'A') for m in modes]
            if 'module' in flags:
                modes = ['M' if 'async' in flags else 'm']
            for mode in modes:
                jobs.append((cat, rel, mode, files, neg))
    return jobs, skipped


class Worker:
    def __init__(self, exe, steps):
        self.exe, self.steps = exe, steps
        self.p = None

    def start(self):
        self.p = subprocess.Popen([self.exe, 'runbatch', str(self.steps)], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, bufsize=1)
        self.sel = selectors.DefaultSelector()
        self.sel.register(self.p.stdout, selectors.EVENT_READ)

    def run(self, mode, files):
        if self.p is None:
            self.start()
        try:
            self.p.stdin.write(mode + ' ' + ' '.join(files) + '\n')
            self.p.stdin.flush()
        except BrokenPipeError:
            self.kill()
            return 'crash'
        if not self.sel.select(TIMEOUT):
            self.kill()
            return 'hang'
        line = self.p.stdout.readline()
        if not line:
            self.kill()
            return 'crash'
        return line.rstrip('\n')

    def kill(self):
        if self.p:
            try:
                self.p.kill()
                self.p.wait()
            except Exception:
                pass
        self.p = None


def judge(res, neg):
    if neg:
        return res.startswith('exc ' + neg + '|')
    return res == 'ok'


def main():
    args = sys.argv[1:]
    opt = {}
    pos = []
    i = 0
    while i < len(args):
        a = args[i]
        if a in ('--filter', '-j', '--steps', '--fails', '--min'):
            opt[a] = args[i + 1]
            i += 2
        else:
            pos.append(a)
            i += 1
    verbose = '-v' in pos
    pos = [p for p in pos if p != '-v']
    exe, root = pos[:2]
    jobs, skipped = collect(root, opt.get('--filter'))
    nj = int(opt.get('-j', os.cpu_count() or 4))
    steps = int(opt.get('--steps', 50000000))
    q = queue.Queue()
    for k, j in enumerate(jobs):
        q.put(k)
    results = [None] * len(jobs)

    def work():
        w = Worker(exe, steps)
        while True:
            try:
                k = q.get_nowait()
            except queue.Empty:
                break
            cat, rel, mode, files, neg = jobs[k]
            results[k] = w.run(mode, files)
        w.kill()

    t0 = time.time()
    ts = [threading.Thread(target=work) for _ in range(nj)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    per = collections.defaultdict(lambda: [0, 0])
    fails = []
    for (cat, rel, mode, files, neg), res in zip(jobs, results):
        ok = judge(res, neg)
        per[cat][0] += ok
        per[cat][1] += 1
        if not ok:
            fails.append('%s [%s] %s%s' % (rel, mode, res, (' (want ' + neg + ')') if neg else ''))
    total = sum(v[1] for v in per.values())
    passed = sum(v[0] for v in per.values())
    for cat in sorted(per):
        p, n = per[cat]
        print('%-50s %6d/%-6d %6.2f%%' % (cat, p, n, 100.0 * p / n))
    pct = 100.0 * passed / total if total else 100.0
    print('total %d/%d %.2f%% (%d skipped, %.0fs)' % (passed, total, pct, skipped, time.time() - t0))
    crashes = sum(1 for r in results if r in ('crash', 'hang'))
    if crashes:
        print('crashes/hangs: %d' % crashes)
    if verbose:
        for f in fails:
            print(f)
    if '--fails' in opt:
        with open(opt['--fails'], 'w') as fh:
            fh.write('\n'.join(fails) + '\n')
    if '--min' in opt and pct < float(opt['--min']):
        sys.exit(1)


if __name__ == '__main__':
    main()
