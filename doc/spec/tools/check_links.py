#!/usr/bin/env python3
"""Check relative markdown links (target files and #anchors) under doc/spec.

Links inside fenced code blocks, inline code spans, and HTML comments are not
checked.
"""
import functools
import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # doc/spec
# [text](target) or [text](target "title"); the text may contain one level of [brackets].
LINK = re.compile(r"\[(?:[^\[\]]|\[[^\]]*\])*\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")


def lines(path):
    """Yield (line number, line) outside HTML comments and fenced code blocks."""
    text = re.sub(r"<!--.*?-->", lambda m: "\n" * m[0].count("\n"),
                  open(path, encoding="utf-8").read(), flags=re.S)
    fence = None
    for i, line in enumerate(text.splitlines(), 1):
        m = re.match(r"\s*(`{3,}|~{3,})", line)
        if m and (not fence or (m[1][0] == fence[0] and len(m[1]) >= len(fence))):
            fence = None if fence else m[1]
        elif not fence:
            yield i, line


def slug(heading):
    """GitHub's anchor for a heading."""
    h = re.sub(r"\[([^\]]*)\]\([^)]*\)", r"\1", heading.strip().lower())
    return re.sub(r"[^\w\- ]", "", h).replace(" ", "-")


@functools.cache
def anchors(path):
    out, seen = set(), {}
    for _, line in lines(path):
        m = re.match(r"(#{1,6})\s+(.*?)\s*#*\s*$", line)
        if m:
            s = slug(m[2])
            out.add(f"{s}-{seen[s]}" if s in seen else s)
            seen[s] = seen.get(s, 0) + 1
    return out


problems = 0
for f in sorted(glob.glob(ROOT + "/**/*.md", recursive=True)):
    rel = os.path.relpath(f, ROOT)
    for i, line in lines(f):
        for url in LINK.findall(re.sub(r"(`+).*?\1", "", line)):
            if re.match(r"^[a-z]+:", url):
                continue
            path, _, frag = url.partition("#")
            target = os.path.normpath(os.path.join(os.path.dirname(f), path)) if path else f
            if os.path.isdir(target):
                target = os.path.join(target, "README.md")
            if not os.path.isfile(target):
                print(f"{rel}:{i}: missing file: {url}")
                problems += 1
            elif frag and target.endswith(".md") and frag not in anchors(target):
                print(f"{rel}:{i}: missing anchor: {url}")
                problems += 1
print(f"{problems} problems")
sys.exit(1 if problems else 0)
