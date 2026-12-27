#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) pappadf
"""Directory edges inside src/core: an allow-list, so a new one is deliberate.

The include path is flat (src/sources.mk puts every source directory on it),
so any file can include any header by its basename and the compiler sees no
layering at all.  This check gives the directories of src/core one: every
quoted #include of a file under src/core is resolved to the header it names
(the includer's own directory first, then the include path's order, as the
compiler searches), and the edge "<includer's area> -> <header's area>" must
be listed in tests/integration/core-layering/allowed-edges.txt.  An area is
the first directory under src/core (`memory`, `peripherals`, `cpu`, ...), or
`.` for the files at its root.

An edge that is not listed fails the check: adding a dependency between two
areas is an edit to the list, reviewed like any other.  A listed edge that
the tree no longer has fails it too (a stale entry would silently allow the
edge back): removing one is the same edit the other way.

    scripts/check-layering.py            check (exit 1 on a difference)
    scripts/check-layering.py --update   rewrite the list from the tree
    scripts/check-layering.py --why A B  the includes that make edge A -> B

Includes of headers outside src/core (src/machines, the platform, the codec
and peeler libraries, libc) are not edges here; core-layering/run.sh checks
that core includes no machine header.
"""

import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CORE = os.path.join(ROOT, "src", "core")
SOURCES_MK = os.path.join(ROOT, "src", "sources.mk")
ALLOWED = os.path.join(ROOT, "tests", "integration", "core-layering", "allowed-edges.txt")

INCLUDE = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.M)


def include_dirs():
    # The core directories of the include path, in sources.mk's order.
    dirs = []
    text = open(SOURCES_MK, encoding="utf-8").read()
    for m in re.finditer(r"-I\$\(CORE_DIR\)(/[\w/]*)?", text):
        sub = (m.group(1) or "").lstrip("/")
        d = os.path.join(CORE, sub) if sub else CORE
        if d not in dirs:
            dirs.append(d)
    return dirs


def area(path):
    rel = os.path.relpath(path, CORE).replace(os.sep, "/")
    return rel.split("/")[0] if "/" in rel else "."


def resolve(name, includer, dirs):
    # The header `name` as the compiler finds it: beside the includer, then
    # along the include path.  None when it is not under src/core.
    for d in [os.path.dirname(includer)] + dirs:
        p = os.path.normpath(os.path.join(d, name))
        if os.path.isfile(p):
            return p if p.startswith(CORE + os.sep) else None
    return None


def edges():
    dirs = include_dirs()
    found = {}
    for top, _, files in os.walk(CORE):
        for f in sorted(files):
            if not f.endswith((".c", ".h")):
                continue
            path = os.path.join(top, f)
            text = open(path, encoding="utf-8", errors="replace").read()
            for m in INCLUDE.finditer(text):
                hdr = resolve(m.group(1), path, dirs)
                if not hdr:
                    continue
                a, b = area(path), area(hdr)
                if a != b:
                    found.setdefault((a, b), []).append(
                        (os.path.relpath(path, ROOT), m.group(1)))
    return found


def read_allowed():
    allowed = set()
    with open(ALLOWED, encoding="utf-8") as f:
        for line in f:
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            a, _, b = line.partition("->")
            allowed.add((a.strip(), b.strip()))
    return allowed


HEADER = """# The directory edges inside src/core that are allowed (scripts/check-layering.py).
# One "<area> -> <area>" per line; an area is the first directory under src/core,
# or `.` for its root files.  A new edge is a deliberate edit here; so is the
# removal of one the tree no longer has (the check fails on either difference).
"""


def main(argv):
    found = edges()
    if "--why" in argv:
        i = argv.index("--why")
        key = (argv[i + 1], argv[i + 2])
        for f, h in found.get(key, []):
            print(f"{f}: #include \"{h}\"")
        return 0
    if "--update" in argv:
        with open(ALLOWED, "w", encoding="utf-8") as f:
            f.write(HEADER)
            for a, b in sorted(found):
                f.write(f"{a} -> {b}\n")
        print(f"check-layering: wrote {len(found)} edges to {os.path.relpath(ALLOWED, ROOT)}")
        return 0
    allowed = read_allowed()
    new = sorted(set(found) - allowed)
    stale = sorted(allowed - set(found))
    for a, b in new:
        print(f"NEW EDGE: src/core/{a} -> src/core/{b} (not in allowed-edges.txt):")
        for f, h in found[(a, b)][:5]:
            print(f"    {f}: #include \"{h}\"")
    for a, b in stale:
        print(f"STALE EDGE: {a} -> {b} is listed but no include makes it; remove the line")
    if new or stale:
        print("check-layering: FAILED -- edit tests/integration/core-layering/allowed-edges.txt "
              "deliberately (scripts/check-layering.py --update rewrites it from the tree)")
        return 1
    print(f"check-layering: OK -- {len(found)} directory edges inside src/core, all allowed")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
