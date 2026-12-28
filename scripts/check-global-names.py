#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) pappadf
"""`g_` names exactly the variables shared across files (STYLE_GUIDE.md).

STYLE_GUIDE.md "Naming Conventions": a variable with external linkage (a
file-scope definition without `static`, declared `extern` in a header) is
named `g_<name>`; a variable that is not -- a file-scope or function-local
`static` -- never takes `g_` (it takes `s_`).  This check reads every C file
under src/ and reports

  STATIC   a `static` variable named g_...  (rename it s_...)
  SHARED   a mutable file-scope definition without `static` whose name does
           not start with g_  (make it static, or name it g_...)

Constant objects (`const` tables, descriptors) are not variables and are
exempt from SHARED; objects that a declaring macro defines (LOG_GATE,
LOG_EVENT, ...) are named by that macro and are not seen here.  A site may
be excused with `// lint-ok: global-names: <reason>` on it or the line above.

Usage: scripts/check-global-names.py [--list]   Exit: 0 clean, 1 violations.
"""

import os
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "lib"))
import csource  # noqa: E402

CHECK = "global-names"
IDENT = re.compile(r"[A-Za-z_]\w*")
TOKEN = re.compile(r"[A-Za-z_]\w*|\d[\w.]*|->|\+\+|--|<<=|>>=|[<>=!+\-*/%&|^]=|&&|\|\||<<|>>|\S")
ATTR = re.compile(r"\b(__attribute__|__declspec|_Alignas|__thread|_Thread_local)\b")
SKIP_FIRST = {"typedef", "extern", "_Static_assert", "static_assert", "return", "asm", "__asm__"}
KEYWORDS = {
    "static", "const", "volatile", "inline", "unsigned", "signed", "int", "char", "short", "long", "float",
    "double", "void", "bool", "_Bool", "struct", "union", "enum", "register", "restrict", "__restrict",
    "_Atomic", "auto",
}


def statements(code):
    """(offset, text, scope_depth) for each declaration-like statement,
    with initializers and bodies cut out; `scope_depth` is 0 at file scope."""
    toks = [(m.start(), m.group()) for m in TOKEN.finditer(code)]
    out = []
    depth = 0
    stmt, start = [], None
    in_init = False
    i = 0
    while i < len(toks):
        off, t = toks[i]
        if start is None:
            start = off
        if t == "{":
            prev = stmt[-1] if stmt else ""
            words = [w for w in stmt if IDENT.fullmatch(w)]
            is_tag = bool(words) and (prev in ("struct", "union", "enum") or
                                      (len(stmt) >= 2 and stmt[-2] in ("struct", "union", "enum")))
            if in_init or is_tag:
                # An initializer or a struct body: skip it, keep the statement.
                level = 1
                i += 1
                while i < len(toks) and level:
                    if toks[i][1] == "{":
                        level += 1
                    elif toks[i][1] == "}":
                        level -= 1
                    i += 1
                stmt.append("{}")
                continue
            # A function or block body: what came before it is not a variable.
            depth += 1
            stmt, start, in_init = [], None, False
            i += 1
            continue
        if t == "}":
            depth = max(0, depth - 1)
            stmt, start, in_init = [], None, False
            i += 1
            continue
        if t == ";":
            if stmt:
                out.append((start, stmt, depth))
            stmt, start, in_init = [], None, False
            i += 1
            continue
        if t == "=" and not any(x in ("(", "[") for x in stmt[-1:]):
            in_init = True
        stmt.append(t)
        i += 1
    return out


def declarators(toks):
    """Split a statement's tokens at top-level commas, cutting initializers."""
    parts, cur, level, init = [], [], 0, False
    for t in toks:
        if t in "([":
            level += 1
        elif t in ")]":
            level -= 1
        if t == "," and level == 0:
            parts.append(cur)
            cur, init = [], False
            continue
        if t == "=" and level == 0:
            init = True
        if not init:
            cur.append(t)
    parts.append(cur)
    return parts


