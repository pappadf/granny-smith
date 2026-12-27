#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) pappadf
"""Judges a spool-only LaserWriter row (appletalk-print-spool*): the PAP
conversation in a pcapng capture, and the captures the printer wrote.

The capture is LocalTalk (LLAP).  Every ATP frame that carries PAP is
decoded; retransmissions are folded (a request by its TID, a response by
its TID and packet number), Tickles and status traffic are dropped, and a
response's packets are joined into one transaction.  What is left is the
driver-level conversation, one line per event, in the order the frames went
out on the wire; it is written to <out-trace>.  The checks:

  - every job the workstation ends (a write with EOF) is answered with
    exactly one EOF on the printer's read channel, before the close: a
    LaserWriter ends each job's output with EOF, and the driver waits for it;
  - the read channel carries the jobs' output only, never a status line
    (that is SendStatus's);
  - the last capture is the document (it has a page), and none before it is.

Usage: check.py <pcapng> <print-dir> <out-trace>
"""

import hashlib
import os
import struct
import sys

PAP_FUNCS = {1: "OpenConn", 2: "OpenConnReply", 3: "SendData", 4: "Data", 5: "Tickle", 6: "CloseConn",
             7: "CloseConnReply", 8: "SendStatus", 9: "Status"}
DDP_ATP = 3


def frames(path):
    """The LocalTalk frames of a pcapng file, in capture order."""
    with open(path, "rb") as f:
        data = f.read()
    off = 0
    while off + 12 <= len(data):
        btype, blen = struct.unpack_from("<II", data, off)
        if blen < 12 or off + blen > len(data):
            raise SystemExit(f"FAIL: pcapng block at {off} has length {blen}")
        if btype == 6:  # Enhanced Packet Block
            cap_len = struct.unpack_from("<I", data, off + 20)[0]
            yield data[off + 28:off + 28 + cap_len]
        off += blen


def atp_frames(path):
    """(src node, dst node, src socket, dst socket, ATP bytes) per ATP frame."""
    for fr in frames(path):
        if len(fr) < 3:
            continue
        dst, src, lltype = fr[0], fr[1], fr[2]
        ddp = fr[3:]
        if lltype == 1 and len(ddp) >= 5:  # short DDP
            dsock, ssock, dtype, body = ddp[2], ddp[3], ddp[4], ddp[5:]
        elif lltype == 2 and len(ddp) >= 13:  # long DDP
            dst, src, dsock, ssock, dtype, body = ddp[8], ddp[9], ddp[10], ddp[11], ddp[12], ddp[13:]
        else:
            continue
        if dtype == DDP_ATP and len(body) >= 8:
            yield src, dst, ssock, dsock, body


def conversation(path):
    """The PAP conversation as text lines, and the printer's node."""
    events = []
    seen_req, seen_resp = set(), set()
    reqs = {}  # (requester node, TID) -> (who, PAP function, seq)
    resps = {}  # (requester node, TID) -> {packet number: (eof, data)}
    order = []  # response transactions, in the order their first packet went out
    printer = None
    for src, dst, ssock, dsock, atp in atp_frames(path):
        ctl, bseq, tid = atp[0], atp[1], struct.unpack_from(">H", atp, 2)[0]
        user, data = atp[4:8], atp[8:]
        kind = ctl >> 6
        if kind == 1:  # TReq
            func = user[1]
            if func not in PAP_FUNCS or (src, tid) in seen_req:
                continue
            seen_req.add((src, tid))
            seq = struct.unpack_from(">H", user, 2)[0]
            reqs[(src, tid)] = (src, func, seq)
            if func in (5, 8):  # Tickle, SendStatus
                continue
            if func == 3:
                events.append(("req", src, f"SendData seq={seq}"))
            else:
                events.append(("req", src, PAP_FUNCS[func]))
        elif kind == 2:  # TResp
            key = (dst, tid)
            if key not in reqs or (key, bseq) in seen_resp:
                continue
            seen_resp.add((key, bseq))
            func = reqs[key][1]
            if func == 1 and user[1] == 2:
                printer = src
            if func in (5, 8):
                continue
            if key not in resps:
                resps[key] = {}
                events.append(("resp", key, None))
            resps[key][bseq] = (user[2] != 0, bytes(data))
    lines = []
    for kind, a, b in events:
        if kind == "req":
            who = "printer" if a == printer else "workstation"
            lines.append(f"{who}: {b}")
            continue
        who_req, func, seq = reqs[a]
        packets = resps[a]
        eof = any(p[0] for p in packets.values())
        body = b"".join(packets[k][1] for k in sorted(packets))
        responder = "workstation" if who_req == printer else "printer"
        if func == 4 or func == 3:
            if responder == "printer":
                text = body.decode("mac_roman", "replace").replace("\r", "\\r").replace("\n", "\\n")
                lines.append(f"{responder}: Data eof={int(eof)} len={len(body)} '{text}'")
            else:
                digest = hashlib.sha256(body).hexdigest()[:12]
                lines.append(f"{responder}: Data seq={seq} eof={int(eof)} len={len(body)} sha={digest}")
        else:
            lines.append(f"{responder}: {PAP_FUNCS.get(func, func)} reply")
    return lines


def main(pcap, print_dir, out_path):
    failures = []
    lines = conversation(pcap)
    with open(out_path, "w") as f:
        f.write("\n".join(lines) + "\n")
    close = next((i for i, l in enumerate(lines) if l == "workstation: CloseConn"), len(lines))
    jobs_ended = sum(1 for l in lines[:close] if l.startswith("workstation: Data") and " eof=1 " in l)
    eofs = sum(1 for l in lines[:close] if l.startswith("printer: Data eof=1"))
    if jobs_ended == 0:
        failures.append("the workstation ended no job before closing")
    if eofs != jobs_ended:
        failures.append(f"{jobs_ended} jobs ended, but the printer answered {eofs} with EOF before the close")
    for l in lines:
        if l.startswith("printer: Data") and "status:" in l and lines.index(l) < close:
            failures.append(f"a status line on the read channel: {l}")
            break
    caps = sorted(n for n in os.listdir(print_dir) if n.endswith(".ps"))
    pages = []
    for n in caps:
        with open(os.path.join(print_dir, n), "rb") as f:
            pages.append(b"%%Page:" in f.read())
    print(f"jobs ended: {jobs_ended}, EOF answers: {eofs}, captures: {caps}")
    if not caps or not pages[-1] or any(pages[:-1]):
        failures.append(f"the last capture is not the one document (pages per capture: {pages})")
    for f in failures:
        print("FAIL:", f, f"(trace: {out_path})")
    return 1 if failures else 0


if __name__ == "__main__":
    if len(sys.argv) != 4:
        raise SystemExit(__doc__)
    sys.exit(main(*sys.argv[1:4]))
