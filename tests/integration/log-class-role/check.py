#!/usr/bin/env python3
"""Joins the object trees of every model walk.lua printed and judges the log gates.

Every class a gate carries must be the class of some object in some model's
tree (or in the process-level tree every model has), and a gate's role must
be the role of its classes: `log.set role=` reaches exactly the gates whose
objects `find{role=}` finds.
"""
import sys

def main(paths):
    classes = {}  # class -> set of roles seen
    gates = {}  # gate -> (classes, role)
    for path in paths:
        with open(path, errors="replace") as f:
            for line in f:
                parts = line.rstrip("\n").split(" ")
                if parts[0] == "C" and len(parts) >= 3:
                    role = parts[3] if len(parts) > 3 else ""
                    classes.setdefault(parts[2], set()).add(role)
                elif parts[0] == "G" and len(parts) >= 3:
                    role = parts[3] if len(parts) > 3 else ""
                    gates[parts[1]] = (parts[2].split(","), role)
    failures = []
    if not gates:
        failures.append("no gates listed")
    for gate, (gclasses, grole) in sorted(gates.items()):
        for cls in gclasses:
            if cls not in classes:
                failures.append(f"gate {gate}: class {cls} is no object's class in any model")
                continue
            roles = classes[cls]
            if roles != {grole}:
                want = ",".join(sorted(r or "(none)" for r in roles))
                failures.append(f"gate {gate}: role {grole or '(none)'}, its class {cls} has {want}")
    print(f"{len(paths)} model(s), {len(classes)} classes, {len(gates)} gates")
    for f in failures:
        print("FAIL: " + f)
    return 1 if failures else 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
