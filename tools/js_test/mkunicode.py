#!/usr/bin/env python3
# Generates proc/apps/browser/js/js_unicode.h from the Unicode Character
# Database: the ID_Start / ID_Continue ranges and the space separators (Zs)
# the lexer needs, and the names \p{...} accepts in regular expressions
# (ECMA-262 22.2.2.9: General_Category and Script values from
# PropertyValueAliases.txt, the binary properties of table 68 and the
# properties of strings of table 69).
#
#   mkunicode.py <ucd dir> <out.h>
#
# It also generates the data the RegExp engine and String's case conversion
# run on: simple case mappings and foldings (as runs), the RegExp
# Canonicalize of non-Unicode patterns, SpecialCasing's unconditional
# mappings, for every \p{} name its code point set (varint ranges) and, for a
# property of strings, its strings, and String.prototype.normalize's tables
# (combining classes, full decompositions, primary composites).
#
# <ucd dir> holds DerivedCoreProperties.txt, PropertyValueAliases.txt,
# DerivedGeneralCategory.txt, UnicodeData.txt, CaseFolding.txt,
# SpecialCasing.txt, Scripts.txt, ScriptExtensions.txt, PropList.txt,
# DerivedBinaryProperties.txt, DerivedNormalizationProps.txt (from
# https://www.unicode.org/Public/<version>/ucd/, extracted/ ones at the top
# level or under extracted/), emoji-data.txt (ucd/emoji/) and
# emoji-sequences.txt, emoji-zwj-sequences.txt (Public/<version>/emoji/).
# `make jsdata` fetches them all.
import os, re, sys

UNICODE_VERSION = '17.0.0'

BINARY = '''ASCII ASCII_Hex_Digit:AHex Alphabetic:Alpha Any Assigned Bidi_Control:Bidi_C
Bidi_Mirrored:Bidi_M Case_Ignorable:CI Cased Changes_When_Casefolded:CWCF
Changes_When_Casemapped:CWCM Changes_When_Lowercased:CWL Changes_When_NFKC_Casefolded:CWKCF
Changes_When_Titlecased:CWT Changes_When_Uppercased:CWU Dash Default_Ignorable_Code_Point:DI
Deprecated:Dep Diacritic:Dia Emoji Emoji_Component:EComp Emoji_Modifier:EMod
Emoji_Modifier_Base:EBase Emoji_Presentation:EPres Extended_Pictographic:ExtPict Extender:Ext
Grapheme_Base:Gr_Base Grapheme_Extend:Gr_Ext Hex_Digit:Hex IDS_Binary_Operator:IDSB
IDS_Trinary_Operator:IDST ID_Continue:IDC ID_Start:IDS Ideographic:Ideo Join_Control:Join_C
Logical_Order_Exception:LOE Lowercase:Lower Math Noncharacter_Code_Point:NChar
Pattern_Syntax:Pat_Syn Pattern_White_Space:Pat_WS Quotation_Mark:QMark Radical
Regional_Indicator:RI Sentence_Terminal:STerm Soft_Dotted:SD Terminal_Punctuation:Term
Unified_Ideograph:UIdeo Uppercase:Upper Variation_Selector:VS White_Space:space
XID_Continue:XIDC XID_Start:XIDS'''.split()

STRINGS = '''Basic_Emoji Emoji_Keycap_Sequence RGI_Emoji_Modifier_Sequence RGI_Emoji_Flag_Sequence
RGI_Emoji_Tag_Sequence RGI_Emoji_ZWJ_Sequence RGI_Emoji'''.split()


def ranges_of(path, prop):
    out = []
    for line in open(path, encoding='utf-8'):
        line = line.split('#')[0].strip()
        if not line:
            continue
        cps, p = [x.strip() for x in line.split(';')[:2]]
        if p != prop:
            continue
        a, _, b = cps.partition('..')
        out.append((int(a, 16), int(b or a, 16)))
    out.sort()
    merged = []
    for a, b in out:
        if merged and a <= merged[-1][1] + 1:
            merged[-1] = (merged[-1][0], max(b, merged[-1][1]))
        else:
            merged.append((a, b))
    return merged


