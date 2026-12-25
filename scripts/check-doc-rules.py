#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) pappadf
"""The docs content rules that are machine-checkable (docs/README.md, R1/R2).

Scanned: every tracked *.md under docs/, plus the root README.md,
CONTRIBUTING.md, USAGE.md and AGENTS.md; for the Apple-source rule (3)
also the comments of every tracked C and assembly file under src/.

Checked:

1. R1/R2 denylist — no naming or referencing other emulators, no leaked
   Apple source.  A hit fails unless it is covered by the BASELINE below
   (the known, not-yet-fixed violations — the PR that fixes one removes its
   entry) or carries an inline allow annotation on the same line:
   `<!-- lint-allow: SuperMario -->` suppresses that term on that line (the
   mechanism for Apple codenames, which R2 permits as names for ROMs,
   boards and projects).

2. Stub consistency — every placeholder stub carries both the banner and
   the machine-readable marker, and its R5 structure holds: exactly one H1,
   `##` sections numbered (`## 3. Title`), `## References` as the last
   section.  R5 layout for the tree at large is not linted yet: it lands
   doc-by-doc as existing pages are normalized (docs/README.md).

3. R2 Apple-source pointers — a doc or a code comment never points the
   reader at Apple source files: no source-file names (`HardwarePrivateEqu.a`,
   `SonoraDeclVideo.r`, `Internal/Asm/...`), and no "Apple's source" / "the
   System source" / "ROM software sources" / "source snapshot" /
   "open-sourced" phrasing.  These cannot be suppressed with lint-allow
   (the facts stay; the pointer goes).  Code fences are scanned too, since a
   verbatim listing is the same thing.  An R2 lint-allow (`SuperMario`,
   `leaked`) is also refused inside a `## References` section, where it
   would let a source citation through.  Legacy hits are counted in
   BASELINE like the denylist's.

Usage: scripts/check-doc-rules.py     Exit: 0 clean, 1 violations.
"""

import os
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "lib"))
import repo  # the tracked-file listing

BANNER = re.compile(r"^> 🚧 \*\*Placeholder\*\*", re.M)
MARKER = re.compile(r"^<!-- gs-doc-status: stub -->\s*$", re.M)
ALLOW = re.compile(r"<!--\s*lint-allow:\s*([^>]+?)\s*-->")

# Terms never allowed in docs prose (rule R1: standalone work; rule R2: no
# leaked source).  Word-bounded, case-insensitive.  The label is what a
# lint-allow annotation names.
DENYLIST = [
    ("MAME", r"MAME"),
    ("Basilisk", r"Basilisk"),
    ("SheepShaver", r"SheepShaver"),
    ("Mini vMac", r"Mini\s?v\s?Mac"),
    ("QEMU", r"QEMU"),
    ("PearPC", r"PearPC"),
    ("LisaEm", r"LisaEm"),
    ("PCE", r"PCE"),
    ("other emulator", r"other\semulators?"),
    ("leaked", r"leaked"),
    ("SuperMario", r"SuperMario"),
]
DENY = [(label, re.compile(r"(?<![A-Za-z0-9-])" + pat + r"(?![A-Za-z0-9-])", re.I))
        for label, pat in DENYLIST]

