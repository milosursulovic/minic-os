#!/usr/bin/env python3
"""Compares the browser's layout with Chrome's.

  compare.py <layout_host_test> <pages dir> <ref dir> [--chrome <chrome.exe>] [-v]

Every <pages dir>/*.html is a test page; <ref dir>/<page>.txt is Chrome's
geometry for it, in layout_host_test's format: "viewport W H", then per
element in tree order "<index> <name> <x> <y> <width> <height>"
(getBoundingClientRect) followed by "t <x> <y> <width> <height>" for each
client rect of its text children (Range.getClientRects).

With --chrome the references are (re)made in headless Chrome, with the
fonts this browser has: a script appended to a copy of the page loads
DejaVu Sans and DejaVu Sans Mono (assets/fonts: regular, bold, oblique and
bold oblique faces, declared with weight 400/700 and style normal/italic)
as web fonts, gives every element the family this browser would pick
(monospace families: Mono, the rest: Sans), turns off kerning, ligatures
and synthetic bold/italic (this browser has no shaping), waits for the
fonts and images, and writes the dump into the DOM (--dump-dom). The
references are checked in.

Then each page is laid out with Chrome's viewport and every rectangle
compared: a value matches within 0.02px. Reported per page and in total:
element rows whose four values match, and text rects. Exits 1 below 90%
of all rectangles.
"""
import html
import os
import re
import shutil
import subprocess
import sys

SCRIPT = r"""<script>(function(){var me=document.currentScript;me.remove();
function face(f){var first=f.split(',')[0].trim().replace(/^["']|["']$/g,'').toLowerCase();
return (first=='monospace'||first=='ui-monospace'||/mono|courier|consola/.test(first))?'MiniC Mono':'MiniC Sans';}
var els=Array.prototype.slice.call(document.getElementsByTagName('*'));
var plan=els.map(function(e){var cs=getComputedStyle(e);return [face(cs.fontFamily),cs.fontSize];});
els.forEach(function(e,i){var s=e.style;s.setProperty('font-family','"'+plan[i][0]+'"','important');
if(plan[i][0]=='MiniC Mono')s.setProperty('font-size',plan[i][1],'important');
s.setProperty('font-kerning','none','important');s.setProperty('font-variant-ligatures','none','important');
s.setProperty('font-synthesis','none','important');});
var faces=[];[['MiniC Sans','DejaVuSans'],['MiniC Mono','DejaVuSansMono']].forEach(function(f){
[['','400','normal'],['-Bold','700','normal'],['-Oblique','400','italic'],['-BoldOblique','700','italic']].forEach(function(v){
var ff=new FontFace(f[0],'url(__fonts/'+f[1]+v[0]+'.ttf)',{weight:v[1],style:v[2]});document.fonts.add(ff);faces.push(ff.load());});});
var imgs=Array.prototype.slice.call(document.images).map(function(i){return i.decode().catch(function(){});});
Promise.all(faces.concat(imgs)).then(function(){(function(){
function n(v){return String(Math.round(v*64)/64);}
var out=['viewport '+innerWidth+' '+innerHeight];
for(var i=0;i<els.length;i++){var e=els[i],r=e.getBoundingClientRect();
out.push(i+' '+e.localName+' '+n(r.x+scrollX)+' '+n(r.y+scrollY)+' '+n(r.width)+' '+n(r.height));
for(var c=e.firstChild;c;c=c.nextSibling){if(c.nodeType!=3)continue;var g=document.createRange();g.selectNodeContents(c);
var q=g.getClientRects();for(var k=0;k<q.length;k++)out.push('t '+n(q[k].x+scrollX)+' '+n(q[k].y+scrollY)+' '+n(q[k].width)+' '+n(q[k].height));}}
var pre=document.createElement('pre');pre.id='__layoutdump';pre.textContent=out.join('\n');
document.documentElement.appendChild(pre);})();});})();</script>"""


def win_path(p):
    return subprocess.run(["wslpath", "-m", os.path.abspath(p)], capture_output=True, text=True,
                          check=True).stdout.strip()


