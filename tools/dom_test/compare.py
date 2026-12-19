#!/usr/bin/env python3
"""Compares the browser's DOM after scripts with Chrome's.

Every page in tools/dom_test/pages/ is run by dom_host_test ("dump": the
document as Chrome's --dump-dom prints it, after load) and compared byte
for byte with tools/dom_test/ref/<page>.html. The pages write what they
check into the document, so the dump is the whole result.

  compare.py <dom_host_test>                   compare
  compare.py <dom_host_test> --chrome <chrome>  remake the refs first
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PAGES = os.path.join(HERE, "pages")
REF = os.path.join(HERE, "ref")


def file_url(path):
    path = os.path.abspath(path)
    if path.startswith("/mnt/") and len(path) > 6 and path[6] == "/":  # WSL path to a Windows drive
        path = path[5].upper() + ":" + path[6:]
    return "file:///" + path.lstrip("/").replace("\\", "/")


def chrome_dump(chrome, page):
    out = subprocess.run([chrome, "--headless=new", "--disable-gpu", "--no-first-run", "--allow-file-access-from-files",
                          "--dump-dom", file_url(page)], capture_output=True, timeout=60).stdout
    return out.replace(b"\r\n", b"\n")


def main():
    args = sys.argv[1:]
    if not args:
        print(__doc__)
        return 2
    tool = args[0]
    chrome = args[args.index("--chrome") + 1] if "--chrome" in args else None
    pages = sorted(p for p in os.listdir(PAGES) if p.endswith(".html"))
    os.makedirs(REF, exist_ok=True)
    if chrome:
        for p in pages:
            with open(os.path.join(REF, p), "wb") as f:
                f.write(chrome_dump(chrome, os.path.join(PAGES, p)))
        print(f"{len(pages)} refs written")
    bad = 0
    for p in pages:
        r = subprocess.run([tool, "dump", os.path.join(PAGES, p)], capture_output=True, timeout=120)
        ref_path = os.path.join(REF, p)
        if not os.path.exists(ref_path):
            print(f"{p}: no ref")
            bad += 1
            continue
        with open(ref_path, "rb") as f:
            ref = f.read()
        if r.returncode != 0 or r.stdout != ref:
            bad += 1
            print(f"{p}: DIFFERENT (rc {r.returncode})")
            if r.stderr:
                print(r.stderr.decode(errors="replace")[:2000])
            a = ref.decode(errors="replace").split("\n")
            b = r.stdout.decode(errors="replace").split("\n")
            shown = 0
            for i in range(max(len(a), len(b))):
                x = a[i] if i < len(a) else "<missing>"
                y = b[i] if i < len(b) else "<missing>"
                if x != y:
                    print(f"  line {i + 1}\n    chrome: {x[:300]}\n    ours:   {y[:300]}")
                    shown += 1
                    if shown == 8:
                        break
    print(f"{len(pages) - bad}/{len(pages)} pages match Chrome")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
