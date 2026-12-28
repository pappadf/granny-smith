#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) pappadf
"""No `return -1`: a failure is a named status, a sentinel a named constant.

STYLE_GUIDE.md "Other Conventions": a fallible call returns 0 (or a count)
on success and a negative errno on failure, spelled by its <errno.h> name
(-EIO, -ENOMEM, -EINVAL; status_t's STATUS_E_* are the same values), never
as a number.  A library with its own codes returns those (CODEC_ERR_*), and
a sentinel that is not an error (an index search that finds nothing, the
end of the input) returns a named constant of its own.  This check reads
every C file under src/ and reports each `return -1;`.

A site may be excused with `// lint-ok: return-status: <reason>` on it or
alone on the line above it.

Usage: scripts/check-return-status.py      Exit: 0 clean, 1 sites found.
"""

import os
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "lib"))
import csource  # noqa: E402

CHECK = "return-status"
RETURN_MINUS_ONE = re.compile(r"\breturn\s*\(?\s*-\s*1\s*\)?\s*;")


def violations(path):
    text = csource.read(path)
    code = csource.strip(text).split("\n")
    lines = text.split("\n")
    return [(path, i + 1) for i, line in enumerate(code)
            if RETURN_MINUS_ONE.search(line) and not csource.exempt(lines, i + 1, CHECK)]


def main(argv):
    bad = []
    for p in csource.c_files():
        bad += violations(p)
    for path, line in bad:
        print(f"{path}:{line}: `return -1`: return a named errno (-EINVAL, -ENOMEM, ...), the library's "
              "own code, or a named sentinel")
    if bad:
        print(f"check-return-status: FAILED -- {len(bad)} `return -1` sites")
        return 1
    print("check-return-status: OK -- no `return -1` in src/")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
