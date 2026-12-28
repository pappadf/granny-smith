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
   the machine-readable marker (a `partial` page likewise carries both of
   its own), and its R5 structure holds: exactly one H1,
   `##` sections numbered (`## 3. Title`), `## References` as the last
   section.

4. R5 layout, every page (docs/notes/ excepted: dated logs, frozen) —
   exactly one H1; every `##` heading numbered (`## 3. Title`), lettered
   (`## Appendix A. Title`), `## Contents` or `## References`; every `###`
   compound-numbered under its section (`### 3.2 Title` under `## 3.`,
   `### A.1 Title` under an appendix); `## References`, when present, the
   last `##` section.  A directory index (`README.md`) needs only the one
   H1.  Under docs/reference/ the template's two fixed sections are
   required too: a numbered `Open questions` section and `## References`.
   Fenced code is skipped.  Pages not yet normalized are listed in
   LAYOUT_BASELINE; the PR that normalizes one removes its entry, and an
   entry for a page that passes is itself an error.

5. Subsystem template, docs/internals/core/ and docs/internals/codec/
   (README.md excepted) — the paragraph before the first `##` names the
   owning `src/` files, and the numbered `##` sections are exactly the
   eight of the subsystem design doc template (docs/README.md), in order:
   1. Responsibilities & design, 2. Key types & files,
   3. Behaviour (any suffix: "/algorithms"), 4. Object-model / shell
   surface, 5. Checkpointing, 6. Testing, 7. Known debts, 8. See also.
   `and` may stand for `&`, and a title may carry a suffix after the
   keyword.  `## Contents`, appendices and `## References` are allowed
   around them.  Pages not yet on the template are listed in
   TEMPLATE_BASELINE, which may only shrink.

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
# A partial page: sourced content that does not yet meet R6 (docs/README.md,
# "Placeholder stubs").  Marker and banner go together, as for a stub.
PARTIAL_BANNER = re.compile(r"^> \*\*Partial\*\*", re.M)
PARTIAL_MARKER = re.compile(r"^<!-- gs-doc-status: partial -->\s*$", re.M)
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
    ("DOSBox", r"DOSBox"),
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
    # Rule 3 (Apple-source pointers), as found when the rule was added.  The
    # docs entries are other pages' pending cleanups; profile.md's and
    # bandit.md's phrase cites officially released source (the Lisa sources,
    # Darwin), which R2 allows, and stays.  The code-comment entries are the
    # source-file names the comment sweep removes.
    ("docs/reference/machines/compact/plus.md", "Apple source file"): 3,
    ("docs/reference/machines/lisa/profile.md", "Apple source phrase"): 1,
    ("docs/reference/machines/tnt/bandit.md", "Apple source phrase"): 1,
    ("src/core/network/afp_wire.h", "Apple source file"): 1,
    ("src/core/network/appletalk_server.c", "Apple source file"): 1,
    ("src/core/peripherals/iop_swim.c", "Apple source file"): 2,
    ("src/core/peripherals/nubus/vrom68k/ops_jmfb.s", "Apple source file"): 1,
    ("src/core/peripherals/scsi_53c96.c", "Apple source file"): 1,
}

ROOT_DOCS = ["README.md", "CONTRIBUTING.md", "USAGE.md", "AGENTS.md"]

# Rule 4: pages whose R5 layout is not normalized yet.  May only shrink.
LAYOUT_BASELINE = set()

# Rule 5: subsystem pages not yet on the 8-section template.  May only shrink.
TEMPLATE_BASELINE = set()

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
    has_pbanner = bool(PARTIAL_BANNER.search(text))
    has_pmarker = bool(PARTIAL_MARKER.search(text))
    if has_pbanner and not has_pmarker:
        yield f"{path}: partial banner without the machine-readable marker"
    if has_pmarker and not has_pbanner:
        yield f"{path}: partial marker without the banner"
    if has_marker and has_pmarker:
        yield f"{path}: a page is a stub or partial, not both"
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


H3 = re.compile(r"^###\s")
H2_OK = re.compile(r"^##\s+(?:(\d+)\.\s+\S|Appendix\s+([A-Z])\.\s+\S|Contents\s*$|References\s*$)")
H3_OK = re.compile(r"^###\s+(\d+|[A-Z])\.(\d+)\s+\S")
OPEN_Q = re.compile(r"^##\s+\d+\.\s+Open questions\s*$", re.I)