# Known violations, with the hit count each file is allowed until its fix
# lands (the PR that fixes a violation removes its baseline entry).  This is
# what makes the lint fail on NEW violations without failing on the old
# ones.  None of these may grow.
BASELINE = {
    ("docs/reference/machines/glue/se30.md", "MAME"): 1,
    ("docs/reference/machines/lisa/pram.md", "other emulator"): 1,
    # Rule 3 (Apple-source pointers), as found when the rule was added.  The
    # docs entries are other pages' pending cleanups; profile.md's and
    # bandit.md's phrase cites officially released source (the Lisa sources,
    # Darwin), which R2 allows, and stays.  The code-comment entries are the
    # source-file names the comment sweep removes.
    # These four reference pages are cleaned in another branch of the same
    # review (DTNT-025, DPDM-005); their rows go when that lands.
    ("docs/reference/machines/av/mace.md", "Apple source file"): 5,
    ("docs/reference/machines/av/mace.md", "Apple source phrase"): 1,
    ("docs/reference/machines/av/mace.md", "R2 lint-allow in References"): 1,
    ("docs/reference/machines/av/psc.md", "Apple source file"): 5,
    ("docs/reference/machines/av/psc.md", "Apple source phrase"): 1,
    ("docs/reference/machines/av/psc.md", "R2 lint-allow in References"): 1,
    ("docs/reference/machines/tnt/dbdma.md", "Apple source phrase"): 1,
    ("docs/reference/machines/tnt/dbdma.md", "R2 lint-allow in References"): 1,
    ("docs/reference/machines/tnt/grand-central.md", "Apple source file"): 2,
    ("docs/reference/machines/tnt/grand-central.md", "Apple source phrase"): 1,
    ("docs/reference/machines/tnt/grand-central.md", "R2 lint-allow in References"): 1,
    ("docs/internals/core/network/appletalk_server.md", "Apple source file"): 1,
    ("docs/internals/core/peripherals/cuda.md", "Apple source file"): 1,
    ("docs/internals/core/peripherals/sonic.md", "Apple source file"): 1,
    ("docs/reference/hardware/adb.md", "Apple source file"): 1,
    ("docs/reference/machines/compact/plus.md", "Apple source file"): 3,
    ("docs/reference/machines/iifx/iop.md", "Apple source phrase"): 1,
    ("docs/reference/machines/lisa/profile.md", "Apple source phrase"): 1,
    ("docs/reference/machines/mcu/q950.md", "Apple source phrase"): 1,
    ("docs/reference/machines/tnt/bandit.md", "Apple source phrase"): 1,
    ("src/codec/lib/dcmp.c", "Apple source file"): 2,
    ("src/codec/lib/dcmp.c", "Apple source phrase"): 4,
    ("src/core/network/afp_wire.h", "Apple source file"): 1,
    ("src/core/network/appletalk_server.c", "Apple source file"): 1,
    ("src/core/peripherals/adb.c", "Apple source file"): 2,
    ("src/core/peripherals/adb_mcu_link.h", "Apple source file"): 1,
    ("src/core/peripherals/cuda.c", "Apple source file"): 4,
    ("src/core/peripherals/cuda.h", "Apple source file"): 1,
    ("src/core/peripherals/egret.c", "Apple source file"): 1,
    ("src/core/peripherals/iop_swim.c", "Apple source file"): 2,
    ("src/core/peripherals/new_age.h", "Apple source file"): 1,
    ("src/core/peripherals/nubus/cards/display_card_24ac.c", "Apple source file"): 1,
    ("src/core/peripherals/nubus/cards/display_card_824gc.h", "Apple source file"): 1,
    ("src/core/peripherals/nubus/cards/display_card_824gc_qd.c", "Apple source file"): 16,
    ("src/core/peripherals/nubus/cards/jmfb.c", "Apple source file"): 1,
    ("src/core/peripherals/nubus/cards/jmfb.h", "Apple source file"): 4,
    ("src/core/peripherals/nubus/cards/mac_ii_video_card.c", "Apple source file"): 5,
    ("src/core/peripherals/nubus/cards/mac_ii_video_card.h", "Apple source file"): 1,
    ("src/core/peripherals/nubus/vrom68k/ops_jmfb.s", "Apple source file"): 1,
    ("src/core/peripherals/rtc.h", "Apple source file"): 1,
    ("src/core/peripherals/scsi_53c96.c", "Apple source file"): 1,
    ("src/core/peripherals/sonic.c", "Apple source file"): 3,
    ("src/machines/av/av.c", "Apple source file"): 1,
    ("src/machines/av/enet.c", "Apple source file"): 3,
    ("src/machines/av/psc.c", "Apple source file"): 1,
    ("src/machines/mcu/dafb.c", "Apple source file"): 7,
    ("src/machines/mcu/dafb.h", "Apple source file"): 2,
    ("src/machines/mcu/mcu.c", "Apple source file"): 5,
    ("src/machines/mcu/mcu.h", "Apple source file"): 2,
    ("src/machines/mcu/q900.c", "Apple source file"): 2,
    ("src/machines/mcu/q900_internal.h", "Apple source file"): 1,
    ("src/machines/mcu/q950.c", "Apple source file"): 1,
    ("src/machines/mcu/quadra040.c", "Apple source file"): 2,
    ("src/machines/mdu/builtin_rbv_video.c", "Apple source file"): 1,
    ("src/machines/mdu/iisi_internal.h", "Apple source file"): 1,
    ("src/machines/mdu/rbv.c", "Apple source file"): 1,
    ("src/machines/mdu/rbv.h", "Apple source file"): 1,
}

