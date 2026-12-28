#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) pappadf
"""csource.py -- reading C sources for the code lints (scripts/check-*.py).

The code lints (check-grow, check-return-status, check-global-names) match
patterns in C text.  They share three things, kept here:

  c_files()   the tracked .c/.h files under src/ (third-party excluded);
  strip()     the text with comments, string and character literals and
              preprocessor lines blanked out (lengths and newlines kept, so
              an offset still maps to the same line);
  exempt()    the per-site exception: a comment on the line, or alone on the
              line above it,
                  // lint-ok: <check>: <reason>
              names the check it silences and must give a reason.
"""

import os
import re

import repo

ROOT = str(repo.ROOT)

LINT_OK = re.compile(r"//\s*lint-ok:\s*([\w-]+)\s*:\s*(\S.*)?$")


def c_files(*dirs):
    """The tracked C sources and headers under `dirs` (default src/)."""
    dirs = dirs or ("src",)
    pats = [f"{d}/*.c" for d in dirs] + [f"{d}/*.h" for d in dirs]
    return sorted(p for p in repo.tracked(*pats, cwd=ROOT) if "third-party" not in p)


def read(rel):
    with open(os.path.join(ROOT, rel), encoding="utf-8", errors="replace") as f:
        return f.read()


def strip(text):
    """`text` with comments, literals and preprocessor lines blanked."""
    out = list(text)
    i, n = 0, len(text)
    bol = True  # at the start of a line (only blanks seen)

    def blank(a, b):
        for k in range(a, b):
            if out[k] != "\n":
                out[k] = " "

    while i < n:
        c = text[i]
        if c == "\n":
            bol = True
            i += 1
            continue
        if bol and c == "#":
            # A preprocessor line, with its backslash continuations.
            j = i
            while j < n:
                if text[j] == "\n" and text[j - 1] != "\\":
                    break
                j += 1
            blank(i, j)
            i = j
            continue
        if c in " \t":
            i += 1
            continue
        bol = False
        if text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            blank(i, j)
            i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            blank(i, j)
            i = j
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            blank(i + 1, min(j, n))
            i = j + 1
        else:
            i += 1
    return "".join(out)


def line_of(text, offset):
    return text.count("\n", 0, offset) + 1


def exempt(lines, lineno, check):
    """True when line `lineno` (1-based) of `lines` carries, or follows a
    line holding only, a `// lint-ok: <check>: <reason>` comment."""
    for k, own in ((lineno - 1, True), (lineno - 2, False)):
        if k < 0 or k >= len(lines):
            continue
        line = lines[k]
        m = LINT_OK.search(line)
        if not m or m.group(1) != check or not m.group(2):
            continue
        if own or line.strip().startswith("//"):
            return True
    return False
