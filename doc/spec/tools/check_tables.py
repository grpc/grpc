#!/usr/bin/env python3
"""Check GFM tables under doc/spec: the header and delimiter rows must have the
same number of columns, and no body row may have more cells than the header
(usually an unescaped | in a cell)."""
import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # doc/spec
DELIM = re.compile(r"^\s*\|?\s*:?-+:?\s*(\|\s*:?-+:?\s*)*\|?\s*$")


def cells(line):
    s = line.strip()
    if s.startswith("|"):
        s = s[1:]
    if s.endswith("|") and not s.endswith("\\|"):
        s = s[:-1]
    return re.split(r"(?<!\\)\|", s)  # GFM splits on unescaped pipes, even in code spans


probs = []
for f in sorted(glob.glob(ROOT + "/**/*.md", recursive=True)):
    lines = open(f).read().splitlines()
    in_code = False
    i = 0
    while i < len(lines):
        if lines[i].lstrip().startswith(("```", "~~~")):
            in_code = not in_code
        if not in_code and i + 1 < len(lines) and "|" in lines[i] and DELIM.match(lines[i + 1]):
            h, d = len(cells(lines[i])), len(cells(lines[i + 1]))
            if h != d:
                probs.append(f"{f}:{i + 1}: header has {h} columns, delimiter has {d}")
            i += 2
            while i < len(lines) and lines[i].strip().startswith("|"):
                n = len(cells(lines[i]))
                if n > h:
                    probs.append(f"{f}:{i + 1}: row has {n} cells, header {h}: {lines[i][:90]}")
                i += 1
            continue
        i += 1

for p in probs:
    print(p)
print(len(probs), "problems")
sys.exit(bool(probs))
