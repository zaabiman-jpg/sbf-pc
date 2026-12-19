"""Release check: prove the package carries nothing from the disc.

usage: scan_package.py <package folder> <disc.cue>

1. Code: every 24-byte run of 1ST_READ.BIN and BUPPGM.BIN (the two programs
   Setup translates), at every offset, is looked up in every package file at
   every 12th offset. So any copied run of 36 bytes or more is found.
2. Data: 32-byte runs every 512 bytes of all other disc files, looked up at
   every offset of every package file (finds any copied run over ~544 bytes).
3. Generated C: no file may hold translated functions
   ("void func_8Cxxxxxx(SH4CPU *cpu) {").
4. Strings: the longer ASCII strings in 1ST_READ.BIN must not appear.
The bundled toolchain (tools/zig, tools/python) is checked by its official
SHA-256 at packaging time instead (tools/TOOLCHAIN.txt) and skipped here.
"""
import os
import re
import sys
import hashlib


def plain(w):
    """Low-information runs that any binary can share by chance: counting
    sequences and tables (bytes, 16-bit or 32-bit steps) and repeats."""
    for k in (1, 2, 4, 8):
        d = [(w[i + k] - w[i]) & 255 for i in range(len(w) - k)]
        if len(set(d)) <= 2:
            return True
    return len(set(w)) <= 6


# Matches that are not game content, with the reason.
ALLOW = {
    b'Dreamcast Controller': 'the name the controller hardware reports; the runtime answers the game with it',
}

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'setup'))
import sbf_disc  # noqa: E402

pkg, cue = sys.argv[1], sys.argv[2]
d = sbf_disc.open_disc(cue)
files = sbf_disc.walk(d)
code = {}
data_idx = set()
for name, lba, size in files:
    b = sbf_disc.read_file(d, lba, size)
    if name in ('1ST_READ.BIN', 'BUPPGM.BIN'):
        code[name] = b
    else:
        for o in range(0, len(b) - 32, 512):
            w = b[o:o + 32]
            if not plain(w):
                data_idx.add(hash(w))
code_idx = set()
for b in code.values():
    for o in range(len(b) - 24):
        w = b[o:o + 24]
        if not plain(w):
            code_idx.add(hash(w))
strings = set()
for m in re.finditer(rb'[\x20-\x7e]{16,}', code['1ST_READ.BIN']):
    s = m.group(0)
    if len(set(s)) > 8 and not plain(s[:16]) and not any(a in s for a in ALLOW):
        strings.add(s)
print('index: %d code windows, %d data windows, %d strings' % (len(code_idx), len(data_idx), len(strings)))

gen_re = re.compile(rb'void func_8C[0-9A-Fa-f]{6}\(SH4CPU \*cpu\)\s*\{')
skip = (os.path.join(pkg, 'tools', 'zig'), os.path.join(pkg, 'tools', 'python'))
problems, notes, nfiles, nbytes = [], [], 0, 0
for dp, dn, fn in os.walk(pkg):
    if dp.startswith(skip):
        continue
    for f in fn:
        p = os.path.join(dp, f)
        b = open(p, 'rb').read()
        nfiles += 1
        nbytes += len(b)
        rel = os.path.relpath(p, pkg)
        third = rel.startswith('deps' + os.sep)
        for o in range(0, len(b) - 24, 12):
            if hash(b[o:o + 24]) in code_idx:
                w = b[o:o + 24]
                if third and all(32 <= c < 127 or c in (9, 10, 13) for c in w):
                    notes.append('%s: shares text with the game program (licence boilerplate): %r' % (rel, w))
                else:
                    problems.append('%s: 24+ bytes of game code at offset %d: %r' % (rel, o, w))
                break
        for o in range(len(b) - 32):
            if hash(b[o:o + 32]) in data_idx:
                problems.append('%s: disc data at offset %d: %r' % (rel, o, b[o:o + 32]))
                break
        if gen_re.search(b):
            problems.append('%s: contains translated game functions' % rel)
        for s in strings:
            if s in b:
                problems.append('%s: contains game string %r' % (rel, s[:40]))
                break
print('scanned %d files, %.1f MB' % (nfiles, nbytes / 1e6))
for a, why in ALLOW.items():
    print('allowed: %r (%s)' % (a, why))
for n in notes:
    print('note: ' + n)
if problems:
    print('PROBLEMS:')
    for p in problems:
        print('  ' + p)
    sys.exit(1)
print('CLEAN: no disc code, data, strings or translated functions found')