def find(ucd, name):
    for p in (os.path.join(ucd, name), os.path.join(ucd, 'extracted', name)):
        if os.path.exists(p):
            return p
    sys.exit('missing ' + name)


def merge(rs):
    rs = sorted(rs)
    out = []
    for a, b in rs:
        if out and a <= out[-1][1] + 1:
            out[-1] = (out[-1][0], max(b, out[-1][1]))
        else:
            out.append((a, b))
    return out


def all_props(path):
    # every property in a "cps ; Prop" file: {prop: [ranges]}
    out = {}
    for line in open(path, encoding='utf-8'):
        line = line.split('#')[0].strip()
        if not line:
            continue
        f = [x.strip() for x in line.split(';')]
        a, _, b = f[0].partition('..')
        out.setdefault(f[1], []).append((int(a, 16), int(b or a, 16)))
    return {k: merge(v) for k, v in out.items()}


def ranges_from_set(cps):
    out = []
    for c in sorted(cps):
        if out and c == out[-1][1] + 1:
            out[-1] = (out[-1][0], c)
        else:
            out.append((c, c))
    return out


def varint(n):
    b = bytearray()
    while True:
        x = n & 0x7F
        n >>= 7
        if n:
            b.append(x | 0x80)
        else:
            b.append(x)
            return b


def encode_set(rs):
    b = varint(len(rs))
    prev = 0
    for a, e in rs:
        b += varint(a - prev)
        b += varint(e - a)
        prev = e + 1
    return bytes(b)


def runs(pairs):
    # [(cp, mapped)] sorted -> [(start, count, stride, delta)]: cp = start + k*stride maps to cp + delta
    out = []
    for c, m in pairs:
        d = m - c
        if out:
            st, n, stride, dd = out[-1]
            last = st + (n - 1) * stride
            if dd == d and n == 1 and c - last in (1, 2):
                out[-1] = (st, 2, c - last, d)
                continue
            if dd == d and n > 1 and c - last == stride:
                out[-1] = (st, n + 1, stride, d)
                continue
        out.append((c, 1, 1, d))
    return out


def run_table(name, pairs):
    rs = runs(pairs)
    body = ',\n'.join('    0x%X, 0x%X, %d' % (st, (n << 8) | stride, d) for st, n, stride, d in rs)
    return 'static const int32_t %s[%d] = {\n%s\n};\n' % (name, 3 * len(rs), body)


def table(name, rs, min_cp=128):
    rs = [(max(a, min_cp), b) for a, b in rs if b >= min_cp]
    body = ',\n'.join('    0x%X, 0x%X' % r for r in rs)
    return 'static const uint32_t %s[%d] = {\n%s\n};\n' % (name, 2 * len(rs), body)


