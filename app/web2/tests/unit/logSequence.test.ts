// The Sequence view's model: participants from the declared message ends
// with display names, arrows and notes, depth by parent span, expanding
// one span alone, activations, gaps and the arrow limit; driven by the
// real store fed with the demo run.

import { describe, expect, it } from 'vitest';
import { LogStore } from '@/logstore/store';
import { demoMessages } from '@/logstore/demo';
import {
  buildSequence,
  CALL_LABEL,
  callRows,
  callStreams,
  formatGap,
  mergeRows,
} from '@/logstore/sequence';
import type { Profile } from '@/logstore/profile';
import { WireWriter } from '@/logstore/wire';
import {
  FT_STR,
  FT_U32,
  KIND_BEGIN,
  KIND_END,
  KIND_INSTANT,
  type FieldInfo,
  type SiteInfo,
} from '@/logstore/types';

// The demo run's sequence rows in [t0, t1]
async function rowsOf(t0: number, t1: number) {
  const store = new LogStore();
  for (const m of demoMessages(1)) store.ingest(m);
  const { rows } = await store.sequence({ t0, t1, limit: 100000 });
  return { meta: store.meta(), rows };
}

const profile: Profile = {
  v: 1,
  name: 't',
  names: { initiator: { '7': 'Mac' }, dst: { '254': 'File server' } },
};