def make_ref(chrome, page, ref, work):
    name = os.path.basename(page)
    shutil.copytree(os.path.dirname(page), work, dirs_exist_ok=True)
    fonts = os.path.join(work, "__fonts")
    os.makedirs(fonts, exist_ok=True)
    for f in os.listdir(os.path.join("assets", "fonts")):
        if f.endswith(".ttf"):
            shutil.copy(os.path.join("assets", "fonts", f), fonts)
    tmp = os.path.join(work, "__ref_" + name)
    with open(page, "rb") as f:
        data = f.read()
    with open(tmp, "wb") as f:
        f.write(data + SCRIPT.encode())
    url = "file:///" + win_path(tmp)
    # Headless Chrome now and then ends a run before the page's fonts and
    # images are in: try again.
    for _ in range(3):
        r = subprocess.run([chrome, "--headless=new", "--disable-gpu", "--enable-blink-features=CSSGridLanesLayout", "--hide-scrollbars", "--window-size=800,600",
                            "--virtual-time-budget=10000", "--blink-settings=preferredColorScheme=1", "--dump-dom",
                            url], capture_output=True, timeout=120)
        m = re.search(rb'<pre id="__layoutdump">(.*?)</pre>', r.stdout, re.S)
        if m:
            break
    os.remove(tmp)
    if not m:
        sys.exit("no dump from Chrome for %s" % page)
    with open(ref, "w", encoding="utf-8", newline="\n") as f:
        f.write(html.unescape(m.group(1).decode("utf-8")) + "\n")


def parse(text):
    lines = text.splitlines()
    vw, vh = lines[0].split()[1:3]
    rows = []
    for line in lines[1:]:
        if not line:
            continue
        parts = line.split()
        if parts[0] == "t":
            rows[-1][2].append(tuple(float(v) for v in parts[1:5]))
        else:
            rows.append((parts[1], tuple(float(v) for v in parts[2:6]), []))
    return int(vw), int(vh), rows


def same(a, b):
    return all(abs(p - q) <= 0.02 for p, q in zip(a, b))


def fmt(r):
    return " ".join("%g" % v for v in r)


def main():
    args = [a for a in sys.argv[1:] if a != "-v"]
    verbose = "-v" in sys.argv
    chrome = None
    if "--chrome" in args:
        k = args.index("--chrome")
        chrome = args[k + 1]
        del args[k:k + 2]
    tool, pages_dir, ref_dir = args
    os.makedirs(ref_dir, exist_ok=True)
    pages = sorted(p for p in os.listdir(pages_dir) if p.endswith(".html"))
    total = match = 0
    for p in pages:
        page = os.path.join(pages_dir, p)
        ref = os.path.join(ref_dir, p[:-5] + ".txt")
        if chrome:
            make_ref(chrome, page, ref, os.path.join("build", "layout_test", "refwork"))
        with open(ref, encoding="utf-8") as f:
            vw, vh, theirs = parse(f.read())
        r = subprocess.run([tool, "geom", page, str(vw), str(vh)], capture_output=True, text=True)
        if r.returncode != 0:
            sys.exit("layout_host_test failed on %s: %s" % (page, r.stderr))
        _, _, ours = parse(r.stdout)
        if [x[0] for x in ours] != [x[0] for x in theirs]:
            print("%s: element lists differ" % p)
            total += len(theirs)
            continue
        t = m = 0
        bad = []
        for i, ((name, a, at), (_, b, bt)) in enumerate(zip(ours, theirs)):
            t += 1
            if same(a, b):
                m += 1
            else:
                bad.append("  %d %s: ours %s, chrome %s" % (i, name, fmt(a), fmt(b)))
            for k in range(max(len(at), len(bt))):
                t += 1
                if k < len(at) and k < len(bt) and same(at[k], bt[k]):
                    m += 1
                else:
                    bad.append("  %d %s text %d: ours %s, chrome %s" % (
                        i, name, k, fmt(at[k]) if k < len(at) else "-", fmt(bt[k]) if k < len(bt) else "-"))
        total += t
        match += m
        print("%-28s %5d/%-5d %6.2f%%" % (p, m, t, 100.0 * m / t if t else 100))
        for line in bad[:None if verbose else 8]:
            print(line)
        if len(bad) > 8 and not verbose:
            print("  ... %d more" % (len(bad) - 8))
    rate = 100.0 * match / total if total else 0
    print("total %d/%d = %.2f%%" % (match, total, rate))
    sys.exit(0 if rate >= 90 else 1)


main()
