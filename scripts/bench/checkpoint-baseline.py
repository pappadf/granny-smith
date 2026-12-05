#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) pappadf
"""checkpoint-baseline.py -- the baselines the machine-model rework is held to.

For a few models, each in fresh processes of the headless build:

  run    wall time of N instructions from power-on (the CPU and memory
         hot paths; the guest is the ROM's own boot)
  save   wall time of one consolidated save after N instructions
  load   wall time and peak resident memory of a process that loads that
         checkpoint and quits, against a process that boots and quits

The "load peak" column is the load process's peak RSS minus the boot-only
process's: about one machine's RAM after the rework, about two today.

Usage: checkpoint-baseline.py [--bin build/headless/gs-headless]
                              [--data tests/data] [--n 20000000] [--reps 3]
Prints one row per model; results are host-specific, so compare only runs
made on one host.
"""

import argparse
import os
import subprocess
import sys
import tempfile
import time

MODELS = [
    ("plus", "plus-v3-4d1f8172.rom"),
    ("iici", "iici-368cadfe.rom"),
    ("q700", "q700-q900-420dbff3.rom"),
    ("pm7500", "pm7500-pm8500-pm9500-96cd923d.rom"),
    ("pmg3dt", "pmg3dt-pmg3mt-78f57389.rom"),
]


def run(binary, rom, model, script):
    """Run one headless process; return its wall time in seconds."""
    t0 = time.monotonic()
    p = subprocess.run([binary, "rom=" + rom, "model=" + model, "script=" + script, "--speed=turbo"],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    wall = time.monotonic() - t0
    if p.returncode != 0:
        sys.exit("%s %s failed:\n%s" % (model, script, p.stdout.decode(errors="replace")[-2000:]))
    return wall


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="build/headless/gs-headless")
    ap.add_argument("--data", default="tests/data")
    ap.add_argument("--n", type=int, default=20000000)
    ap.add_argument("--reps", type=int, default=3)
    a = ap.parse_args()
    print("%-8s %9s %9s %9s %12s" % ("model", "run s", "save s", "load s", "load peak MB"))
    with tempfile.TemporaryDirectory() as tmp:
        for model, rom in MODELS:
            rom = os.path.join(a.data, "roms", rom)
            cp = os.path.join(tmp, model + ".gs")
            boot = os.path.join(tmp, "boot.lua")
            with open(boot, "w") as f:
                f.write("machine.scheduler.run(1)\nquit()\n")
            runs = os.path.join(tmp, "run.lua")
            with open(runs, "w") as f:
                f.write("machine.scheduler.run(%d)\nquit()\n" % a.n)
            save = os.path.join(tmp, "save.lua")
            with open(save, "w") as f:
                f.write("machine.scheduler.run(%d)\nassert(checkpoint.save(%r))\nquit()\n" % (a.n, cp))
            load = os.path.join(tmp, "load.lua")
            with open(load, "w") as f:
                f.write("assert(checkpoint.load(%r))\nquit()\n" % cp)
            t_run, t_save, t_load, peak = [], [], [], []
            for _ in range(a.reps):
                t_run.append(run(a.bin, rom, model, runs))
                w = run(a.bin, rom, model, save)
                t_save.append(w - min(t_run))
                # Peak RSS per process, measured in a child of its own so the
                # running maximum of RUSAGE_CHILDREN does not mix them.
                peak.append(child_peak(a.bin, rom, model, load) - child_peak(a.bin, rom, model, boot))
                t_load.append(run(a.bin, rom, model, load))
            print("%-8s %9.3f %9.3f %9.3f %12.1f" % (model, min(t_run), max(0.0, min(t_save)), min(t_load),
                                                     min(peak) / 1024.0))


def child_peak(binary, rom, model, script):
    """Peak RSS (KB) of one headless process, measured from a fresh child."""
    code = ("import resource,subprocess,sys;"
            "subprocess.run(sys.argv[1:],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,check=True);"
            "print(resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss)")
    p = subprocess.run([sys.executable, "-c", code, binary, "rom=" + rom, "model=" + model, "script=" + script,
                        "--speed=turbo"], stdout=subprocess.PIPE, check=True)
    return int(p.stdout.decode().strip())


if __name__ == "__main__":
    main()
