#!/usr/bin/env python3
"""Compares the browser's computed styles with a real browser's.

  compare.py <css_host_test> <pages dir> <ref dir> [--chrome <chrome.exe>] [-v]

Every <pages dir>/*.html is a test page. Its reference, <ref dir>/<page>.txt,
is the getComputedStyle() dump of headless Chrome for the same page, in the
format css_host_test prints ("viewport W H", then "<element> <name>
<property>: <value>" per element in tree order and dumped property). With
--chrome, references are (re)made: a copy of the page with a script
appended (it removes itself first, then reads every element's computed
style) is loaded with --dump-dom, and the dump read back out of the DOM.
The references are checked in, so the comparison needs no browser.

css_host_test then styles each page with Chrome's viewport, and every
(element, property) pair is compared: numbers within 0.01 (px values are
floats both sides). Pairs whose value depends on layout in Chrome (our
value holds a percentage or calc(), or is an auto margin - Chrome gives
the used value; a grid container's grid-template-rows/-columns are its
track sizes) are counted as skipped, not compared. Two rates: all
pairs, and the "set" ones - where Chrome's value differs from the root
element's, so properties nobody touched can't pad the number. Exits 1 if
either is below 95%. Chrome runs with a light color scheme (this browser's).
"""
import html
import os
import re
import shutil
import subprocess
import sys

NUM = re.compile(r"-?\d+(?:\.\d+)?(?:e[+-]?\d+)?")


def same(a, b):
    if a == b:
        return True
    na, nb = NUM.split(a), NUM.split(b)
    if na != nb:
        return False
    xa, xb = NUM.findall(a), NUM.findall(b)
    return len(xa) == len(xb) and all(abs(float(p) - float(q)) <= 0.01 for p, q in zip(xa, xb))


def parse_dump(text):
    lines = text.splitlines()
    vw, vh = (float(x) for x in lines[0].split()[1:3])
    rows = {}
    names = {}
    for line in lines[1:]:
        if not line:
            continue
        head, _, value = line.partition(": ")
        idx, name, prop = head.split(" ", 2)
        rows[(int(idx), prop)] = value
        names[int(idx)] = name
    return vw, vh, rows, names


SCRIPT = """<script>(function(){var me=document.currentScript;me.remove();
var props=%s;var out=[];
var m=document.createElement('div');m.style.cssText='position:absolute;width:100vw;height:100vh';
var els=Array.prototype.slice.call(document.getElementsByTagName('*'));
for(var i=0;i<els.length;i++){var cs=getComputedStyle(els[i]);
for(var k=0;k<props.length;k++)out.push(i+' '+els[i].localName+' '+props[k]+': '+cs.getPropertyValue(props[k]));}
document.documentElement.appendChild(m);var mc=getComputedStyle(m);
out.unshift('viewport '+parseFloat(mc.width)+' '+parseFloat(mc.height));m.remove();
var pre=document.createElement('pre');pre.id='__cssdump';pre.textContent=out.join('\\n');
document.documentElement.appendChild(pre);})();</script>"""


def win_path(p):
    return subprocess.run(["wslpath", "-m", os.path.abspath(p)], capture_output=True, text=True,
                          check=True).stdout.strip()


def make_ref(chrome, page, ref, props, work):
    name = os.path.basename(page)
    shutil.copytree(os.path.dirname(page), work, dirs_exist_ok=True)
    tmp = os.path.join(work, "__ref_" + name)
    with open(page, "rb") as f:
        data = f.read()
    with open(tmp, "wb") as f:
        f.write(data + (SCRIPT % repr(props).replace("'", '"')).encode())
    url = "file:///" + win_path(tmp)
    r = subprocess.run([chrome, "--headless=new", "--disable-gpu", "--enable-blink-features=CSSGridLanesLayout", "--window-size=800,600",
                        "--blink-settings=preferredColorScheme=1", "--dump-dom", url],
                       capture_output=True, timeout=120)
    os.remove(tmp)
    m = re.search(rb'<pre id="__cssdump">(.*?)</pre>', r.stdout, re.S)
    if not m:
        sys.exit("no dump from Chrome for %s" % page)
    with open(ref, "w", encoding="utf-8", newline="\n") as f:
        f.write(html.unescape(m.group(1).decode("utf-8")) + "\n")


def main():
    args = [a for a in sys.argv[1:] if a != "-v"]
    verbose = "-v" in sys.argv
    chrome = None
    if "--chrome" in args:
        k = args.index("--chrome")
        chrome = args[k + 1]
        del args[k:k + 2]
    tool, pages_dir, ref_dir = args
    props = subprocess.run([tool, "props"], capture_output=True, text=True, check=True).stdout.split()
    pages = sorted(p for p in os.listdir(pages_dir) if p.endswith(".html"))
    os.makedirs(ref_dir, exist_ok=True)
    total = match = skipped = set_total = set_match = 0
    for p in pages:
        page = os.path.join(pages_dir, p)
        ref = os.path.join(ref_dir, p[:-5] + ".txt")
        if chrome:
            make_ref(chrome, page, ref, props, os.path.join("build", "css_test", "refwork"))
        with open(ref, encoding="utf-8") as f:
            vw, vh, theirs, their_names = parse_dump(f.read())
        r = subprocess.run([tool, "style", page, str(vw), str(vh)], capture_output=True, text=True)
        if r.returncode != 0:
            sys.exit("css_host_test failed on %s: %s" % (page, r.stderr))
        _, _, ours, our_names = parse_dump(r.stdout)
        if our_names != their_names:
            print("%s: element lists differ (%d vs %d)" % (p, len(our_names), len(their_names)))
            total += len(theirs)
            continue
        t = m = s = 0
        bad = []
        for key, value in theirs.items():
            mine = ours.get(key)
            if mine is not None and ("%" in mine or "calc(" in mine
                                     or (key[1].startswith("margin-") and mine == "auto")
                                     or (key[1] in ("grid-template-rows", "grid-template-columns")
                                         and ours.get((key[0], "display")) in ("grid", "inline-grid", "grid-lanes", "inline-grid-lanes"))):
                s += 1
                continue
            t += 1
            ok = mine is not None and same(mine, value)
            if ok:
                m += 1
            if value != theirs.get((0, key[1])):
                set_total += 1
                set_match += ok
            if ok:
                pass
            else:
                bad.append("  %d %s %s: ours %r, chrome %r" % (key[0], their_names[key[0]], key[1], mine, value))
        total += t
        match += m
        skipped += s
        print("%-24s %5d/%-5d %6.2f%%  (%d skipped)" % (p, m, t, 100.0 * m / max(t, 1), s))
        for line in bad[: (len(bad) if verbose else 8)]:
            print(line)
        if len(bad) > 8 and not verbose:
            print("  ... %d more" % (len(bad) - 8))
    rate = 100.0 * match / max(total, 1)
    set_rate = 100.0 * set_match / max(set_total, 1)
    print("total %d/%d = %.2f%% (%d skipped); set values %d/%d = %.2f%%"
          % (match, total, rate, skipped, set_match, set_total, set_rate))
    sys.exit(0 if rate >= 95 and set_rate >= 95 else 1)


if __name__ == "__main__":
    main()