def main():
    ucd, out = sys.argv[1], sys.argv[2]
    dcp = find(ucd, 'DerivedCoreProperties.txt')
    head = open(dcp, encoding='utf-8').readline()
    if UNICODE_VERSION not in head:
        sys.exit('expected Unicode %s, got %s' % (UNICODE_VERSION, head.strip()))
    ids = ranges_of(dcp, 'ID_Start')
    idc = ranges_of(dcp, 'ID_Continue')
    zs = ranges_of(find(ucd, 'DerivedGeneralCategory.txt'), 'Zs')

    # Names: kind 1 binary, 2 General_Category value, 3 Script value, 4 property of strings.
    names = {}
    for e in BINARY:
        for n in e.split(':'):
            names[n] = 1
    for n in STRINGS:
        names[n] = 4
    for line in open(find(ucd, 'PropertyValueAliases.txt'), encoding='utf-8'):
        line = line.split('#')[0].strip()
        if not line:
            continue
        f = [x.strip() for x in line.split(';')]
        if f[0] == 'gc':
            for n in f[1:]:
                names['gc=' + n] = 2
        elif f[0] == 'sc':
            for n in f[1:]:
                names['sc=' + n] = 3
    keys = sorted(names)

    # ---- case data ----
    upper, lower = {}, {}
    gc_of = {}
    for line in open(find(ucd, 'UnicodeData.txt'), encoding='utf-8'):
        f = line.rstrip('\n').split(';')
        c = int(f[0], 16)
        if f[12]:
            upper[c] = int(f[12], 16)
        if f[13]:
            lower[c] = int(f[13], 16)
    fold = {}
    for line in open(find(ucd, 'CaseFolding.txt'), encoding='utf-8'):
        line = line.split('#')[0].strip()
        if not line:
            continue
        f = [x.strip() for x in line.split(';')]
        if f[1] in ('C', 'S'):
            fold[int(f[0], 16)] = int(f[2], 16)
    sp_upper, sp_lower = {}, {}
    for line in open(find(ucd, 'SpecialCasing.txt'), encoding='utf-8'):
        line = line.split('#')[0].strip()
        if not line:
            continue
        f = [x.strip() for x in line.split(';')]
        if len(f) > 4 and f[4]:
            continue  # conditional (final sigma is handled in code, locales are not)
        c = int(f[0], 16)
        lo = [int(x, 16) for x in f[1].split()]
        up = [int(x, 16) for x in f[3].split()]
        if lo != [lower.get(c, c)]:
            sp_lower[c] = lo
        if up != [upper.get(c, c)]:
            sp_upper[c] = up
    # Canonicalize (22.2.2.7.3) without u/v: toUppercase, single code unit results only,
    # never from non-ASCII to ASCII
    canon = []
    for c in range(0x10000):
        u = sp_upper.get(c, [upper.get(c, c)])
        if len(u) != 1 or u[0] > 0xFFFF:
            continue
        cu = u[0]
        if c >= 128 and cu < 128:
            continue
        if cu != c:
            canon.append((c, cu))

    # ---- normalization (UAX #15) ----
    ccc, dmap = {}, {}
    for line in open(find(ucd, 'UnicodeData.txt'), encoding='utf-8'):
        f = line.rstrip('\n').split(';')
        c = int(f[0], 16)
        if int(f[3]):
            ccc[c] = int(f[3])
        if f[5]:
            d = f[5].split()
            compat = d[0].startswith('<')
            dmap[c] = (compat, [int(x, 16) for x in d[1:] if not x.startswith('<')] if compat else [int(x, 16) for x in d])

    def full(c, compat):
        if c in dmap and (compat or not dmap[c][0]):
            return [y for x in dmap[c][1] for y in full(x, compat)]
        return [c]

    fce = set()
    for a_, b_ in ranges_of(find(ucd, 'DerivedNormalizationProps.txt'), 'Full_Composition_Exclusion'):
        fce.update(range(a_, b_ + 1))
    dkeys, dpool, dvals = [], [], []
    for c in sorted(dmap):
        cf, kf = full(c, False), full(c, True)
        for kind, v in ((0, cf), (1, kf)):
            if v == [c] or (kind == 1 and v == cf):
                continue  # NFKD falls back to the canonical entry
            assert len(v) < 32
            dkeys.append(c << 1 | kind)
            dvals.append(len(dpool) << 5 | len(v))
            dpool.extend(v)
    comp = sorted((v[1][0] << 21 | v[1][1], c) for c, v in dmap.items() if not v[0] and len(v[1]) == 2 and c not in fce)
    norm_max = max(v & 31 for v in dvals)

    def special_blob(d):
        out = []
        for c in sorted(d):
            v = d[c]
            out += [c, len(v)] + v + [0] * (3 - len(v))
        return out

    # ---- \p{} sets ----
    dgc = all_props(find(ucd, 'DerivedGeneralCategory.txt'))
    gc_alias, gc_groups = {}, {}
    sc_alias = {}  # every alias -> long name
    for line in open(find(ucd, 'PropertyValueAliases.txt'), encoding='utf-8'):
        body, _, comment = line.partition('#')
        body = body.strip()
        if not body:
            continue
        f = [x.strip() for x in body.split(';')]
        if f[0] == 'gc':
            for n in f[1:]:
                gc_alias[n] = f[1]
            if '|' in comment:
                gc_groups[f[1]] = [x.strip() for x in comment.split('|')]
        elif f[0] == 'sc':
            for n in f[1:]:
                sc_alias[n] = f[2]
    gc_sets = {}
    for short in set(gc_alias.values()):
        if short in gc_groups:
            rs = []
            for m in gc_groups[short]:
                rs += dgc.get(m, [])
            gc_sets[short] = merge(rs)
        else:
            gc_sets[short] = dgc.get(short, [])
    scripts = all_props(find(ucd, 'Scripts.txt'))
    covered = merge([r for v in scripts.values() for r in v])
    unknown, prev = [], 0
    for a, b in covered:
        if a > prev:
            unknown.append((prev, a - 1))
        prev = b + 1
    if prev <= 0x10FFFF:
        unknown.append((prev, 0x10FFFF))
    scripts['Unknown'] = unknown
    scx_cps = {}
    for line in open(find(ucd, 'ScriptExtensions.txt'), encoding='utf-8'):
        line = line.split('#')[0].strip()
        if not line:
            continue
        f = [x.strip() for x in line.split(';')]
        a, _, b = f[0].partition('..')
        for c in range(int(a, 16), int(b or a, 16) + 1):
            scx_cps[c] = [sc_alias[x] for x in f[1].split()]
    scx_sets = {}
    listed = ranges_from_set(scx_cps)
    for long_name, rs in scripts.items():
        cps = set()
        for a, b in rs:
            for c in range(a, b + 1):
                if c not in scx_cps:
                    cps.add(c)
        scx_sets[long_name] = cps
    for c, lst in scx_cps.items():
        for n in lst:
            scx_sets.setdefault(n, set()).add(c)
    scx_sets = {k: ranges_from_set(v) for k, v in scx_sets.items()}
    binary = {}
    for fname in ('DerivedCoreProperties.txt', 'PropList.txt', 'DerivedBinaryProperties.txt',
                  'DerivedNormalizationProps.txt', 'emoji-data.txt'):
        for k, v in all_props(find(ucd, fname)).items():
            binary.setdefault(k, v)
    binary['Any'] = [(0, 0x10FFFF)]
    binary['ASCII'] = [(0, 0x7F)]
    cn = gc_sets['Cn']
    assigned, prev = [], 0
    for a, b in cn:
        if a > prev:
            assigned.append((prev, a - 1))
        prev = b + 1
    if prev <= 0x10FFFF:
        assigned.append((prev, 0x10FFFF))
    binary['Assigned'] = assigned
    bin_alias = {}
    for e in BINARY:
        ns = e.split(':')
        for n in ns:
            bin_alias[n] = ns[0]

    # ---- properties of strings (emoji-sequences.txt, emoji-zwj-sequences.txt) ----
    str_cps, str_seqs = {}, {}
    for fname in ('emoji-sequences.txt', 'emoji-zwj-sequences.txt'):
        for line in open(find(ucd, fname), encoding='utf-8'):
            line = line.split('#')[0].strip()
            if not line:
                continue
            f = [x.strip() for x in line.split(';')]
            if f[1] not in STRINGS:
                sys.exit('unknown property of strings ' + f[1])
            if '..' in f[0]:
                a, _, b = f[0].partition('..')
                str_cps.setdefault(f[1], set()).update(range(int(a, 16), int(b, 16) + 1))
                continue
            cps = tuple(int(x, 16) for x in f[0].split())
            if len(cps) == 1:
                str_cps.setdefault(f[1], set()).add(cps[0])
            else:
                str_seqs.setdefault(f[1], set()).add(cps)
    # RGI_Emoji (ED-27) is the union of the others
    for n in STRINGS[:-1]:
        if n not in str_cps and n not in str_seqs:
            sys.exit('no data for ' + n)
        str_cps.setdefault('RGI_Emoji', set()).update(str_cps.get(n, ()))
        str_seqs.setdefault('RGI_Emoji', set()).update(str_seqs.get(n, ()))
    STR_MAX = 16  # js_ustr_next's buffer
    strblob = bytearray(b'\0')  # offset 0: no strings

    def put_strings(seqs):
        # varint count, then per string (sorted): the length of the prefix it shares with
        # the previous one, the length of the rest, the rest's code points
        seqs = sorted(seqs)
        off = len(strblob)
        strblob.extend(varint(len(seqs)))
        prev = ()
        for s in seqs:
            if len(s) > STR_MAX:
                sys.exit('string longer than %d code points' % STR_MAX)
            k = 0
            while k < len(s) and k < len(prev) and s[k] == prev[k]:
                k += 1
            strblob.extend(varint(k))
            strblob.extend(varint(len(s) - k))
            for c in s[k:]:
                strblob.extend(varint(c))
            prev = s
        return off

    setblob = bytearray(b'\0')  # offset 0: the empty set
    set_off, scx_off, str_off = [], [], []
    cache = {}

    def put(rs):
        e = encode_set(rs)
        if e not in cache:
            cache[e] = len(setblob)
            setblob.extend(e)
        return cache[e]

    for k in keys:
        kind = names[k]
        so, xo, to = 0, 0, 0
        if kind == 4:
            so = put(ranges_from_set(str_cps.get(k, ())))
            to = put_strings(str_seqs.get(k, ()))
        elif kind == 1:
            long_name = bin_alias[k]
            if long_name not in binary:
                sys.exit('no data for binary property ' + long_name)
            so = put(binary[long_name])
        elif kind == 2:
            so = put(gc_sets[gc_alias[k[3:]]])
        elif kind == 3:
            ln = sc_alias[k[3:]]
            so = put(scripts.get(ln, []))
            xo = put(scx_sets.get(ln, []))
        set_off.append(so)
        scx_off.append(xo)
        str_off.append(to)

    blob = ''.join(k + '\0' for k in keys)
    offs, o = [], 0
    for k in keys:
        offs.append(o)
        o += len(k) + 1

    with open(out, 'w', encoding='utf-8', newline='\n') as f:
        f.write('// Generated by tools/js_test/mkunicode.py from the Unicode %s\n' % UNICODE_VERSION)
        f.write('// Character Database (make jsdata). Do not edit.\n#pragma once\n#include <stdint.h>\n\n')
        f.write('#define JS_UNICODE_VERSION "%s"\n\n' % UNICODE_VERSION)
        f.write('// Inclusive code point ranges, sorted, from U+0080 (ASCII is handled inline).\n')
        f.write(table('js_id_start_tab', ids))
        f.write(table('js_id_continue_tab', idc))
        f.write(table('js_space_zs', zs))
        f.write('\n// \\p{} names, sorted (strcmp): binary properties and properties of strings\n')
        f.write('// as they are, General_Category values as "gc=<v>", Script values as "sc=<v>".\n')
        f.write('#define JS_UPROP_COUNT %d\n' % len(keys))
        f.write('static const char js_uprop_blob[%d] =\n' % (len(blob) + 1))
        for i in range(0, len(keys), 6):
            f.write('    "%s"\n' % ''.join(k + '\\0' for k in keys[i:i + 6]))
        f.write('    ;\n')
        f.write('static const uint32_t js_uprop_off[%d] = {%s};\n' % (len(keys), ','.join(map(str, offs))))
        f.write('static const uint8_t js_uprop_kind_tab[%d] = {%s};\n' % (len(keys), ','.join(str(names[k]) for k in keys)))
        f.write('\n// Each name\'s code point set (Script values: Script, then Script_Extensions) as an\n')
        f.write('// offset into js_uset_blob: a varint count, then per range the gap from the previous\n')
        f.write('// range\'s end + 1 and the length - 1. Offset 0 is the empty set. For a property\n')
        f.write('// of strings it is the set of its single code points.\n')
        f.write('static const uint32_t js_uprop_set[%d] = {%s};\n' % (len(keys), ','.join(map(str, set_off))))
        f.write('static const uint32_t js_uprop_scx[%d] = {%s};\n' % (len(keys), ','.join(map(str, scx_off))))
        f.write('static const uint8_t js_uset_blob[%d] = {\n' % len(setblob))
        for i in range(0, len(setblob), 24):
            f.write('    %s,\n' % ','.join(str(x) for x in setblob[i:i + 24]))
        f.write('};\n')
        f.write('\n// A property of strings\' strings of 2+ code points (emoji-sequences.txt,\n')
        f.write('// emoji-zwj-sequences.txt; RGI_Emoji is the union) as an offset into js_ustr_blob:\n')
        f.write('// a varint count, then per string, sorted: the length of the prefix it shares with\n')
        f.write('// the previous string, the length of the rest and its code points, all varints.\n')
        f.write('#define JS_USTR_MAX %d\n' % STR_MAX)
        f.write('static const uint32_t js_uprop_str[%d] = {%s};\n' % (len(keys), ','.join(map(str, str_off))))
        f.write('static const uint8_t js_ustr_blob[%d] = {\n' % len(strblob))
        for i in range(0, len(strblob), 24):
            f.write('    %s,\n' % ','.join(str(x) for x in strblob[i:i + 24]))
        f.write('};\n')
        f.write('\n// Case mappings as runs: start, count << 8 | stride, delta - the code points\n')
        f.write('// start + k * stride (k < count) map to themselves + delta.\n')
        f.write(run_table('js_case_upper', sorted(upper.items())))
        f.write(run_table('js_case_lower', sorted(lower.items())))
        f.write(run_table('js_case_fold', sorted(fold.items())))
        f.write('// RegExp Canonicalize without u / v (code units)\n')
        f.write(run_table('js_re_canon', canon))
        f.write('\n// SpecialCasing\'s unconditional mappings that differ from the simple ones:\n')
        f.write('// code point, length, up to 3 code points.\n')
        for nm, d in (('js_special_upper', sp_upper), ('js_special_lower', sp_lower)):
            b = special_blob(d)
            f.write('static const uint32_t %s[%d] = {%s};\n' % (nm, len(b), ','.join('0x%X' % x for x in b)))
        f.write('\n// Normalization: nonzero canonical combining classes (code point << 8 | ccc),\n')
        f.write('// full decompositions (key code point << 1 | 1 for compatibility ones that differ\n')
        f.write('// from the canonical one, value offset into js_norm_dpool << 5 | length) and the\n')
        f.write('// primary composites (first << 21 | second -> composite). Hangul is algorithmic.\n')
        f.write('#define JS_NORM_MAX %d\n' % norm_max)
        for nm, typ, arr in (('js_norm_ccc', 'uint32_t', sorted(c << 8 | v for c, v in ccc.items())),
                             ('js_norm_dkey', 'uint32_t', dkeys), ('js_norm_dval', 'uint32_t', dvals),
                             ('js_norm_dpool', 'uint32_t', dpool), ('js_norm_comp_key', 'uint64_t', [k for k, _ in comp]),
                             ('js_norm_comp_val', 'uint32_t', [v for _, v in comp])):
            f.write('static const %s %s[%d] = {\n' % (typ, nm, len(arr)))
            for i in range(0, len(arr), 12):
                f.write('    %s,\n' % ','.join('0x%X' % x for x in arr[i:i + 12]))
            f.write('};\n')


main()
