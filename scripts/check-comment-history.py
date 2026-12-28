#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) pappadf
"""Comments say what the code is and why, not its history (STYLE_GUIDE.md).

STYLE_GUIDE.md "Comments": a comment describes the code as it is and the
reason for it.  What the code used to do, when or why it changed, which
review finding or pull request changed it, and what was removed belong in
git and the pull request, not in the source.  This check reads the comments
(only the comments) of the tracked sources under src/, tests/, scripts/,
app/ and .github/, and of the build files, and reports the common
phrasings of history narration:

  "used to <verb>"           (not the passive "is used to <verb>")
  "previously", "formerly", "originally", "historically"
  "the old code", "the old path", ...
  "PR #123", "issue #123", "(#123)"
  a review finding ID        (CORE-005, BUG-004, E1-23, S1018-04, ...)

A comment that has to use one of these phrasings for what the code is (a
ROM routine that "previously" set a flag, a register named PR) says so with
    // lint-ok: comment-history: <reason>
(or `# lint-ok: ...`, `-- lint-ok: ...`) on the line or alone on the line
above it.

Third-party code and test data are not checked.

Usage: scripts/check-comment-history.py [paths...]   Exit: 0 clean, 1 found.
"""

import os
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "lib"))
import repo  # noqa: E402

CHECK = "comment-history"
ROOT = str(repo.ROOT)

DIRS = ("src", "tests", "scripts", "app", ".github")
SKIP = ("third-party/", "tests/data/", "/node_modules/",
        "scripts/check-comment-history.py")  # its own docstring names the phrasings

# File kinds by comment syntax.
C_LIKE = (".c", ".h", ".ts", ".js", ".mjs", ".cjs", ".css", ".svelte", ".s", ".S")
HASH = (".py", ".sh", ".mk", ".yml", ".yaml", ".cmake")
LUA = (".lua",)
HASH_NAMES = ("Makefile", "CMakeLists.txt")

# Review-finding prefixes (the ID shape is PREFIX-NNN).
REVIEW_IDS = (
    "AVG BUG BUS CORE COREG CPU68 CPU68G DBG DBGG DBUS DC68 DFMT DGUI DHW "
    "DMCU DOCI DOCR DPDM DTNT IMP JIT LIB LIBG M68 M68G MPPC MRTG NET NETG "
    "NUBUS PAUD PCI PER PERG PIO PPC PSTOR R128G STOR STORG TNTG V2G VPR XC"
).split()

PATTERNS = [
    # Not the passive "is used to <verb>", not a purpose clause opening a
    # sentence or following punctuation ("Used to detect ...", "the PC: used
    # to detect ..."), not a pointer or field (`*used`).
    ("used to", re.compile(
        r"(?<!\bis )(?<!\bare )(?<!\bbe )(?<!\bbeen )(?<!\bbeing )(?<!\bwas )"
        r"(?<!\bwere )(?<!\bget )(?<!\bgets )(?<!\bgot )(?<!\bonly )"
        r"(?<!\bthat's )(?<!\bit's )(?<!\balso )(?<![*&>._])"
        r"(?<![-.:;,(\u2014] )(?<![-:;,(\u2014])(?<!^)\bused to\b(?! be used)")),
    ("previously", re.compile(r"\b(previously|formerly|originally|historically)\b", re.I)),
    ("the old code", re.compile(
        r"\bthe old (code|path|version|implementation|behaviou?r|scheme|approach|"
        r"design|loop|logic)\b", re.I)),
    ("PR number", re.compile(r"\b(PR|pull request|issue)\s*#\d+", re.I)),
    ("issue number", re.compile(r"\(\s*#\d{2,4}\b|[,;]\s*#\d{2,4}\s*\)")),
    ("review ID", re.compile(
        r"\b((" + "|".join(REVIEW_IDS) + r")-\d{3}|E\d{1,2}-\d{2}|S1018-\d+)\b")),
]

LINT_OK = re.compile(r"(//|#|--|/\*|<!--)\s*lint-ok:\s*([\w-]+)\s*:\s*(\S.*)?$")


def kind(path):
    base = os.path.basename(path)
    if base.startswith(HASH_NAMES) or path.endswith(HASH):
        return "hash"
    if path.endswith(C_LIKE):
        return "c"
    if path.endswith(LUA):
        return "lua"
    return None


def files(paths):
    if paths:
        return [p for p in paths if kind(p)]
    out = []
    for p in repo.tracked(cwd=ROOT):
        if any(s in p or p.startswith(s) for s in SKIP):
            continue
        top = p.split("/", 1)[0]
        if top in DIRS or ("/" not in p and kind(p)):
            if kind(p):
                out.append(p)
    return sorted(out)


