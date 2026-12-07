#!/usr/bin/env python3
"""Annotate a megrecomp-run crash backtrace: replaces fn_XXXXXXXX with the original (demangled) symbol and source file.
usage:  megrecomp-run ... 2>&1 | python3 tools/symbolize.py <workdir>/data/function_manifest.csv"""
import csv, re, sys
man = {}
with open(sys.argv[1]) as f:
    for r in csv.DictReader(f): man[int(r['addr'], 16)] = (r['demangled'], r['source'].split('/')[-1])
for line in sys.stdin:
    t = re.match(r'(\[call\] |\[ret \]  )(\s*)0x([0-9a-f]{8})(.*)', line)      # --trace-fn output
    if t:
        d = man.get(int(t.group(3), 16))
        if d: line = f"{t.group(1)}{t.group(2)}{d[0][:80]}{t.group(4)}\n"
        sys.stdout.write(line); continue
    m = re.search(r'fn_([0-9a-f]{8})', line)
    if m:
        a = int(m.group(1), 16); d = man.get(a)
        if d: line = f"  0x{a:08x}  {d[0]}  [{d[1]}]\n"
    sys.stdout.write(line)