ROOT_DOCS = ["README.md", "CONTRIBUTING.md", "USAGE.md", "AGENTS.md"]

# Rule 3: pointers at Apple source.  Labels are what BASELINE keys on.
# A capitalised name ending in .a (assembly) or .r (Rez) is an Apple source
# file name; lower-case `scc.a`-style object paths do not match.
APPLE_SOURCE = [
    ("Apple source file", re.compile(
        r"(?<![\w./-])[A-Z][A-Za-z0-9_]*\.(?:a|r)(?![\w-])"
        r"|\b(?:Internal/(?:Asm|C|Pascal)|Interfaces/[ACP]Includes|OS/PPC|ProcessMgr|"
        r"Toolbox/AppleEventMgr|DeclData/DeclNet)/"
        r"|\bsys71src\b")),
    ("Apple source phrase", re.compile(
        r"Apple['’]s\s+(?:own\s+|internal\s+|ROM\s+|system[- ]software\s+)*sources?\b"
        r"|\bthe\s+System\s+source\b"
        r"|\bROM\s+software\s+sources?\b"
        r"|\bsource\s+snapshot\b"
        r"|\bsource\s+drop\b"
        r"|\bopen-sourced\b(?=[^.]{0,40}\b(?:Apple|System|Macintosh)\b)", re.I)),
]
R2_ALLOW_LABELS = {"SuperMario", "leaked"}
REFERENCES = re.compile(r"^##\s+References\s*$")
H2_ANY = re.compile(r"^##\s")

# Code comments: C/C++ `//` and `/* */`; assembly `;` (and `|`, `#` at
# line start) comments.
CODE_EXT_C = (".c", ".h", ".cpp", ".inc")
CODE_EXT_ASM = (".s", ".S", ".asm")

H1 = re.compile(r"^#(?!#)\s*\S")
H2 = re.compile(r"^##\s+(\S+)")
H2_NUM = re.compile(r"^##\s+\d+\.\s+\S")
FENCE = re.compile(r"^\s*(```|~~~)")


def scanned():
    return [p for p in repo.tracked("*.md") if p.startswith("docs/") or p in ROOT_DOCS]


def scanned_code():
    pats = ["*" + e for e in CODE_EXT_C + CODE_EXT_ASM]
    return [p for p in repo.tracked(*pats) if p.startswith("src/")]


def code_comments(path):
    """Yield (line number, comment text) for every comment in a source file."""
    with open(path, encoding="utf-8", errors="replace") as f:
        lines = f.readlines()
    if path.endswith(CODE_EXT_ASM):
        for n, line in enumerate(lines, 1):
            st = line.lstrip()
            if st.startswith(("#", "|", "*", "/*", "//")):
                yield n, st
            elif ";" in line:
                yield n, line.split(";", 1)[1]
        return
    in_block = False
    for n, line in enumerate(lines, 1):
        out = []
        i = 0
        in_str = None
        while i < len(line):
            if in_block:
                j = line.find("*/", i)
                if j < 0:
                    out.append(line[i:])
                    break
                out.append(line[i:j])
                in_block = False
                i = j + 2
                continue
            c = line[i]
            if in_str:
                if c == "\\":
                    i += 2
                    continue
                if c == in_str:
                    in_str = None
                i += 1
                continue
            if c in "\"'":
                in_str = c
            elif line.startswith("//", i):
                out.append(line[i + 2:])
                break
            elif line.startswith("/*", i):
                in_block = True
                i += 2
                continue
            i += 1
        if out:
            yield n, " ".join(out)