def name_of(decl, first):
    # `first`: the statement's first declarator, which carries the type.
    """The declared variable's name and whether the object is const; None
    when `decl` declares a function (or is a macro call)."""
    if "(" in decl:
        k = decl.index("(")
        nxt = decl[k + 1] if k + 1 < len(decl) else ""
        if nxt != "*":
            return None  # a function, or a macro invocation
        inner = []
        level = 0
        for t in decl[k:]:
            if t == "(":
                level += 1
            elif t == ")":
                level -= 1
                if level == 0:
                    break
            inner.append(t)
        ids = [t for t in inner if IDENT.fullmatch(t) and t not in KEYWORDS]
        if not ids:
            return None
        const = "const" in inner[inner.index("*") + 1:]
        return ids[-1], const
    head = decl[:decl.index("[")] if "[" in decl else decl
    ids = [j for j, t in enumerate(head) if IDENT.fullmatch(t) and t not in KEYWORDS
           and not (j and head[j - 1] in ("struct", "union", "enum"))]
    if not ids or (first and len([t for t in head if IDENT.fullmatch(t)]) < 2):
        return None  # a bare identifier: no type, so not a declaration
    j = ids[-1]
    name = head[j]
    before = head[:j]
    stars = [k for k, t in enumerate(before) if t == "*"]
    if stars:
        const = "const" in before[stars[-1] + 1:]
    else:
        const = "const" in before
    return name, const


def blank_attributes(code):
    """`code` with __attribute__((...)) and the like blanked (parens balanced)."""
    out = list(code)
    for m in ATTR.finditer(code):
        i = m.end()
        while i < len(code) and code[i] in " \t\n":
            i += 1
        end = i
        if i < len(code) and code[i] == "(":
            level = 0
            for end in range(i, len(code)):
                level += {"(": 1, ")": -1}.get(code[end], 0)
                if level == 0:
                    end += 1
                    break
        for k in range(m.start(), end):
            if out[k] != "\n":
                out[k] = " "
    return "".join(out)


def violations(path):
    text = csource.read(path)
    code = blank_attributes(csource.strip(text))
    lines = text.split("\n")
    found = []
    for off, toks, depth in statements(code):
        # Drop leading macro invocations (FOO(...)) glued to the statement.
        while len(toks) > 1 and re.fullmatch(r"[A-Z_][A-Z0-9_]*", toks[0]) and toks[1] == "(":
            level, k = 0, 1
            for k in range(1, len(toks)):
                if toks[k] == "(":
                    level += 1
                elif toks[k] == ")":
                    level -= 1
                    if level == 0:
                        break
            toks = toks[k + 1:]
        if not toks or toks[0] in SKIP_FIRST:
            continue
        is_static = "static" in toks
        if depth > 0 and not is_static:
            continue  # an automatic variable (or a statement)
        parts = declarators(toks)
        specs = []
        for n, decl in enumerate(parts):
            r = name_of(decl, n == 0)
            if n == 0 and r:
                # The specifiers before the first declarator's name, for the rest.
                specs = decl[:decl.index(r[0])]
                specs = [t for t in specs if t != "*"]
            if not r:
                continue
            name, const = r
            if n:
                const = const or ("const" in specs and "*" not in decl[:decl.index(name)])
            if not re.search(r"\b" + re.escape(name) + r"\b", code[off:]):
                continue
            pos = off + re.search(r"\b" + re.escape(name) + r"\b", code[off:]).start()
            line = csource.line_of(text, pos)
            if is_static and name.startswith("g_"):
                kind = "STATIC"
            elif not is_static and depth == 0 and not name.startswith("g_") and not const:
                kind = "SHARED"
            else:
                continue
            if csource.exempt(lines, line, CHECK):
                continue
            found.append((path, line, kind, name))
    return found


def main(argv):
    bad = []
    for p in csource.c_files():
        bad += violations(p)
    if bad:
        for path, line, kind, name in bad:
            what = ("a static variable named g_ (rename it s_...)" if kind == "STATIC" else
                    "a shared variable without the g_ prefix (make it static, or name it g_...)")
            print(f"{path}:{line}: {kind} {name}: {what}")
        print(f"check-global-names: FAILED -- {len(bad)} variables against STYLE_GUIDE.md's g_ rule")
        return 1
    print("check-global-names: OK -- g_ names exactly the variables shared across files")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