describe('sequence model', () => {
  it('makes participants of the message ends, named by the profile', async () => {
    const { meta, rows } = await rowsOf(0, 2e8);
    const m = buildSequence(rows, meta, profile, { depth: 9, expanded: new Set(), limit: 400 });
    const labels = m.participants.map((p) => p.label);
    expect(labels).toContain('Mac');
    expect(labels).toContain('File server');
    expect(labels).toContain('target 0');
    // Every SCSI command and its end are arrows between the Mac and a target
    const mac = labels.indexOf('Mac');
    const cmds = m.items.filter((i) => i.event === 'cmd');
    expect(cmds.length).toBeGreaterThan(0);
    for (const c of cmds) expect(c.from).toBe(mac);
    const dones = m.items.filter((i) => i.event === 'done');
    for (const d of dones) expect(d.to).toBe(mac);
    expect(m.arrows).toBe(m.items.filter((i) => i.arrow).length);
  });

  it('names participants by node or SCSI role without a profile', async () => {
    const { meta, rows } = await rowsOf(0, 1e9);
    const m = buildSequence(rows, meta, null, { depth: 9, expanded: new Set(), limit: 4000 });
    const labels = m.participants.map((p) => p.label);
    expect(labels).toContain('Mac (ID 7)');
    expect(labels).toContain('target 0');
    expect(labels.some((l) => /^node \d+$/.test(l))).toBe(true);
    expect(labels.some((l) => /^(src|dst|initiator) /.test(l))).toBe(false);
    // A SCSI id and a node of the same number are different columns
    expect(new Set(m.participants.map((p) => p.key)).size).toBe(m.participants.length);
  });

  it('draws only the records at the chosen depth, and expands one span alone', async () => {
    const { meta, rows } = await rowsOf(0, 1e9);
    const top = buildSequence(rows, meta, profile, { depth: 0, expanded: new Set(), limit: 400 });
    // At depth 0: ATP requests and responses, not their LLAP frames
    expect(top.items.some((i) => i.event === 'treq')).toBe(true);
    expect(top.items.some((i) => i.event === 'frame')).toBe(false);
    const treqs = top.items.filter((i) => i.event === 'treq');
    expect(treqs[0].hidden).toBe(6);
    // Expanding the first transaction draws its six frames and no others
    const one = buildSequence(rows, meta, profile, {
      depth: 0,
      expanded: new Set([treqs[0].span]),
      limit: 400,
    });
    const frames = one.items.filter((i) => i.event === 'frame');
    expect(frames.length).toBe(6);
    expect(frames.every((f) => f.parent === treqs[0].span)).toBe(true);
    expect(one.items.find((i) => i.span === treqs[0].span && i.begin)!.expanded).toBe(true);
    // Depth 1 draws every frame
    const all = buildSequence(rows, meta, profile, { depth: 1, expanded: new Set(), limit: 400 });
    expect(all.items.filter((i) => i.event === 'frame').length).toBe(6 * treqs.length);
  });

  it('counts depth from the outermost message, so a command under a guest call is at the top', async () => {
    const { meta, rows } = await rowsOf(0, 1e9);
    // The SCSI commands sit under a guest call (store depth 1) that has no ends
    const cmds = rows.filter((r) => r.from === '7' || r.to === '7');
    expect(cmds.every((r) => r.depth === 1)).toBe(true);
    const m = buildSequence(rows, meta, profile, { depth: 0, expanded: new Set(), limit: 4000 });
    expect(m.items.filter((i) => i.event === 'cmd' || i.event === 'done').length).toBe(cmds.length);
    expect(m.items.every((i) => i.depth === 0)).toBe(true);
    expect(m.maxDepth).toBe(1);
  });

  it('pairs a span into an activation on the receiver, and prints the gaps', async () => {
    const { meta, rows } = await rowsOf(0, 2e8);
    const m = buildSequence(rows, meta, profile, { depth: 9, expanded: new Set(), limit: 400 });
    const cmd = m.items.find((i) => i.event === 'cmd')!;
    const act = m.activations.find((a) => a.span === cmd.span)!;
    expect(act.participant).toBe(cmd.to);
    expect(m.items[act.last].event).toBe('done');
    expect(Number.isNaN(m.items[0].gap)).toBe(true);
    for (let i = 1; i < m.items.length; i++)
      expect(m.items[i].gap).toBe(m.items[i].time - m.items[i - 1].time);
    expect(formatGap(1500)).toBe('+1.5 µs');
    expect(formatGap(2.5e6)).toBe('+2.50 ms');
  });

  it('draws the newest arrows past the arrow limit', async () => {
    const { meta, rows } = await rowsOf(0, 1e9);
    const all = buildSequence(rows, meta, profile, { depth: 9, expanded: new Set(), limit: 1e6 });
    const m = buildSequence(rows, meta, profile, { depth: 9, expanded: new Set(), limit: 10 });
    expect(m.arrows).toBe(all.arrows);
    expect(m.arrows).toBeGreaterThan(10);
    expect(m.tooMany).toBe(true);
    expect(m.drawn).toBe(10);
    const arrows = m.items.filter((i) => i.arrow);
    expect(arrows).toHaveLength(10);
    // The newest ten, in order, indexed from the top again
    const newest = all.items.filter((i) => i.arrow).slice(-10);
    expect(arrows.map((i) => i.seq)).toEqual(newest.map((i) => i.seq));
    m.items.forEach((it, i) => expect(it.index).toBe(i));
    expect(Number.isNaN(m.items[0].gap)).toBe(true);
    // Only the columns the drawn arrows use
    const used = new Set(m.items.flatMap((i) => [i.from, i.to]).filter((p) => p >= 0));
    expect(used.size).toBe(m.participants.length);
    expect(all.drawn).toBe(all.arrows);
    expect(all.tooMany).toBe(false);
  });

  it('asks the store for the streams and records the filters let through', async () => {
    const store = new LogStore();
    for (const m of demoMessages(1)) store.ingest(m);
    const meta = store.meta();
    const cmd = meta.streams.find(
      (st) => meta.sites.find((x) => x.id === st.site)?.event === 'cmd',
    )!.id;
    const only = await store.sequence({ t0: 0, t1: 1e9, limit: 1e5, streams: [cmd] });
    expect(only.rows.length).toBeGreaterThan(0);
    expect(only.rows.every((r) => r.row.stream === cmd)).toBe(true);
    const all = await store.sequence({ t0: 0, t1: 1e9, limit: 1e5 });
    const text = await store.sequence({ t0: 0, t1: 1e9, limit: 1e5, text: 'read' });
    expect(text.rows.length).toBeGreaterThan(0);
    expect(text.rows.length).toBeLessThan(all.rows.length);
    const level = await store.sequence({ t0: 0, t1: 1e9, limit: 1e5, maxLevel: 0 });
    expect(level.rows).toHaveLength(0);
    // The newest records when the window holds more than asked for
    const newest = await store.sequence({ t0: 0, t1: 1e9, limit: 5, anchor: 'end' });
    expect(newest.truncated).toBe(true);
    expect(newest.rows.map((r) => r.row.seq)).toEqual(all.rows.slice(-5).map((r) => r.row.seq));
  });
});