def count_violations(path, counts, first_line):
    for label, total in sorted(counts.items()):
        if BASELINE.get((path, label), 0) < total:
            yield f"{path}:{first_line[label]}: {label} " \
                  f"({total} hits, {BASELINE.get((path, label), 0)} allowed) (rule R2: " \
                  f"state the fact, do not point at Apple source)" \
                  if label in dict(APPLE_SOURCE) or label == "R2 lint-allow in References" else \
                  f"{path}:{first_line[label]}: denylist term '{label}' " \
                  f"({total} hits, {BASELINE.get((path, label), 0)} allowed) (rule R1/R2)"


def apple_source_hits(text):
    for label, rx in APPLE_SOURCE:
        hits = len(rx.findall(text))
        if hits:
            yield label, hits


def code_violations(path):
    counts, first_line = {}, {}
    for n, text in code_comments(path):
        for label, hits in apple_source_hits(text):
            counts[label] = counts.get(label, 0) + hits
            first_line.setdefault(label, n)
    yield from count_violations(path, counts, first_line)


def denylist_violations(path):
    # Count hits per term across the file (skip fences and annotated lines),
    # then compare the totals against the baseline: a violation is any term
    # over its allowed count — or not in the baseline at all.
    with open(path, encoding="utf-8", errors="replace") as f:
        lines = f.readlines()
    in_fence = False
    in_refs = False
    counts = {}
    first_line = {}

    def hit(label, n, k=1):
        counts[label] = counts.get(label, 0) + k
        first_line.setdefault(label, n)

    for n, line in enumerate(lines, 1):
        if FENCE.match(line):
            in_fence = not in_fence
            continue
        m = ALLOW.search(line)
        allowed = {t.strip() for t in m.group(1).split(",")} if m else set()
        # count on the line with the annotation itself stripped out
        plain = ALLOW.sub("", line)
        # rule 3 scans fenced listings too, and ignores lint-allow
        for label, hits in apple_source_hits(plain):
            hit(label, n, hits)
        if in_fence:
            continue
        if H2_ANY.match(line):
            in_refs = bool(REFERENCES.match(line))
        if in_refs and allowed & R2_ALLOW_LABELS:
            hit("R2 lint-allow in References", n)
        for term, rx in DENY:
            if term in allowed:
                continue
            hits = len(rx.findall(plain))
            if hits:
                hit(term, n, hits)
    yield from count_violations(path, counts, first_line)


def stub_violations(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    has_banner = bool(BANNER.search(text))
    # both count only on their own line — a doc describing the stub format
    # (docs/README.md) mentions them in prose
    has_marker = bool(MARKER.search(text))
    if has_banner and not has_marker:
        yield f"{path}: stub banner without the machine-readable marker"
    if has_marker and not has_banner:
        yield f"{path}: stub marker without the banner"
    if not has_marker:
        return
    lines = text.splitlines()
    headings = [l for l in lines if l.startswith("#")]
    h1s = [l for l in headings if H1.match(l)]
    if len(h1s) != 1:
        yield f"{path}: stub must have exactly one H1, has {len(h1s)}"
    h2s = [l for l in headings if H2.match(l) and not l.startswith("## #")]
    for h in h2s:
        if not H2_NUM.match(h) and not h.startswith("## References"):
            yield f"{path}: unnumbered or malformed ## section in a stub: {h!r}"
    if not any(l.strip() == "## References" for l in lines):
        yield f"{path}: stub must end with a ## References section"
    else:
        last = [l for l in lines if l.strip() == "## References"][-1]
        tail = [l for l in lines[lines.index(last) + 1:] if l.strip().startswith("#")]
        if tail:
            yield f"{path}: ## References must be the final section"


def main():
    bad = 0
    for path in scanned():
        for v in denylist_violations(path):
            print(v)
            bad += 1
        for v in stub_violations(path):
            print(v)
            bad += 1
    for path in scanned_code():
        for v in code_violations(path):
            print(v)
            bad += 1
    if bad:
        print(f"\n{bad} docs rule violation(s): see docs/README.md (R1/R2/R5).")
        return 1
    print("docs rules ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
