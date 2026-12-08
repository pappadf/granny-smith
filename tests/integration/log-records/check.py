#!/usr/bin/env python3
"""Judges test.lua's JSON-lines files: SCSI records of class scsi_bus, select
timeouts, done byte counts, logpoint records with their fields (a field
failing at run time reads as a short error), and the host input's records
(a click at the pointer, moves with where to and by how much, keys by name),
and the 68000's exceptions (named; the fault fields only on a fault)."""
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


def main(scsi_path, lp_path, input_path, cpu_path):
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
    # A field that fails when it runs reads as a short error
    nil = [r for r in lps if r.get("ev") == "nilidx"]
    check(len(nil) > 0, "the nil-index logpoint recorded nothing")
    for r in nil[:1]:
        a = r["f"].get("a", "")
        check(a.startswith("error: ") and "nil" in a and "template:" not in a and len(a) < 80,
              f"the failing field reads {a!r}")

    # Host input
    inp = load(input_path)
    print("input records:", [r.get("ev") for r in inp])
    moves = [r for r in inp if r.get("ev") == "move"]
    buttons = [r for r in inp if r.get("ev") == "mouse"]
    keys = [r for r in inp if r.get("ev") == "key"]
    check(len(moves) == 2 and len(buttons) == 2 and len(keys) == 4,
          f"{len(moves)} moves, {len(buttons)} buttons, {len(keys)} keys")
    if len(moves) == 2 and len(buttons) == 2:
        m0, m1 = moves[0]["f"], moves[1]["f"]
        check((m0["x"], m0["y"], m0["known"]) == (100, 80, True), f"the absolute move {m0}")
        check((m1["dx"], m1["dy"], m1["known"]) == (5, -3, True), f"the relative move {m1}")
        check((m1["x"] - m1["dx"], m1["y"] - m1["dy"]) != (0, 0), f"the relative move starts nowhere: {m1}")
        d = buttons[0]
        check(d["f"]["action"] == "down" and d["f"]["button"] == "left" and d["f"]["known"],
              f"the button record {d}")
        # At the guest's cursor (Mac OS runs): a screen position, not a sum of deltas
        check(0 <= d["f"]["x"] < 512 and 0 <= d["f"]["y"] < 342, f"the click at {d['f']['x']},{d['f']['y']}")
        check(buttons[1]["f"]["action"] == "up", f"the release {buttons[1]}")
    names = [(r["f"]["name"], r["f"]["action"]) for r in keys]
    check(names == [("a", "down"), ("a", "up"), ("return", "down"), ("return", "up")], f"keys {names}")
    check(all(r["lv"] == 2 for r in buttons + keys) and all(r["lv"] == 3 for r in moves),
          f"levels: buttons and keys 2, moves 3")

    # The CPU's exceptions: a name for every vector (an A-trap's, an
    # autovector's level), and the access fields only on a bus or address
    # error, which is a `fault`
    cpu = load(cpu_path)
    excs = [r for r in cpu if r.get("ev") == "exception"]
    print("cpu records:", dict(collections.Counter(r.get("ev", "(text)") for r in cpu)))
    check(len(excs) > 0, "no exception records")
    for r in excs:
        f = r["f"]
        if not f.get("name") or {"fmt", "rw", "addr"} & set(f):
            check(False, f"exception record {f}")
            break
    autovec = [r for r in excs if r["f"]["vector"] == "0x0064"]
    check(all(r["f"]["name"] == "Level 1 autovector" for r in autovec), "autovector names")
    for r in cpu:
        if r.get("ev") == "fault" and not {"fmt", "rw", "addr"} <= set(r["f"]):
            check(False, f"fault record without its access: {r['f']}")
            break

    for f in failures:
        print("FAIL:", f)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]))