def comments_c(text, html=False):
    """`text` with everything but comments blanked (newlines kept)."""
    out = [" " if ch != "\n" else "\n" for ch in text]
    i, n = 0, len(text)

    def keep(a, b):
        for k in range(a, b):
            out[k] = text[k]

    while i < n:
        c = text[i]
        if text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            keep(i, j)
            i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            keep(i, j)
            i = j
        elif html and text.startswith("<!--", i):
            j = text.find("-->", i + 4)
            j = n if j < 0 else j + 3
            keep(i, j)
            i = j
        elif c in "\"'`":
            j = i + 1
            while j < n and text[j] != c and (c == "`" or text[j] != "\n"):
                j += 2 if text[j] == "\\" else 1
            i = j + 1
        else:
            i += 1
    return "".join(out)


def comments_lua(text):
    out = [" " if ch != "\n" else "\n" for ch in text]
    i, n = 0, len(text)

    def keep(a, b):
        for k in range(a, b):
            out[k] = text[k]

    while i < n:
        c = text[i]
        if text.startswith("--", i):
            m = re.match(r"--\[(=*)\[", text[i:])
            if m:
                close = "]" + m.group(1) + "]"
                j = text.find(close, i)
                j = n if j < 0 else j + len(close)
            else:
                j = text.find("\n", i)
                j = n if j < 0 else j
            keep(i, j)
            i = j
        elif text.startswith("[[", i) or re.match(r"\[=+\[", text[i:i + 8]):
            m = re.match(r"\[(=*)\[", text[i:])
            close = "]" + m.group(1) + "]"
            j = text.find(close, i)
            i = n if j < 0 else j + len(close)
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            i = j + 1
        else:
            i += 1
    return "".join(out)


def comments_hash(text, python=False):
    out = [" " if ch != "\n" else "\n" for ch in text]
    i, n = 0, len(text)

    def keep(a, b):
        for k in range(a, b):
            out[k] = text[k]

    while i < n:
        c = text[i]
        if python and (text.startswith('"""', i) or text.startswith("'''", i)):
            q = text[i:i + 3]
            j = text.find(q, i + 3)
            j = n if j < 0 else j + 3
            keep(i, j)  # docstrings read as comments
            i = j
        elif c == "#" and (i == 0 or text[i - 1] in " \t\n("):
            j = text.find("\n", i)
            j = n if j < 0 else j
            keep(i, j)
            i = j
        elif c in "\"'" and python:
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            i = j + 1
        else:
            i += 1
    return "".join(out)


def comments(path, text):
    k = kind(path)
    if k == "c":
        return comments_c(text, html=path.endswith(".svelte"))
    if k == "lua":
        return comments_lua(text)
    return comments_hash(text, python=path.endswith(".py"))


def exempt(lines, idx):
    for k, own in ((idx, True), (idx - 1, False)):
        if k < 0 or k >= len(lines):
            continue
        m = LINT_OK.search(lines[k])
        if not m or m.group(2) != CHECK or not m.group(3):
            continue
        if own or LINT_OK.match(lines[k].strip()):
            return True
    return False


MARKER = re.compile(r"^\s*(//+|/\*+|\*+/?|#+|--+(\[=*\[)?|<!--)?\s*")


def violations(path, patterns=PATTERNS):
    """The history phrasings in `path`'s comments.  Consecutive comment lines
    are read as one text (a phrase can wrap), with their markers removed."""
    try:
        with open(os.path.join(ROOT, path), encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError:
        return []
    lines = text.split("\n")
    com = comments(path, text).split("\n")
    found = []
    i = 0
    while i < len(com):
        if not com[i].strip():
            i += 1
            continue
        j = i
        parts, starts = [], []
        pos = 0
        while j < len(com) and com[j].strip():
            body = MARKER.sub("", com[j], count=1).rstrip()
            starts.append(pos)
            parts.append(body)
            pos += len(body) + 1
            j += 1
        block = " ".join(parts)
        hit = set()
        for name, rx in patterns:
            for m in rx.finditer(block):
                k = max(n for n, s in enumerate(starts) if s <= m.start())
                if k in hit or exempt(lines, i + k):
                    continue
                hit.add(k)
                found.append((path, i + k + 1, name, lines[i + k].strip()))
        i = j
    return sorted(found)


def main(argv):
    bad = []
    for p in files(argv[1:]):
        bad += violations(p)
    for path, line, name, src in bad:
        print(f"{path}:{line}: history in a comment ({name}): {src[:100]}")
    if bad:
        print(f"\n{len(bad)} comment(s) narrate history; state what the code is "
              "and why (STYLE_GUIDE.md \"Comments\"), or mark a true use with "
              f"`lint-ok: {CHECK}: <reason>`.", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
