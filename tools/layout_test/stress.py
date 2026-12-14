#!/usr/bin/env python3
"""Hostile inputs for layout and paint, through layout_host_test's stat
mode (lays out, then paints the first and the last viewport):

  stress.py <layout_host_test> <work dir>     (LAYOUT_STACK_KB: the stack, 1024)

Each case is a generated page; it must finish within its time limit (the
host tool runs under ASan/UBSan, so the limits are generous) on the stack
a browser thread has (1MB; give an ASan build more) and keep the number of
live html_pages_alloc blocks well below the browser's 256 mappings.
Exits 1 if any case does not.
"""
import os
import re
import shutil
import subprocess
import sys
import time

MAX_BLOCKS = 64


def page(style, body, quirks=False):
    return ("" if quirks else "<!DOCTYPE html>") + "<html><head><style>" + style + "</style></head><body>" + body


def deep(n, tag="div", inner="x"):
    return "<%s>" % tag * n + inner + "</%s>" % tag * n


CASES = [
    ("deep 100k blocks", page("div { margin: 1px; padding: 1px; border: 1px solid }", deep(100000)), 20),
    ("deep 100k inlines", page("span { padding: 1px; border: 1px solid }", deep(100000, "span")), 20),
    ("deep 2k inline-blocks (intrinsic widths at every level)",
     page("span { display: inline-block; padding: 1px }", deep(2000, "span", "a b c")), 20),
    ("deep 500 auto tables", page("", "<table><tr><td>" * 500 + "x" + "</td></tr></table>" * 500), 20),
    ("deep 500 lists", page("", "<ol><li>" * 500 + "x" + "</li></ol>" * 500), 20),
    ("100k paragraphs", page("", "<p>some words in a paragraph</p>" * 100000), 30),
    ("100k list items", page("", "<ol>" + "<li>item</li>" * 100000 + "</ol>"), 30),
    ("50k inline-blocks", page("b { display: inline-block; width: 7px }", "<b>x</b> " * 50000), 30),
    ("one 1MB word", page("", "<p>" + "x" * 1000000 + "</p>"), 30),
    ("one 1MB word, overflow-wrap anywhere",
     page("p { overflow-wrap: anywhere }", "<p>" + "x" * 1000000 + "</p>"), 30),
    ("200k words in one paragraph", page("", "<p>" + "word " * 200000 + "</p>"), 30),
    ("pre with 100k lines", page("", "<pre>" + "line\n" * 100000 + "</pre>"), 30),
    ("10k cells in one row", page("td { border: 1px solid }", "<table><tr>" + "<td>c</td>" * 10000 + "</tr></table>"), 30),
    ("20k rows", page("", "<table>" + "<tr><td>a</td><td>b</td></tr>" * 20000 + "</table>"), 30),
    ("20k percentage rows in a tall table, in 2k sections",
     page("", "<table style='height: 2000000px'>" + ("<tbody>" + "<tr style='height: 3%'><td>a</td><td style='height: 7%'>b</td></tr><tr><td>c</td></tr>" * 5 + "</tbody>") * 2000 + "</table>"), 30),
    ("colspan 1000 x rowspan 65534",
     page("", "<table><tr><td colspan=1000 rowspan=65534>x</td><td>y</td></tr>" + "<tr><td>z</td></tr>" * 100
          + "</table>"), 20),
    ("200 tables of 200 spanning cells",
     page("table { border-collapse: collapse } td { border: 3px double }",
          ("<table>" + "".join("<tr><td colspan=%d>x</td><td>y</td></tr>" % (k % 13 + 1) for k in range(200))
           + "</table>") * 200), 30),
    ("huge lengths",
     page("p { width: 1e9px; margin: -1e9px 1e9px; padding: 1e9px; border: 1e9px solid; font-size: 100000px; "
          "letter-spacing: 1e9px; word-spacing: -1e9px; line-height: 1e9 } div { height: 1e9px; width: -5px }",
          "<p>a b c</p><div>x</div>" * 100), 20),
    ("huge dotted borders and bullets",
     page("div { border: 1px dotted; width: 3e7px; height: 3e7px } li { font-size: 3000px } "
          "ul { list-style: circle inside }", "<div></div><ul><li>a</li></ul><ol><li>b</li></ol>" * 20), 20),
    ("huge font sizes", page("", "".join("<p style='font-size:%dpx'>Ag</p>" % (k * 997 % 4000) for k in range(2000))), 30),
    # Backgrounds (tile.png, 16x12, is copied next to the pages).
    ("100k boxes with 1px background tiles",
     page("div { height: 3px; background: url(tile.png) 0 0 / 1px 1px }", "<div></div>" * 100000), 30),
    ("huge background sizes and positions",
     page("div { width: 3e7px; height: 3e7px; background: url(tile.png) -1e9px 1e9px / 1e9px 3px, "
          "url(tile.png) 50% 50% / 0.001px 0.001px space, url(tile.png) 1e9px 0 / 1e-6px round fixed, "
          "url(tile.png) calc(1e9px - 50%) 0 / 3e7px no-repeat }", "<div></div>" * 20), 20),
    ("32 background layers on 10k boxes",
     page("div { height: 2px; background: " + ", ".join(["url(tile.png) %dpx 0" % k for k in range(32)]) + " }",
          "<div></div>" * 10000), 30),
    # Gradients: the most stops a gradient takes, hints, huge and tiny tiles.
    ("1024-stop gradients with hints on 10k boxes",
     page("div { height: 4px; background: linear-gradient(90deg, " + ", ".join(
         "#%06x %dpx, %dpx" % (k * 2654435761 % 0xFFFFFF, k, k) for k in range(511)) + ", red) }",
          "<div></div>" * 10000), 30),
    ("huge gradient boxes and 1px gradient tiles",
     page("div { width: 3e7px; height: 3e7px; background: radial-gradient(1e9px 1e-3px at -1e9px 50%, red, blue), "
          "repeating-conic-gradient(red 0 0.001deg, blue 0 0.002deg) 0 0 / 1px 1px, "
          "repeating-linear-gradient(red 0 1e-9px, blue 0 2e-9px) 0 0 / 3e7px 3e7px no-repeat, "
          "linear-gradient(red, blue) 0 0 / 1e-6px 1e-6px space }", "<div></div>" * 20), 30),
    # Positioning: layers to sort, deep chains of containing blocks and
    # stacking contexts, relative inline boxes on every line.
    ("100k absolute boxes with z-indexes",
     page(".a { position: absolute; width: 5px; height: 5px; background: red }",
          "".join("<div class=a style='z-index:%d;left:%dpx;top:%dpx'></div>" % (k * 7919 % 2001 - 1000, k % 800, k // 800)
                  for k in range(100000))), 30),
    ("deep 100k nested stacking contexts",
     page("div { position: relative; left: 1px; z-index: 1; background: rgba(0,0,0,0.01) }", "<div>" * 100000 + "x"), 30),
    ("deep 50k absolute boxes in overflow: hidden",
     page("i { position: relative; overflow: hidden; display: block } b { position: absolute; display: block }",
          "<i><b>" * 50000 + "x"), 30),
    ("100k relative inline boxes",
     page("span { position: relative; top: 1px }", "<p>" + "<span>word</span> " * 100000 + "</p>"), 30),
    ("100k fixed boxes",
     page("div { position: fixed; width: 3px; height: 3px; background: blue }",
          "".join("<div style='left:%dpx;top:%dpx'></div>" % (k % 700, k % 500) for k in range(100000))), 30),
    ("100k floats of mixed sizes, then text",
     page("i { float: left; display: block; height: 3px } u { float: right; display: block; width: 7px; height: 9px }",
          "".join("<i style='width:%dpx'></i>" % (1 + k % 37) if k % 5 else "<u></u>" for k in range(100000))
          + "<p>" + "after the floats " * 1000 + "</p>"), 30),
    ("a float per word in a 50k-word paragraph",
     page("span { float: left; width: 3px; height: 3px }",
          "<p>" + "word <span></span>" * 50000 + "</p>"), 30),
    ("100k floats alternating with clear",
     page("i { float: left; display: block; width: 5px; height: 2px } b { display: block; clear: both }",
          "<i></i><i></i><b></b>" * 50000), 30),
    ("deep nested blocks with floats and collapsing margins",
     page("div { margin-top: 1px } i { float: left; display: block; width: 1px; height: 1px }",
          "<div><i></i>" * 100000 + "x"), 30),
    ("100k formatting contexts beside floats",
     page("i { float: left; display: block; width: 300px; height: 100000px } "
          "b { display: block; overflow: hidden; height: 1px } u { float: right; display: block; width: 2px; height: 3px }",
          "<i></i>" + "<b></b><u></u>" * 100000), 30),
    ("a sidebar float beside 100k small floats, then text",
     page("i { float: left; display: block; width: 300px; height: 100000px } u { float: right; display: block; width: 7px; height: 3px }",
          "<i></i>" + "<u></u>" * 100000 + "<p>" + "beside the sidebar " * 1000 + "</p>"), 30),
    ("100k empty floats beside one line, growing and shrinking",
     page("u { float: left; display: block; width: 0 }",
          "".join("<u style='height:%dpx'></u>" % (k if k < 50000 else 100000 - k) for k in range(100000))
          + "<p>" + "beside them " * 1000 + "</p>"), 30),
    ("100k boxes with opacity",
     page("div { opacity: 0.5; width: 5px; height: 3px; background: red }", "<div></div>" * 100000), 30),
    ("deep 100k nested opacity groups",
     page("div { opacity: 0.9; padding-left: 1px; background: rgba(0,0,255,.1) }", "<div>" * 100000 + "x"), 30),
    ("500 nested opacity groups over the whole viewport",
     page("div { opacity: 0.9; padding-left: 1px } b { display: block; height: 600px; background: #00f }",
          "<div>" * 500 + "<b></b>"), 30),
    ("100k rotated boxes",
     page("div { transform: rotate(7deg); width: 5px; height: 3px; background: red }", "<div></div>" * 100000), 30),
    ("deep 100k nested transforms",
     page("div { transform: translateX(1px) rotate(1deg); padding-left: 1px; background: rgba(0,0,255,.1) }",
          "<div>" * 100000 + "x"), 30),
    ("deep 100k nested filters",
     page("div { filter: brightness(0.99); padding-left: 1px }", "<div>" * 100000 + "x"), 30),
    ("1000 blurred full-width boxes",
     page("div { filter: blur(20px) drop-shadow(10px 10px 20px #000); height: 40px; background: #36c }",
          "<div></div>" * 1000), 30),
    ("absurd transforms and filters",
     page("div { width: 100px; height: 100px; background: red }",
          "<div style='transform: scale(1e9)'></div><div style='transform: scale(1e-9)'></div>"
          "<div style='transform: perspective(1px) rotateY(89.9deg)'></div>"
          "<div style='transform: perspective(0.01px) translateZ(100px)'></div>"
          "<div style='transform: matrix(1e30, 0, 0, 1e30, 1e30, -1e30)'></div>"
          "<div style='transform: rotate(90deg) scale(0, 1e9)'></div>"
          "<div style='filter: blur(1e9px)'></div><div style='filter: drop-shadow(1e9px 1e9px 1e9px red)'></div>"
          "<div style='width: 1e7px; height: 1e7px; transform: scale(1e-7); filter: blur(5px)'></div>"
          "<div style='transform: translate(1e12px, -1e12px) rotate(30deg)'></div>"), 30),
    ("100k flex items in one line",
     page("div { display: flex } i { display: block; flex: 1 1 %dpx; min-width: 0; height: 3px }" % 5,
          "<div>" + "<i>x</i>" * 100000 + "</div>"), 30),
    ("100k wrapping flex items with order",
     page("div { display: flex; flex-wrap: wrap; align-content: space-between; height: 5000px } "
          "i { display: block; width: 37px; height: 3px; flex-grow: 1 }",
          "<div>" + "".join("<i style='order:%d'></i>" % (k * 7919 % 1000) for k in range(100000)) + "</div>"), 30),
    ("deep nested stretched flex rows",
     page("div { display: flex; padding: 1px } div > div { flex: 1 }", "<div>" * 100000 + "x"), 30),
    ("deep nested growing flex columns",
     page("div { display: flex; flex-direction: column; min-height: 10px } div > div { flex-grow: 1 }",
          "<div>" * 100000 + "x"), 30),
    ("deep nested flex with percentage heights",
     page("div { display: flex; height: 100%; flex-wrap: wrap } i { display: block; height: 50% }",
          "<div><i></i>" * 100000 + "x"), 30),
    ("100k auto-placed grid items",
     page("div { display: grid; grid-template-columns: repeat(auto-fill, minmax(30px, 1fr)) } i { display: block }",
          "<div>" + "<i>x</i>" * 100000 + "</div>"), 30),
    ("100k grid items spanning to the end",
     page("div { display: grid; grid-template-columns: repeat(1000, auto) }",
          "<div>" + "".join("<i style='grid-column: %d / -1'>x</i>" % (k % 1000 + 1) for k in range(100000))
          + "</div>"), 30),
    ("100k dense-packed grid items",
     page("div { display: grid; grid-template-columns: repeat(50, 10px); grid-auto-flow: dense } i { display: block }",
          "<div>" + "".join("<i style='grid-column: span %d'></i>" % (k * 7 % 13 + 1) for k in range(100000))
          + "</div>"), 30),
    ("100k grid items locked to one row",
     page("div { display: grid } i { grid-row: 3 }", "<div>" + "<i>x</i>" * 100000 + "</div>"), 30),
    ("grid with a million tracks and huge lines",
     page("div { display: grid; grid-template-columns: repeat(1000000, 1px 2px); "
          "grid-template-rows: repeat(auto-fill, 1px); height: 1e9px }",
          "<div><i style='grid-column: 9999999'>a</i><i style='grid-row: -9999999 / span 9999999'>b</i>"
          "<i style='grid-column: 1 / span 5000000'>c</i><i style='grid-area: 500000 / 3 / 600000 / 1999999'>d</i>"
          + "<i>x</i>" * 1000 + "</div>"), 30),
    ("grid with 100k named lines and 1000 areas",
     page("div { display: grid; grid-template-columns: " + " ".join("[n%d] 2px" % k for k in range(100000)) + "; "
          "grid-template-areas: " + " ".join("'" + " ".join("a%d" % (r * 40 + c) for c in range(40)) + "'"
                                              for r in range(25)) + " }",
          "<div>" + "".join("<i style='grid-column: n%d / n%d 3'></i><i style='grid-area: a%d'></i>"
                            % (k * 31 % 100000, k * 17 % 100000, k % 1000) for k in range(10000)) + "</div>"), 30),
    ("deep nested grids",
     page("div { display: grid; grid-template-columns: 1fr minmax(0, auto); padding: 1px }", "<div>" * 100000 + "x"),
     30),
    ("deep nested intrinsic grids",
     page("span { display: inline-grid; grid-template-columns: auto 1fr; padding: 1px }",
          deep(2000, "span", "a b c")), 20),
    ("absurd grid sizes",
     page("div { display: grid; grid-template-columns: repeat(auto-fit, minmax(1e9px, 1fr)) 1e9fr 0.000001fr; "
          "grid-template-rows: 1e30px fit-content(1e12px); gap: 1e9px 1e9% }",
          "<div><i>a</i><i style='grid-column: span 1000'>b</i><i style='margin: -1e9px'>c</i></div>"), 30),
    ("100k items in a subgrid of both axes",
     page(".g { display: grid; grid-template-columns: repeat(100, auto); grid-auto-rows: auto } "
          ".s { display: grid; grid-column: 1 / -1; grid-row: span 1000; grid-template-columns: subgrid; "
          "grid-template-rows: subgrid; column-gap: 3px }",
          "<div class=g><div class=s>" + "<i>x</i>" * 100000 + "</div></div>"), 30),
    ("1000 subgrids of 100 items",
     page(".g { display: grid; grid-template-columns: repeat(100, auto) } "
          ".s { display: grid; grid-column: 1 / -1; grid-template-columns: subgrid; padding: 1px }",
          "<div class=g>" + ("<div class=s>" + "<i>x</i>" * 100 + "</div>") * 1000 + "</div>"), 30),
    ("deep nested subgrids",
     page("div { display: grid; grid-template-columns: subgrid; grid-template-rows: subgrid; "
          "grid-column: 1 / -1; grid-row: 1 / -1; padding: 1px }",
          "<p style='display: grid; grid-template-columns: repeat(5, auto); grid-template-rows: repeat(5, auto)'>"
          + "<div>" * 100000 + "x"), 30),
    ("subgrids with 100k named lines",
     page(".g { display: grid; grid-template-columns: " + " ".join("[n%d] 2px" % k for k in range(100000)) + " } "
          ".s { display: grid; grid-column: 1 / -1; grid-template-columns: subgrid repeat(auto-fill, [m] [n]) }",
          "<div class=g>" + "".join("<div class=s><i style='grid-column: n%d / m 9999'></i><i style='grid-column: n 50000'></i></div>"
                                    % (k * 97) for k in range(20)) + "</div>"), 30),
    ("100k items in 6 lanes",
     page("div { display: grid-lanes; grid-template-columns: repeat(6, auto); gap: 2px } i { display: block }",
          "<div>" + "".join("<i style='height: %dpx'>x</i>" % (k * 7 % 40) for k in range(100000)) + "</div>"), 30),
    ("100k dense items with spans in lanes",
     page("div { display: grid-lanes; grid-template-columns: repeat(20, 10px); grid-lanes-pack: dense } i { display: block }",
          "<div>" + "".join("<i style='grid-column: span %d; height: %dpx'></i>" % (k % 5 + 1, k * 13 % 30)
                            for k in range(100000)) + "</div>"), 30),
    ("1000 auto items in a million lanes",
     page("div { display: grid-lanes; grid-template-columns: repeat(1000000, 1px) } i { display: block; height: 1px }",
          "<div>" + "<i style='grid-column: span 3'>x</i>" * 1000 + "<i style='grid-column: 999999'></i></div>"), 30),
    ("100k row lanes items, intrinsic",
     page("span { display: inline-grid-lanes; grid-template-rows: repeat(7, auto); grid-lanes-direction: row "
          "fill-reverse track-reverse }", "<span>" + "<i>word</i>" * 100000 + "</span>"), 30),
    ("every glyph of the BMP", page("", "<p>" + "".join(chr(c) + " " for c in range(0x20, 0x10000)
                                                        if not 0xD800 <= c < 0xE000) + "</p>"), 60),
    ("every glyph of the BMP, bold italic mono", page("p { font: italic bold 16px monospace }", "<p>" + "".join(
        chr(c) + " " for c in range(0x20, 0x10000) if not 0xD800 <= c < 0xE000) + "</p>"), 60),
]


def main():
    tool, work = sys.argv[1:3]
    os.makedirs(work, exist_ok=True)
    shutil.copy(os.path.join(os.path.dirname(os.path.abspath(__file__)), "pages", "img", "tile.png"), work)
    failed = False
    for name, html, limit in CASES:
        path = os.path.join(work, re.sub(r"[^a-z0-9]+", "_", name.lower())[:40] + ".html")
        with open(path, "w", encoding="utf-8") as f:
            f.write(html)
        t = time.time()
        stack_kb = int(os.environ.get("LAYOUT_STACK_KB", "1024"))
        try:
            r = subprocess.run(["bash", "-c", 'ulimit -s %d && exec "$0" "$@"' % stack_kb, tool, "stat", path, "800",
                                "600"], capture_output=True, text=True, timeout=limit * 4)
        except subprocess.TimeoutExpired:
            r = None  # a hang (or something quadratic) - killed
        secs = time.time() - t
        out = r.stdout.strip() if r else ""
        problems = []
        if r is None:
            problems.append("killed after %ds" % (limit * 4))
        elif r.returncode != 0:
            problems.append("exit %d: %s" % (r.returncode, r.stderr.strip()[-400:]))
        else:
            if secs > limit:
                problems.append("%.1fs > %ds" % (secs, limit))
            blocks = int(re.search(r"peak-blocks (\d+)", out).group(1))
            if blocks > MAX_BLOCKS:
                problems.append("%d blocks live > %d" % (blocks, MAX_BLOCKS))
        print("%-4s %-60s %5.1fs  %s" % ("FAIL" if problems else "ok", name, secs, out))
        for p in problems:
            print("     " + p)
        failed = failed or bool(problems)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
