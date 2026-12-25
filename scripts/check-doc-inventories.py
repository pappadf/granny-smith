#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) pappadf
"""Docs that list a directory's contents name everything in it.

Each check pairs a set of tracked files with the document that inventories
them, and fails for every file the document does not mention by name:

    tests/unit/support/stub_*.c       tests/unit/README.md (the stub table)
    tests/e2e/web2-specs/*.spec.ts    tests/e2e/README.md (the spec tree)
    docs/reference/hardware/*.md      docs/reference/hardware/README.md (the index)

A name counts when it appears as a whole token (so `stub_cpu.c` is not
satisfied by `stub_cpu_x.c`), in backticks or not.

Usage: scripts/check-doc-inventories.py      Exit: 0 clean, 1 drift.
"""

import os
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "lib"))
import repo  # the tracked-file listing

# (pattern of tracked files, the document that must name each one)
INVENTORIES = [
    ("tests/unit/support/stub_*.c", "tests/unit/README.md"),
    ("tests/e2e/web2-specs/*.spec.ts", "tests/e2e/README.md"),
    # git's pathspec `*` crosses directories: every page under hardware/
    ("docs/reference/hardware/*.md", "docs/reference/hardware/README.md"),
]


def tracked(pattern):
    return repo.tracked(pattern)


def main():
    missing = []
    for pattern, doc in INVENTORIES:
        with open(doc, encoding="utf-8") as f:
            text = f.read()
        files = tracked(pattern)
        if not files:
            missing.append(f"{pattern}: matches no tracked file (stale inventory entry?)")
        for path in files:
            if path == doc:
                continue  # the index does not list itself
            name = os.path.basename(path)
            if not re.search(r"(?<![\w.-])" + re.escape(name) + r"(?![\w.-])", text):
                missing.append(f"{doc}: does not name `{name}` ({path})")
    for m in missing:
        print(m)
    if missing:
        print(f"\n{len(missing)} inventory gap(s): add each file to its document.")
        return 1
    print("doc inventories ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
