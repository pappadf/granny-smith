#!/usr/bin/env python3
"""Judges test.lua's JSON-lines files: SCSI records of class scsi_bus, select
timeouts, done byte counts, and logpoint records with their fields."""
import collections
import json
import sys

failures = []


def check(cond, what):
    if not cond:
        failures.append(what)


def load(path):
    recs = []
    with open(path) as f:
        for n, line in enumerate(f, 1):
            try:
                recs.append(json.loads(line))
            except json.JSONDecodeError as e:
                failures.append(f"{path}:{n} is not JSON: {e}")
    return [r for r in recs if "epoch" not in r]


def main(scsi_path, lp_path):
    scsi = load(scsi_path)
    evs = collections.Counter(r.get("ev", "(text)") for r in scsi)
    print("scsi records:", dict(evs))
    for ev in ("select", "cmd", "done", "data"):
        check(evs[ev] > 0, f"no scsi {ev} records")
    # The record's class is the class levels are set on, whatever object it
    # was emitted on (a target's bay is scsi_device)
    classes = collections.Counter(r["cls"] for r in scsi)
    check(set(classes) == {"scsi_bus"}, f"scsi record classes {dict(classes)}")
    check(any(r.get("src", "").startswith("machine.scsi.bus.device") for r in scsi),
          "no record emitted on a target's bay")
    # The ROM scans the IDs nobody answers on
    results = collections.Counter(r["f"]["result"] for r in scsi if r.get("ev") == "select")
    check(results["ok"] > 0 and results["timeout"] > 0, f"select results {dict(results)}")
    # done counts the bytes the data phases moved: at most what the target
    # staged (the data record), fewer when the initiator stopped early (the
    # Plus ROM reads 256 bytes of block 0)
    data_in = collections.Counter()
    checked = 0
    for r in scsi:
        if r.get("ev") == "data" and r["f"]["dir"] == "in":
            data_in[r.get("parent")] += r["f"]["bytes"]
    for r in scsi:
        if r.get("ev") == "done" and r["f"]["status"] in ("0x00", 0) and r.get("span") in data_in:
            checked += 1
            if not 0 < r["f"]["bytes_in"] <= data_in[r["span"]]:
                check(False, f"done span {r['span']} in={r['f']['bytes_in']}, data staged {data_in[r['span']]}")
                break
    check(checked > 0, "no done record with a data phase to compare")

    lps = load(lp_path)
    names = collections.Counter(r.get("ev") for r in lps)
    print("logpoint records:", dict(names))
    check(names["ticks"] > 0, "the terminal logpoint recorded nothing without raising its class")
    check(names["ticks_call"] > 0, "a level-7 logpoint recorded nothing by default")
    for r in lps:
        check(r["cls"] == "logpoint", f"logpoint record of class {r['cls']}")
        if r.get("ev") == "ticks":
            f = r["f"]
            check(f.get("sum") == "3", f"fields sum={f.get('sum')!r}")
            check(f.get("word") == "w", f"fields word={f.get('word')!r}")
            check(f.get("val") == f"{int(f['value'], 16):08x}", f"fields val={f.get('val')!r}, value {f['value']}")
            check(r["lv"] == 3, f"the logpoint's level {r['lv']}")
            break

    for f in failures:
        print("FAIL:", f)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1], sys.argv[2]))
