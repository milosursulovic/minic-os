#!/usr/bin/env python3
# Checks String.prototype.normalize against the Unicode Character Database's
# NormalizationTest.txt: every line's five columns c1..c5 and UAX #15's
# invariants (NFC: c2 == toNFC(c1..c3), c4 == toNFC(c4, c5); NFD: c3 ==
# toNFD(c1..c3), c5 == toNFD(c4, c5); NFKC: c4 == toNFKC(c1..c5); NFKD:
# c5 == toNFKD(c1..c5)), plus every code point not in part 1 normalizing to
# itself in all four forms.
#
#   norm_test.py <js_host_test> <NormalizationTest.txt> <work dir>
import os, subprocess, sys

host, path, work = sys.argv[1:4]
cases, part1 = [], set()
part = None
for line in open(path, encoding='utf-8'):
    line = line.split('#')[0].strip()
    if not line:
        continue
    if line.startswith('@'):
        part = line
        continue
    cols = [''.join(chr(int(x, 16)) for x in c.split()) for c in line.split(';')[:5]]
    cases.append(cols)
    if part == '@Part1':
        part1.add(ord(cols[0]))

def lit(s):
    return '"' + ''.join('\\u{%X}' % ord(ch) for ch in s) + '"'

os.makedirs(work, exist_ok=True)
js = os.path.join(work, 'norm_test.js')
with open(js, 'w', encoding='utf-8') as f:
    f.write('var T = [\n')
    for c in cases:
        f.write('[%s],\n' % ','.join(lit(x) for x in c))
    f.write('];\nvar bad = 0, n = 0;\n')
    f.write('''function chk(got, want, what) { n++; if (got !== want && bad++ < 20) print("FAIL " + what + " " + escape(got) + " != " + escape(want)); }
for (var i = 0; i < T.length; i++) {
  var c = T[i];
  for (var k = 0; k < 3; k++) { chk(c[k].normalize("NFC"), c[1], "NFC" + i); chk(c[k].normalize("NFD"), c[2], "NFD" + i); }
  for (var k = 3; k < 5; k++) { chk(c[k].normalize("NFC"), c[3], "NFC" + i); chk(c[k].normalize("NFD"), c[4], "NFD" + i); }
  for (var k = 0; k < 5; k++) { chk(c[k].normalize("NFKC"), c[3], "NFKC" + i); chk(c[k].normalize("NFKD"), c[4], "NFKD" + i); }
}
''')
    # every other code point is unchanged (scalar values only)
    f.write('var part1 = new Set([%s]);\n' % ','.join(str(x) for x in sorted(part1)))
    f.write('''for (var cp = 0; cp < 0x110000; cp++) {
  if (cp >= 0xD800 && cp < 0xE000 || part1.has(cp)) continue;
  var s = String.fromCodePoint(cp);
  if (s.normalize("NFC") !== s || s.normalize("NFD") !== s || s.normalize("NFKC") !== s || s.normalize("NFKD") !== s) { if (bad++ < 20) print("FAIL unchanged " + cp.toString(16)); }
  n++;
}
print("norm_test: " + (n - bad) + "/" + n);
if (bad) throw new Error(bad + " failures");
''')
r = subprocess.run([host, 'run', js], capture_output=True, text=True)
sys.stdout.write(r.stdout)
sys.stderr.write(r.stderr)
sys.exit(0 if r.returncode == 0 else 1)
