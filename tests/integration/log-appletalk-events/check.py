#!/usr/bin/env python3
"""Judges the AppleTalk log of test.lua: a JSON-lines file and a pcapng capture.

Each layer logs its own events; the events of one frame share `pkt`; requests
are spans (ATP treq, ASP cmd, AFP call) their replies end; and spans nest from
the top: an AFP call contains the ASP command carrying it, which contains the
ATP transaction carrying that, which contains its frames both ways (the
lapRTS/lapCTS handshakes included).
"""
import collections
import json
import struct
import sys

failures = []


def check(cond, what):
    if not cond:
        failures.append(what)


def main(jsonl_path, pcap_path):
    recs = []
    with open(jsonl_path) as f:
        for n, line in enumerate(f, 1):
            try:
                recs.append(json.loads(line))
            except json.JSONDecodeError as e:
                failures.append(f"line {n} is not JSON: {e}")
    by_ev = collections.defaultdict(list)
    for r in recs:
        if "ev" in r:
            by_ev[(r["cls"], r["ev"])].append(r)
    for k in sorted(by_ev):
        print(f"{k[0]}.{k[1]}: {len(by_ev[k])}")

    frames = by_ev[("atalk_llap", "frame")]
    ddps = by_ev[("appletalk", "ddp")]
    treqs = by_ev[("atalk_atp", "treq")]
    tresps = by_ev[("atalk_atp", "tresp")]
    cmds = by_ev[("atalk_asp", "cmd")]
    replies = by_ev[("atalk_asp", "reply")]
    calls = by_ev[("atalk_afp", "call")]
    dones = by_ev[("atalk_afp", "done")]
    for what, lst in [("frame", frames), ("ddp", ddps), ("treq", treqs), ("tresp", tresps),
                      ("asp cmd", cmds), ("asp reply", replies), ("afp call", calls), ("afp done", dones),
                      ("nbp lookup", by_ev[("atalk_nbp", "lookup")]), ("nbp reply", by_ev[("atalk_nbp", "reply")]),
                      ("asp open", by_ev[("atalk_asp", "open")])]:
        check(len(lst) > 0, f"no {what} events")

    # Sources: the protocol objects
    for r in frames:
        check(r.get("src") == "appletalk.llap", f"frame from {r.get('src')}")
        break
    for r in treqs:
        check(r.get("src") == "appletalk.atp", f"treq from {r.get('src')}")
        break

    # Frames: the guest's and ours, typed, with LocalTalk wire time
    dirs = collections.Counter(r["f"]["dir"] for r in frames)
    check(dirs["in"] > 0 and dirs["out"] > 0, f"frames both ways: {dict(dirs)}")
    types = collections.Counter(r["f"]["type"] for r in frames)
    for t in ("ddp", "rts", "cts"):
        check(types[t] > 0, f"no {t} frames: {dict(types)}")
    for r in frames:
        f = r["f"]
        if abs(f["wire_ns"] - f["len"] * 35000.0) > 1:
            check(False, f"frame wire time {f['wire_ns']} for {f['len']} bytes")
            break

    # pkt: every DDP datagram has its frame (same pkt) -- in, or out once the
    # frame left (a directed frame waits for its CTS)
    frame_pkts = {r["f"]["pkt"] for r in frames}
    missing = [r["f"]["pkt"] for r in ddps if r["f"]["pkt"] not in frame_pkts]
    check(len(missing) <= 2, f"{len(missing)} DDP datagrams with no frame of their pkt: {missing[:5]}")
    ddp_pkts = {r["f"]["pkt"] for r in ddps}
    for r in treqs + tresps:
        if r["f"]["pkt"] not in ddp_pkts:
            check(False, f"ATP {r['ev']} pkt {r['f']['pkt']} has no DDP datagram")
            break

    # Outgoing frames and datagrams carry the span of the transaction they
    # belong to: a response's are inside the request it answers
    frame_by_pkt = collections.defaultdict(list)
    for r in frames:
        frame_by_pkt[r["f"]["pkt"]].append(r)
    out_resps = [r for r in tresps if r["f"]["dir"] == "out" and "span" in r]
    check(len(out_resps) > 0, "no responses sent")
    for r in out_resps:
        parents = {fr.get("parent") for fr in frame_by_pkt[r["f"]["pkt"]]}
        if parents != {r["span"]}:
            check(False, f"frames of tresp pkt {r['f']['pkt']} have parents {parents}, not span {r['span']}")
            break

    # Incoming frames name their transaction too: a request's frame, its
    # datagram and the treq share the treq's span
    in_reqs = [r for r in treqs if r["f"]["dir"] == "in" and "span" in r]
    check(len(in_reqs) > 0, "no requests received")
    ddp_by_pkt = collections.defaultdict(list)
    for r in ddps:
        ddp_by_pkt[r["f"]["pkt"]].append(r)
    for r in in_reqs:
        parents = {fr.get("parent") for fr in frame_by_pkt[r["f"]["pkt"]] if fr["f"]["type"] == "ddp"}
        dparents = {d.get("parent") for d in ddp_by_pkt[r["f"]["pkt"]]}
        if parents != {r["span"]} or dparents != {r["span"]}:
            check(False, f"treq in pkt {r['f']['pkt']}: frame parents {parents}, ddp parents {dparents}, "
                  f"not span {r['span']}")
            break

    # Spans: an ATP request begins one, its responses end it
    treq_spans = {r["span"] for r in treqs if "span" in r}
    check(len(treq_spans) > 0, "treq records carry no span")
    resp_spans = {r["span"] for r in tresps if "span" in r}
    check(len(resp_spans & treq_spans) > 0, "no tresp ends a treq's span")
    cmd_spans = {r["span"] for r in cmds}
    reply_spans = {r.get("span") for r in replies}
    check(cmd_spans <= reply_spans | {None}, f"asp commands never answered: {sorted(cmd_spans - reply_spans)[:5]}")
    call_spans = {r["span"] for r in calls}
    done_spans = {r.get("span") for r in dones}
    check(call_spans <= done_spans, "AFP calls with no done")

    # The nesting, from the top.  An AFP call is the outermost span: it has
    # no parent, and the ASP command that carried it names it.
    for r in calls:
        if r.get("parent"):
            check(False, f"AFP call span {r['span']} has a parent ({r['parent']}): it is the outermost")
            break
    cmd_parents = {r.get("parent") for r in cmds}
    lonely = sorted(call_spans - cmd_parents)
    check(not lonely, f"{len(lonely)} AFP calls no ASP command runs inside: {lonely[:5]}")
    # Every ASP command (here all commands carry a call) is inside its call
    outside = [r["span"] for r in cmds if r.get("parent") not in call_spans]
    check(not outside, f"{len(outside)} ASP commands not inside an AFP call: {outside[:5]}")
    # The request carrying a command (the same packet) is inside the command
    treq_by_pkt = collections.defaultdict(list)
    for r in treqs:
        treq_by_pkt[r["f"]["pkt"]].append(r)
    for r in cmds:
        carriers = [t for t in treq_by_pkt[r["f"]["pkt"]] if t["f"]["dir"] == "in"]
        if len(carriers) != 1 or carriers[0].get("parent") != r["span"]:
            check(False, f"ASP cmd span {r['span']} (pkt {r['f']['pkt']}): its request "
                  f"{[(t.get('span'), t.get('parent')) for t in carriers]} is not inside it")
            break
    # ... and no request is inside anything but a command (or nothing)
    stray = [r["span"] for r in treqs if r.get("parent") and r.get("parent") not in cmd_spans]
    check(not stray, f"{len(stray)} treqs inside something other than an ASP command: {stray[:5]}")

    # The handshakes: a lapRTS and the lapCTS answering it are inside the
    # transaction of the frame they clear -- the guest's request (its RTS in,
    # our CTS out) and our response (our RTS out, its CTS in)
    in_treq_span = {r["f"]["pkt"]: r["span"] for r in in_reqs if not r["f"].get("retry")}
    out_resp_span = {r["f"]["pkt"]: r["span"] for r in out_resps}
    checked_in = checked_out = 0
    for i, fr in enumerate(frames):
        f = fr["f"]
        if f["type"] != "ddp":
            continue
        want = in_treq_span.get(f["pkt"]) if f["dir"] == "in" else out_resp_span.get(f["pkt"])
        if want is None:
            continue
        # The handshake just before this frame: the RTS from its sender and
        # the CTS from its receiver
        rts = next((p for p in reversed(frames[:i]) if p["f"]["type"] == "rts" and p["f"]["src"] == f["src"]
                    and p["f"]["dst"] == f["dst"]), None)
        cts = next((p for p in reversed(frames[:i]) if p["f"]["type"] == "cts" and p["f"]["src"] == f["dst"]
                    and p["f"]["dst"] == f["src"]), None)
        if rts is None or cts is None:
            continue
        if rts.get("parent") != want or cts.get("parent") != want:
            check(False, f"{f['dir']} ddp pkt {f['pkt']} (span {want}): its RTS parent {rts.get('parent')}, "
                  f"CTS parent {cts.get('parent')}")
            break
        if f["dir"] == "in":
            checked_in += 1
        else:
            checked_out += 1
    check(checked_in > 0, "no inbound request's handshake to check")
    check(checked_out > 0, "no outbound response's handshake to check")
    print(f"handshakes checked: {checked_in} in, {checked_out} out")

    # AFP calls go from the workstation's node to the server's, done back:
    # the same pair as the ASP command they run in
    for r in calls:
        f = r["f"]
        if not (f.get("src") and f.get("dst") and f["src"] != f["dst"]):
            check(False, f"AFP call from {f.get('src')} to {f.get('dst')}")
            break
    for r in dones:
        f = r["f"]
        call = next((c for c in calls if c["span"] == r.get("span")), None)
        if call and (f.get("src"), f.get("dst")) != (call["f"]["dst"], call["f"]["src"]):
            check(False, f"AFP done {f.get('src')}->{f.get('dst')} does not answer its call")
            break
    names = collections.Counter(r["f"]["cmd"] for r in calls)
    check(names["Login"] == 1, f"AFP calls: {dict(names)}")
    check(names["GetSrvrParms"] >= 1, f"AFP calls: {dict(names)}")
    results = collections.Counter(r["f"]["result"] for r in dones)
    check(results["NoErr"] > 0, f"AFP results: {dict(results)}")

    # The capture: a pcapng section, a LocalTalk interface, a packet per frame
    with open(pcap_path, "rb") as f:
        data = f.read()
    check(len(data) > 28 and struct.unpack_from("<I", data, 0)[0] == 0x0A0D0D0A, "the capture is not pcapng")
    off, idbs, epbs = 0, [], 0
    while off + 8 <= len(data):
        btype, blen = struct.unpack_from("<II", data, off)
        if blen < 12 or off + blen > len(data):
            check(False, f"pcapng block at {off} has length {blen}")
            break
        if btype == 1:
            idbs.append(struct.unpack_from("<H", data, off + 8)[0])
        elif btype == 6:
            epbs += 1
        off += blen
    check(idbs == [114], f"pcapng interfaces {idbs}, expected LocalTalk (114)")
    check(epbs == len(frames), f"{epbs} captured frames, {len(frames)} logged")

    for f in failures:
        print("FAIL:", f)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1], sys.argv[2]))