describe('sequence: guest calls and contain rules', () => {
  const f = (name: string, type = FT_U32): FieldInfo => ({
    name,
    type,
    flags: 0,
    width: 4,
    names: [],
  });
  const base = { file: 'x.c', line: 1, value: '', duration: '', level: 2 };
  const CALL_B: SiteInfo = {
    ...base,
    id: 1,
    kind: KIND_BEGIN,
    cls: 'logpoint',
    event: 'scsi_call',
    tmpl: 'pc {selector}',
    from: '',
    to: '',
    fields: [f('selector', FT_STR)],
  };
  const CALL_E: SiteInfo = { ...CALL_B, id: 2, kind: KIND_END, tmpl: 'return' };
  const SEL: SiteInfo = {
    ...base,
    id: 3,
    kind: KIND_INSTANT,
    cls: 'bus',
    event: 'select',
    tmpl: 'select {initiator} -> {target}',
    from: 'initiator',
    to: 'target',
    fields: [f('initiator'), f('target')],
  };
  const CMD_B: SiteInfo = { ...SEL, id: 4, kind: KIND_BEGIN, event: 'cmd', tmpl: 'cmd' };
  const CMD_E: SiteInfo = {
    ...SEL,
    id: 5,
    kind: KIND_END,
    event: 'done',
    tmpl: 'done',
    from: 'target',
    to: 'initiator',
  };

  // A store with one guest call holding a bus command, and one command outside
  function calls(): LogStore {
    const w = new WireWriter();
    const store = new LogStore();
    for (const s of [CALL_B, CALL_E, SEL, CMD_B, CMD_E]) store.ingest(w.site(s));
    store.ingest(w.source({ id: 1, path: 'machine.debug.logpoints.entries[0]', cls: 'logpoint' }));
    store.ingest(w.source({ id: 2, path: 'machine.bus', cls: 'bus' }));
    const rec = (
      site: SiteInfo,
      src: number,
      span: number,
      time: number,
      values: (number | string)[],
    ) =>
      store.ingest(
        w.record(
          {
            site: site.id,
            source: src,
            span,
            parent: 0,
            level: 2,
            pc: 0,
            instr: time,
            time,
            values,
          },
          site.fields,
        ),
      );
    rec(CALL_B, 1, 1, 100, ['5']);
    rec(SEL, 2, 0, 150, [7, 0]);
    rec(CMD_B, 2, 2, 200, [7, 0]);
    rec(CMD_E, 2, 2, 300, [7, 0]);
    rec(CALL_E, 1, 1, 400, ['5']);
    rec(CMD_B, 2, 3, 500, [7, 0]); // outside every call
    rec(CMD_E, 2, 3, 600, [7, 0]);
    return store;
  }

  const profile: Profile = {
    v: 1,
    name: 't',
    names: { selector: { '5': 'SCSIRead' }, initiator: { '7': 'Mac' } },
    timeline: {
      lanes: [{ match: { cls: 'logpoint', event: 'scsi_call' }, label: '{selector}' }],
      contain: [
        { inner: { cls: 'bus', event: 'cmd' }, outer: { cls: 'logpoint', event: 'scsi_call' } },
      ],
    },
  };

  it('draws a guest call as a message with the commands it contains under it', async () => {
    const store = calls();
    const meta = store.meta();
    const { rows } = await store.sequence({ t0: 0, t1: 1000, limit: 1000 });
    const streams = callStreams(meta, profile);
    expect(streams.length).toBe(1);
    const spans = await store.spansIn({ t0: 0, t1: 1000, streams, limit: 100, withValues: true });
    const all = mergeRows(rows, callRows(spans, 1000));
    const m = buildSequence(all, meta, profile, { depth: 0, expanded: new Set(), limit: 400 });
    // At depth 0: the call (a message on the guest's column) and the command outside it
    const col = m.participants.findIndex((p) => p.label === CALL_LABEL);
    expect(col).toBeGreaterThanOrEqual(0);
    const call = m.items.find((i) => i.event === 'scsi_call' && i.begin)!;
    expect(call.arrow).toBe(true);
    expect(call.from).toBe(col);
    expect(call.to).toBe(col);
    expect(call.text).toBe('scsi_call SCSIRead');
    expect(call.hidden).toBeGreaterThan(0);
    expect(m.items.filter((i) => i.event === 'cmd').map((i) => i.span)).toEqual([3]);
    // One level more: the command inside the call, nested under it
    const deep = buildSequence(all, meta, profile, { depth: 1, expanded: new Set(), limit: 400 });
    const inner = deep.items.find((i) => i.event === 'cmd' && i.span === 2)!;
    expect(inner.parent).toBe(1);
    expect(inner.depth).toBe(1);
    // The call's activation spans its begin to its return, on its column
    expect(deep.activations.find((a) => a.span === 1)!.participant).toBe(col);
    // Arrows read "→" wherever they are drawn
    const sel = deep.items.find((i) => i.event === 'select');
    expect(sel!.text).toBe('select 7 → 0');
    expect(deep.items.every((i) => !i.text.includes('->'))).toBe(true);
    // Every declared event is in the colours' domain
    expect(deep.events).toEqual(expect.arrayContaining(['scsi_call', 'cmd', 'done', 'select']));
  });
  // A store of the given records (site, source, span, time, values)
  function storeOf(recs: [SiteInfo, number, number, number, (number | string)[]][]): LogStore {
    const w = new WireWriter();
    const store = new LogStore();
    for (const s of [CALL_B, CALL_E, SEL, CMD_B, CMD_E, NOTE]) store.ingest(w.site(s));
    store.ingest(w.source({ id: 1, path: 'machine.debug.logpoints.entries[0]', cls: 'logpoint' }));
    store.ingest(w.source({ id: 2, path: 'machine.bus', cls: 'bus' }));
    for (const [site, source, span, time, values] of recs)
      store.ingest(
        w.record(
          { site: site.id, source, span, parent: 0, level: 2, pc: 0, instr: time, time, values },
          site.fields,
        ),
      );
    return store;
  }
  // A record on a target alone (no sender): a note on its column
  const NOTE: SiteInfo = {
    ...SEL,
    id: 6,
    event: 'phase',
    tmpl: 'phase',
    from: '',
    to: 'target',
    fields: [f('target')],
  };

  it('draws a call directly followed by its return as one row with its duration', async () => {
    const store = storeOf([
      [CALL_B, 1, 1, 100, ['5']],
      [CALL_E, 1, 1, 117, ['5']],
      [CALL_B, 1, 2, 1000, ['5']],
      [CALL_E, 1, 2, 1017, ['5']],
    ]);
    const meta = store.meta();
    const spans = await store.spansIn({
      t0: 0,
      t1: 2000,
      streams: callStreams(meta, profile),
      limit: 100,
      withValues: true,
    });
    const m = buildSequence(callRows(spans, 2000), meta, profile, {
      depth: 0,
      expanded: new Set(),
      limit: 400,
    });
    expect(m.items).toHaveLength(2);
    expect(m.items[0].text).toBe('scsi_call SCSIRead · 17 ns');
    expect(m.items[0].duration).toBe(17);
    expect(m.items[0].endText).toBe('return');
    expect(m.items[1].gap).toBe(900);
    expect(m.arrows).toBe(2);
    expect(m.activations).toHaveLength(0);
  });

  it('closes a span whose end was filtered out at the next row on its column', async () => {
    const store = storeOf([
      [CMD_B, 2, 1, 100, [7, 0]],
      [CMD_E, 2, 1, 150, [7, 0]],
      [CMD_B, 2, 2, 200, [7, 0]],
      [CMD_E, 2, 2, 250, [7, 0]],
      [CMD_B, 2, 3, 300, [7, 0]],
      [CMD_E, 2, 3, 350, [7, 0]],
    ]);
    const meta = store.meta();
    const cmd = meta.streams.find((st) => st.site === CMD_B.id)!.id;
    // The commands alone, as the event filter asks
    const { rows } = await store.sequence({ t0: 0, t1: 1000, limit: 100, streams: [cmd] });
    const m = buildSequence(rows, meta, null, { depth: 0, expanded: new Set(), limit: 400 });
    expect(m.items).toHaveLength(3);
    // No activation stacks on another: each ends where the next begins
    expect(m.activations.map((a) => [a.first, a.last, a.level])).toEqual([
      [0, 0, 0],
      [1, 1, 0],
      [2, 2, 0],
    ]);
  });

  it('leaves out a participant with no arrow drawn', async () => {
    const store = storeOf([
      [CMD_B, 2, 1, 100, [7, 0]],
      [CMD_E, 2, 1, 150, [7, 0]],
      [NOTE, 2, 0, 200, [3]],
    ]);
    const meta = store.meta();
    const { rows } = await store.sequence({ t0: 0, t1: 1000, limit: 100 });
    const m = buildSequence(rows, meta, null, { depth: 0, expanded: new Set(), limit: 400 });
    expect(m.participants.map((p) => p.label)).toEqual(['Mac (ID 7)', 'target 0']);
    expect(m.items.some((i) => i.event === 'phase')).toBe(false);
  });

  it("matches the text filter on the record's text as shown or as written", async () => {
    const store = storeOf([
      [CALL_B, 1, 1, 100, ['5']],
      [CALL_E, 1, 1, 117, ['5']],
    ]);
    const shown = await store.rows({
      text: 'scsiread',
      names: profile.names,
      limit: 10,
      anchor: 'start',
    });
    expect(shown.map((r) => r.time)).toEqual([100]);
    const none = await store.rows({ text: 'scsiread', limit: 10, anchor: 'start' });
    expect(none).toHaveLength(0);
    const raw = await store.rows({
      text: 'pc 5',
      names: profile.names,
      limit: 10,
      anchor: 'start',
    });
    expect(raw.map((r) => r.time)).toEqual([100]);
    const cols = await store.columns({
      streams: store.meta().streams.map((st) => st.id),
      text: 'scsiread',
      names: profile.names,
    });
    expect(cols.length).toBe(1);
  });
});