def layout_problems(path):
    """Rule 4: the R5 layout of one page, as a list of problems."""
    if path.startswith("docs/notes/") or not path.startswith("docs/"):
        return []
    with open(path, encoding="utf-8", errors="replace") as f:
        lines = f.read().splitlines()
    out, in_fence, h1, h2s, parent = [], False, 0, [], None
    index = os.path.basename(path) == "README.md"
    for n, line in enumerate(lines, 1):
        if FENCE.match(line):
            in_fence = not in_fence
            continue
        if in_fence:
            continue
        if H1.match(line):
            h1 += 1
        elif H2_ANY.match(line):
            h2s.append(line.strip())
            m = H2_OK.match(line)
            parent = (m.group(1) or m.group(2)) if m else None
            if not m and not index:
                out.append(f"{path}:{n}: unnumbered ## section: {line.strip()!r}")
        elif H3.match(line) and not index:
            m = H3_OK.match(line)
            if not m or (parent is not None and m.group(1) != parent):
                out.append(f"{path}:{n}: ### not numbered under its section: {line.strip()!r}")
    if h1 != 1:
        out.append(f"{path}: {h1} H1 headings, R5 wants exactly one")
    if "## References" in h2s and h2s[-1] != "## References":
        out.append(f"{path}: ## References is not the last ## section")
    if path.startswith("docs/reference/") and not index:
        if "## References" not in h2s:
            out.append(f"{path}: reference page without ## References")
        if not any(OPEN_Q.match(h) for h in h2s):
            out.append(f"{path}: reference page without a numbered Open questions section")
    return out


def layout_violations(path):
    problems = layout_problems(path)
    if path in LAYOUT_BASELINE:
        if not problems:
            yield f"{path}: passes the R5 layout check; remove it from LAYOUT_BASELINE"
        return
    yield from problems


TEMPLATE_ROOTS = ("docs/internals/core/", "docs/internals/codec/")
TEMPLATE = [
    ("Responsibilities & design", re.compile(r"Responsibilities (?:&|and) design\b")),
    ("Key types & files", re.compile(r"Key types (?:&|and) files\b")),
    ("Behaviour", re.compile(r"Behaviou?r\b")),
    ("Object-model / shell surface", re.compile(r"Object[- ]model\b")),
    ("Checkpointing", re.compile(r"Checkpointing\b")),
    ("Testing", re.compile(r"Testing\b")),
    ("Known debts", re.compile(r"Known debts\b")),
    ("See also", re.compile(r"See also\b")),
]
H2_NUMBERED = re.compile(r"^##\s+(\d+)\.\s+(.*\S)\s*$")


def template_problems(path):
    """Rule 5: the subsystem design doc template of one internals page."""
    if not path.startswith(TEMPLATE_ROOTS) or os.path.basename(path) == "README.md":
        return []
    with open(path, encoding="utf-8", errors="replace") as f:
        lines = f.read().splitlines()
    out, in_fence, titles, intro, seen_h2 = [], False, [], [], False
    for line in lines:
        if FENCE.match(line):
            in_fence = not in_fence
        elif not in_fence and H2_ANY.match(line):
            seen_h2 = True
            m = H2_NUMBERED.match(line)
            if m:
                titles.append(m.group(2))
            continue
        if not seen_h2:
            intro.append(line)
    if "src/" not in "\n".join(intro):
        out.append(f"{path}: the paragraph before the first ## section does not name the owning src/ files")
    want = [w for w, _ in TEMPLATE]
    if len(titles) != len(TEMPLATE) or not all(r.match(t) for t, (_, r) in zip(titles, TEMPLATE)):
        out.append(f"{path}: numbered sections {titles!r} are not the subsystem template {want!r}")
    return out


def template_violations(path):
    problems = template_problems(path)
    if path in TEMPLATE_BASELINE:
        if not problems:
            yield f"{path}: follows the subsystem template; remove it from TEMPLATE_BASELINE"
        return
    yield from problems


def main():
    bad = 0
    for path in scanned():
        for v in denylist_violations(path):
            print(v)
            bad += 1
        for v in stub_violations(path):
            print(v)
            bad += 1
        for v in layout_violations(path):
            print(v)
            bad += 1
        for v in template_violations(path):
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
