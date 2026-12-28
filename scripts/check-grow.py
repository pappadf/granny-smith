#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) pappadf
"""Grow-by-doubling goes through gs_grow (src/core/vbuf.h).

STYLE_GUIDE.md "Other Conventions": an array that grows by doubling its
capacity calls gs_grow, which carries the overflow checks, rather than
writing the loop out.  This check reads every C file under src/ and reports
a realloc() whose neighbourhood (the 8 lines before it and the 6 after, in
the same function) doubles something: `x *= 2`, `x * 2`, `2 * x`, `x <<= 1`
or `x << 1`.

A site whose growth is not plain doubling (a clamp, a linear tail, parallel
arrays sharing one capacity, a stack-first buffer) says so with
    // lint-ok: grow: <reason>
on the realloc line or alone on the line above it.

The codec and peeler libraries (src/codec, src/peeler) build on their own,
without the core headers, and are not checked.

Usage: scripts/check-grow.py      Exit: 0 clean, 1 open-coded doubling found.
"""

import os
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "lib"))
import csource  # noqa: E402

CHECK = "grow"
REALLOC = re.compile(r"\brealloc\s*\(")
DOUBLE = re.compile(r"(\*=\s*2[uU]?\b|[\w)\]]\s*\*\s*2[uU]?\b(?!\s*\.)|(?<![\w.])2[uU]?\s*\*\s*[\w(]|<<=\s*1[uU]?\b|[\w)\]]\s*<<\s*1[uU]?\b)")
BEFORE, AFTER = 8, 6
# The helper itself, and the standalone libraries.
SKIP = ("src/core/vbuf.h", "src/codec/", "src/peeler/")


def function_bounds(code_lines, i):
    """The lines [lo, hi] of the window around line i (0-based) that stay in
    the same top-level function: a line starting with `}` or a non-blank
    character in column 0 ends it."""
    lo = i
    while lo > max(0, i - BEFORE):
        prev = code_lines[lo - 1]
        if prev[:1] not in ("", " ", "\t"):
            break
        lo -= 1
    hi = i
    while hi < min(len(code_lines) - 1, i + AFTER):
        nxt = code_lines[hi + 1]
        if nxt[:1] not in ("", " ", "\t"):
            break
        hi += 1
    return lo, hi


def violations(path):
    text = csource.read(path)
    code = csource.strip(text).split("\n")
    lines = text.split("\n")
    found = []
    for i, line in enumerate(code):
        if not REALLOC.search(line):
            continue
        lo, hi = function_bounds(code, i)
        if not any(DOUBLE.search(code[k]) for k in range(lo, hi + 1)):
            continue
        if csource.exempt(lines, i + 1, CHECK):
            continue
        found.append((path, i + 1))
    return found


def main(argv):
    bad = []
    for p in csource.c_files():
        if not p.startswith(SKIP):
            bad += violations(p)
    for path, line in bad:
        print(f"{path}:{line}: realloc beside a doubling: use gs_grow (src/core/vbuf.h), "
              "or say why not with `// lint-ok: grow: <reason>`")
    if bad:
        print(f"check-grow: FAILED -- {len(bad)} open-coded grow-by-doubling sites")
        return 1
    print("check-grow: OK -- every grow-by-doubling goes through gs_grow")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
