#!/usr/bin/env python3
"""Judges test.lua's JSON-lines file: the 53C96 path's select records,
record classes, and the controller's records at level 3."""
import collections
import json
import sys

failures = []


def check(cond, what):
    if not cond:
        failures.append(what)


def main(path):
    recs = []
    with open(path) as f:
        for n, line in enumerate(f, 1):
            try:
                r = json.loads(line)
            except json.JSONDecodeError as e:
                failures.append(f"line {n} is not JSON: {e}")
                continue
            if "epoch" not in r:
                recs.append(r)
    by = collections.Counter((r["cls"], r.get("ev", "(text)")) for r in recs)
    print("records:", dict(by))
    bus = [r for r in recs if r["cls"] == "scsi_bus"]
    ctl = [r for r in recs if r["cls"] != "scsi_bus"]
    # Every record of the bus's events is the bus's, whatever bay it is on
    check(all(r["cls"] in ("scsi_bus", "ncr53c96") for r in recs), f"classes {sorted({r['cls'] for r in recs})}")
    check(any(r.get("src", "").startswith("machine.scsi.bus.device") for r in bus), "no bus record on a target's bay")
    # The 53C96 selects through scsi_external_select: the bus logs each
    # attempt, answered or not
    results = collections.Counter(r["f"]["result"] for r in bus if r.get("ev") == "select")
    check(results["ok"] > 0, f"select results {dict(results)}")
    check(results["timeout"] > 0, f"no select timeouts on the 53C96 path: {dict(results)}")
    for r in bus:
        if r.get("ev") == "select" and r["f"]["result"] == "timeout":
            check(r["f"]["initiator"] == 7 and r["f"]["target"] != 7, f"timeout select {r['f']}")
            break
    check(by[("scsi_bus", "cmd")] > 0 and by[("scsi_bus", "done")] > 0, "no commands")
    # At level 3 the controller says one thing per operation
    ctl_evs = collections.Counter(r.get("ev", "(text)") for r in ctl)
    check(ctl_evs["op"] > 0, f"no controller operations: {dict(ctl_evs)}")
    check(ctl_evs["(text)"] == 0, f"{ctl_evs['(text)']} controller free-text records at level 3")

    for f in failures:
        print("FAIL:", f)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
