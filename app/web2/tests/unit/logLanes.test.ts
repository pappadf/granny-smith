// The Timeline's lanes: the plan from the meta and a profile's rules, the
// marks of a window (spans, states, instants with a duration, counters,
// density from the rollups, markers), nesting by parent span and by a
// contain rule, the rows and the range totals; driven by the real store.

import { describe, expect, it } from 'vitest';
import { LogStore } from '@/logstore/store';
import { WireWriter } from '@/logstore/wire';
import { demoMessages } from '@/logstore/demo';
import {
  buildTimeline,
  drawnRecords,
  colorKey,
  idleLanes,
  fetchTimeline,
  fillTemplate,
  laneRows,
  naturalCompare,
  planLanes,
  rangeTotals,
  subLane,
  type LanePlan,
  type TimelineModel,
} from '@/logstore/lanes';
import type { Profile } from '@/logstore/profile';
import {
  FT_ENUM,
  FT_U32,
  KIND_BEGIN,
  KIND_END,
  KIND_INSTANT,
  KIND_STATE,
  KIND_TEXT,
  type FieldInfo,
  type SiteInfo,
  type StoreMeta,
} from '@/logstore/types';

// A store holding the demo run
function demoStore(seconds = 1): LogStore {
  const s = new LogStore();
  for (const m of demoMessages(seconds)) s.ingest(m);
  return s;
}

// The plan and the marks of [t0, t1]
async function timeline(
  store: LogStore,
  profile: Profile | null,
  t0: number,
  t1: number,
  limit = 100000,
): Promise<{ meta: StoreMeta; plan: LanePlan; model: TimelineModel }> {
  const meta = store.meta();
  const plan = planLanes(meta, profile);
  const input = await fetchTimeline(store, plan, t0, t1, meta.tmax, {
    limit,
    binWidth: 1e6,
    spanLimit: 100000,
  });
  return { meta, plan, model: buildTimeline(plan, input) };
}

// The stream id of (class, event)
function streamOf(meta: StoreMeta, cls: string, event: string): number {
  const site = meta.sites.find((s) => s.cls === cls && s.event === event)!;
  return meta.streams.find((st) => st.site === site.id)!.id;
}

describe('timeline lanes: plan', () => {
  it('gives each source a lane, grouped by its path, drawn by the declared kind', () => {
    const meta = demoStore().meta();
    const plan = planLanes(meta, null);
    const cmd = plan.streams.get(streamOf(meta, 'scsi_bus', 'cmd'))!;
    const done = plan.streams.get(streamOf(meta, 'scsi_bus', 'done'))!;
    const select = plan.streams.get(streamOf(meta, 'scsi_bus', 'select'))!;
    expect(cmd.draw).toBe('span');
    expect(done.draw).toBe('end');
    // The begin and its end share the source's lane; its instants draw on
    // a lane of their own beside it, each named by its events
    expect(done.lane).toBe(cmd.lane);
    expect(select.lane).not.toBe(cmd.lane);
    expect(plan.lanes.get(cmd.lane)!.group).toBe('machine.scsi');
    expect(plan.lanes.get(select.lane)!.group).toBe('machine.scsi');
    const tail = plan.lanes.get(cmd.lane)!.label.split(' · ')[0];
    expect(plan.lanes.get(cmd.lane)!.label).toBe(`${tail} · cmd`);
    const selLabel = plan.lanes.get(select.lane)!.label;
    expect(selLabel.startsWith(`${tail} · `)).toBe(true);
    expect(selLabel).toContain('select');
    expect(plan.streams.get(streamOf(meta, 'logpoint', 'task'))!.draw).toBe('state');
    expect(plan.streams.get(streamOf(meta, 'scc', 'queued'))!.draw).toBe('counter');
    const llap = plan.streams.get(streamOf(meta, 'atalk_llap', 'frame'))!;
    expect(llap.draw).toBe('instant');
    expect(llap.site.fields[llap.duration].name).toBe('wire');
    // The screen's frames are the frame lane, not a lane of ticks
    expect(plan.showFrames).toBe(true);
    expect(plan.streams.has(streamOf(meta, 'screen', 'frame'))).toBe(false);
    // A click is a marker by default
    expect(plan.markers.map((m) => m.rule.match.cls)).toContain('host_mouse');
  });

  it('applies the rules: re-kind, name, hide, split', () => {
    const meta = demoStore().meta();
    const profile: Profile = {
      v: 1,
      name: 't',
      timeline: {
        lanes: [
          { match: { cls: 'scc' }, kind: 'instant' },
          { match: { cls: 'atalk_llap' }, lane: 'LocalTalk medium' },
          { match: { cls: 'via6522' }, hidden: true },
          { match: { cls: 'scsi_bus', event: 'cmd' }, split: 'target' },
        ],
      },
    };
    const plan = planLanes(meta, profile);
    expect(plan.streams.get(streamOf(meta, 'scc', 'queued'))!.draw).toBe('instant');
    const llap = plan.streams.get(streamOf(meta, 'atalk_llap', 'frame'))!;
    expect(plan.lanes.get(llap.lane)!.label).toBe('LocalTalk medium');
    expect([...plan.streams.values()].some((s) => s.site.cls === 'via6522')).toBe(false);
    const cmd = plan.streams.get(streamOf(meta, 'scsi_bus', 'cmd'))!;
    expect(plan.lanes.get(cmd.lane)!.split).toBe('target');
    // The split lane's end closes its spans; the source's instants keep its lane
    expect(plan.streams.get(streamOf(meta, 'scsi_bus', 'done'))!.lane).toBe(cmd.lane);
    expect(plan.streams.get(streamOf(meta, 'scsi_bus', 'select'))!.lane).not.toBe(cmd.lane);
  });
});

describe('timeline lanes: marks', () => {
  it('draws spans from begin to end, under their parent span', async () => {
    const { meta, plan, model } = await timeline(demoStore(), null, 0, 1e9);
    const cmdStream = streamOf(meta, 'scsi_bus', 'cmd');
    const cmds = model.items.filter((i) => i.stream === cmdStream);
    expect(cmds.length).toBeGreaterThan(5);
    for (const c of cmds) {
      expect(c.type).toBe('bar');
      expect(c.t1).toBeGreaterThan(c.t0);
      expect(c.parent).toBeGreaterThan(0);
    }
    // The bus lane nests under the lane of the guest calls it runs inside
    const callLane = plan.streams.get(streamOf(meta, 'logpoint', 'scsi_call'))!.lane;
    expect(model.nest.get(plan.streams.get(cmdStream)!.lane)).toBe(callLane);
    const rows = laneRows(plan, {
      splitValues: model.splitValues,
      nest: model.nest,
      collapsed: new Set(),
    });
    const ci = rows.findIndex((r) => r.key === callLane);
    const bi = rows.findIndex((r) => r.key === plan.streams.get(cmdStream)!.lane);
    expect(bi).toBeGreaterThan(ci);
    expect(rows[bi].depth).toBe(rows[ci].depth + 1);
  });

  it('draws an instant with a duration as a bar of that length (the medium lane)', async () => {
    const { meta, plan, model } = await timeline(demoStore(), null, 0, 1e9);
    const llap = streamOf(meta, 'atalk_llap', 'frame');
    const frames = model.items.filter((i) => i.stream === llap);
    expect(frames.length).toBeGreaterThan(0);
    for (const f of frames) {
      expect(f.type).toBe('bar');
      expect(f.t1 - f.t0).toBe(Number(f.values![4]));
    }
    // Frames never overlap on the wire
    const sorted = [...frames].sort((a, b) => a.t0 - b.t0);
    for (let i = 1; i < sorted.length; i++)
      expect(sorted[i].t0).toBeGreaterThanOrEqual(sorted[i - 1].t1);
    // ... and nest under the transactions that carry them
    const atpLane = plan.streams.get(streamOf(meta, 'atalk_atp', 'treq'))!.lane;
    expect(model.nest.get(plan.streams.get(llap)!.lane)).toBe(atpLane);
  });

  it('draws a state until the next change, and colours a run by how it ended', async () => {
    const store = demoStore();
    const profile: Profile = {
      v: 1,
      name: 't',
      timeline: {
        lanes: [
          {
            match: { cls: 'logpoint', event: 'task' },
            split: 'task',
            colorBy: 'reason',
            colorFrom: 'end',
          },
        ],
      },
    };
    const t0 = 2e8;
    const t1 = 6e8;
    const { meta, plan, model } = await timeline(store, profile, t0, t1);
    const task = streamOf(meta, 'logpoint', 'task');
    const runs = model.items.filter((i) => i.stream === task).sort((a, b) => a.t0 - b.t0);
    // The first run is the value held at t0 (the prior record)
    expect(runs[0].t0).toBe(t0);
    for (let i = 1; i < runs.length; i++) expect(runs[i].t0).toBe(runs[i - 1].t1);
    // Each run's colour is the reason of the record that ended it
    for (let i = 0; i < runs.length - 1; i++) {
      const reason = runs[i + 1].values![1] === 0 ? 'blocked' : 'preempted';
      expect(runs[i].color).toBe(colorKey('reason', reason));
    }
    expect([...model.legend.values()].sort()).toEqual(['reason: blocked', 'reason: preempted']);
    // One sub-lane per task, each run on its task's row
    const lane = plan.streams.get(task)!.lane;
    expect(model.splitValues.get(lane)!.size).toBeGreaterThan(2);
    for (const r of runs) expect(r.lane).toBe(subLane(lane, r.value!));
    const rows = laneRows(plan, {
      splitValues: model.splitValues,
      nest: model.nest,
      collapsed: new Set(),
    });
    expect(rows.filter((r) => r.key.startsWith(lane + '=')).length).toBe(
      model.splitValues.get(lane)!.size,
    );
    // Range totals: the time per value covers the range
    const totals = rangeTotals(model, rows, t0, t1);
    const held = totals
      .filter((t) => t.key.startsWith(lane + '='))
      .reduce((n, t) => n + t.states.reduce((m, s) => m + s.time, 0), 0);
    expect(held).toBeCloseTo(t1 - t0, -3);
  });

  it('places markers at the clicks, a counter line, and frame times', async () => {
    const { model } = await timeline(demoStore(), null, 0, 1e9);
    expect(model.markers.map((m) => m.t)).toEqual([3e8, 7e8]);
    expect(model.markers[0].label).toBe('click');
    expect(model.counters.length).toBe(1);
    expect(model.counters[0].points.length).toBeGreaterThan(100);
    expect(model.frames.length).toBe(61); // 60 a second, both ends included
    // The frames count among the window's records, as the Table counts them
    expect(model.frameRecords).toBe(61);
  });

  it('counts the frames among the records drawn, unless the filters leave them out', async () => {
    const store = demoStore();
    const meta = store.meta();
    const frame = streamOf(meta, 'screen', 'frame');
    const opts = { limit: 100000, binWidth: 1e6, spanLimit: 100000 };
    const all = planLanes(meta, null);
    const withFrames = buildTimeline(all, await fetchTimeline(store, all, 0, 1e9, meta.tmax, opts));
    const others = meta.streams.map((s) => s.id).filter((id) => id !== frame);
    const only = planLanes(meta, null, others);
    const without = buildTimeline(only, await fetchTimeline(store, only, 0, 1e9, meta.tmax, opts));
    expect(drawnRecords(withFrames, 0, 1e9) - drawnRecords(without, 0, 1e9)).toBe(61);
    // Binned (past the rows asked for), the frames count from the bins
    const binned = buildTimeline(
      all,
      await fetchTimeline(store, all, 0, 1e9, meta.tmax, { ...opts, limit: 10 }),
    );
    // (the bins cover [t0, t1): the frame at t1 falls past them)
    expect(binned.frameRecords).toBeGreaterThanOrEqual(60);
    expect(binned.frameRecords).toBeLessThanOrEqual(61);
  });

  it('answers a busy window with density bars from the rollup', async () => {
    const { meta, model } = await timeline(demoStore(), null, 0, 1e9, 10);
    const task = streamOf(meta, 'logpoint', 'task');
    const dens = model.items.filter((i) => i.stream === task);
    expect(dens.length).toBeGreaterThan(0);
    // ... but for the value held since the newest change, which the rollup
    // cannot know: a run from it to the window's end
    const runs = dens.filter((d) => d.type !== 'density');
    expect(runs.length).toBe(1);
    expect(runs[0].t1).toBe(Math.min(1e9, meta.tmax));
    expect(runs[0].open).toBe('right');
    const via = model.items.filter((i) => i.stream === streamOf(meta, 'via6522', ''));
    expect(via.every((d) => d.type === 'density' && d.frac! > 0 && d.frac! <= 1)).toBe(true);
  });

  it('counts records and spans in a range', async () => {
    const { meta, plan, model } = await timeline(demoStore(), null, 0, 1e9);
    const rows = laneRows(plan, {
      splitValues: model.splitValues,
      nest: model.nest,
      collapsed: new Set(),
    });
    const lane = plan.streams.get(streamOf(meta, 'scsi_bus', 'cmd'))!.lane;
    const t = rangeTotals(model, rows, 0, 1e9).find((x) => x.key === lane)!;
    expect(t.spans).toBeGreaterThan(5);
    expect(t.meanSpan).toBeGreaterThan(3e5);
    // The selections, on the lane beside, are records, not spans
    const sel = plan.streams.get(streamOf(meta, 'scsi_bus', 'select'))!.lane;
    const s = rangeTotals(model, rows, 0, 1e9).find((x) => x.key === sel)!;
    expect(s.count).toBeGreaterThan(0);
    expect(s.spans).toBe(0);
  });

  it('counts an instant with a duration as a record, never a span', async () => {
    const { meta, plan, model } = await timeline(demoStore(), null, 0, 1e9);
    const llap = plan.streams.get(streamOf(meta, 'atalk_llap', 'frame'))!;
    const bars = model.items.filter((i) => i.stream === llap.stream && i.type === 'bar');
    expect(bars.length).toBeGreaterThan(0);
    const rows = laneRows(plan, {
      splitValues: model.splitValues,
      nest: model.nest,
      collapsed: new Set(),
    });
    const t = rangeTotals(model, rows, 0, 1e9).find((x) => x.key === llap.lane)!;
    expect(t.count).toBeGreaterThanOrEqual(bars.length);
    expect(t.spans).toBe(0);
  });

  it('hides the lanes of a collapsed group', async () => {
    const { plan, model } = await timeline(demoStore(), null, 0, 1e9);
    const rows = laneRows(plan, {
      splitValues: model.splitValues,
      nest: model.nest,
      collapsed: new Set(['appletalk']),
    });
    const g = rows.find((r) => r.key === 'group:appletalk')!;
    expect(g.collapsed).toBe(true);
    expect(rows.some((r) => r.kind === 'lane' && r.group === 'appletalk')).toBe(false);
  });
});

describe('timeline lanes: contain rules', () => {
  const f = (name: string): FieldInfo => ({ name, type: FT_U32, flags: 0, width: 4, names: [] });
  const base = { file: 'x.c', line: 1, value: '', duration: '', from: '', to: '', level: 2 };
  const CALL_B: SiteInfo = {
    ...base,
    id: 1,
    kind: KIND_BEGIN,
    cls: 'logpoint',
    event: 'call',
    tmpl: '',
    fields: [f('sel')],
  };
  const CALL_E: SiteInfo = {
    ...base,
    id: 2,
    kind: KIND_END,
    cls: 'logpoint',
    event: 'call',
    tmpl: '',
    fields: [],
  };
  const CMD_B: SiteInfo = {
    ...base,
    id: 3,
    kind: KIND_BEGIN,
    cls: 'bus',
    event: 'cmd',
    tmpl: '',
    fields: [f('op')],
  };
  const CMD_E: SiteInfo = {
    ...base,
    id: 4,
    kind: KIND_END,
    cls: 'bus',
    event: 'done',
    tmpl: '',
    fields: [],
  };

  it('nests a span with no parent under the span of another source containing it', async () => {
    const w = new WireWriter();
    const store = new LogStore();
    const sites = [CALL_B, CALL_E, CMD_B, CMD_E];
    for (const s of sites) store.ingest(w.site(s));
    store.ingest(w.source({ id: 1, path: 'machine.debug.logpoints.entries[0]', cls: 'logpoint' }));
    store.ingest(w.source({ id: 2, path: 'machine.bus', cls: 'bus' }));
    const rec = (site: SiteInfo, source: number, span: number, time: number, values: number[]) =>
      store.ingest(
        w.record(
          { site: site.id, source, span, parent: 0, level: 2, pc: 0, instr: time, time, values },
          site.fields,
        ),
      );
    rec(CALL_B, 1, 1, 100, [5]);
    rec(CMD_B, 2, 2, 200, [0]);
    rec(CMD_E, 2, 2, 300, []);
    rec(CALL_E, 1, 1, 400, []);
    rec(CMD_B, 2, 3, 500, [1]); // outside every call
    rec(CMD_E, 2, 3, 600, []);
    const profile: Profile = {
      v: 1,
      name: 't',
      timeline: { contain: [{ inner: { cls: 'bus' }, outer: { cls: 'logpoint', event: 'call' } }] },
    };
    const { plan, model } = await timeline(store, profile, 0, 1000);
    const cmds = model.items
      .filter((i) => i.stream === 1 || i.stream === 2)
      .filter((i) => i.span === 2 || i.span === 3);
    expect(cmds.find((i) => i.span === 2)!.parent).toBe(1);
    expect(cmds.find((i) => i.span === 3)!.parent).toBe(0);
    const busLane = [...plan.lanes.values()].find((l) => l.group === 'machine')!.key;
    expect(model.nest.get(busLane)).toBe('src:1');
  });

  it('ends an open span whose stream moved on where it did, not at now', async () => {
    const w = new WireWriter();
    const store = new LogStore();
    for (const s of [CALL_B, CALL_E, CMD_B, CMD_E]) store.ingest(w.site(s));
    store.ingest(w.source({ id: 2, path: 'machine.bus', cls: 'bus' }));
    const rec = (site: SiteInfo, span: number, parent: number, time: number) =>
      store.ingest(
        w.record(
          {
            site: site.id,
            source: 2,
            span,
            parent,
            level: 2,
            pc: 0,
            instr: time,
            time,
            values: [0],
          },
          site.fields,
        ),
      );
    rec(CMD_B, 1, 0, 100); // never ends
    rec(CMD_B, 2, 1, 150); // nested in it: no sign it was lost
    rec(CMD_E, 2, 0, 180);
    rec(CMD_B, 3, 0, 300); // a later one that ends: span 1 was lost
    rec(CMD_E, 3, 0, 400);
    rec(CMD_B, 4, 0, 500); // the newest, still open
    rec(CMD_B, 5, 0, 900);
    rec(CMD_E, 5, 0, 950);
    const { model } = await timeline(store, null, 0, 1000);
    const bar = (span: number) => model.items.find((i) => i.span === span)!;
    expect(bar(1).lost).toBe(true);
    expect(bar(1).t1).toBe(300);
    expect(bar(4).lost).toBe(true);
    expect(bar(4).t1).toBe(900);
    expect(bar(3).lost).toBeUndefined();
  });

  it('keeps a span open to now while nothing later of its stream has ended', async () => {
    const w = new WireWriter();
    const store = new LogStore();
    for (const s of [CALL_B, CALL_E, CMD_B, CMD_E]) store.ingest(w.site(s));
    store.ingest(w.source({ id: 2, path: 'machine.bus', cls: 'bus' }));
    const rec = (site: SiteInfo, span: number, time: number) =>
      store.ingest(
        w.record(
          {
            site: site.id,
            source: 2,
            span,
            parent: 0,
            level: 2,
            pc: 0,
            instr: time,
            time,
            values: [0],
          },
          site.fields,
        ),
      );
    rec(CMD_B, 1, 100);
    rec(CMD_E, 1, 200);
    rec(CMD_B, 2, 300);
    rec(CMD_B, 3, 400);
    const { model } = await timeline(store, null, 0, 1000);
    const open = model.items.filter((i) => i.span === 2 || i.span === 3);
    expect(open.every((i) => i.open === 'right' && !i.lost && i.t1 === 400)).toBe(true);
  });

  it('lays out the same whatever order the spans arrive in, the contain rule first', async () => {
    const w = new WireWriter();
    const store = new LogStore();
    const CTL_B: SiteInfo = { ...CALL_B, id: 5, cls: 'ctl', event: 'op' };
    const CTL_E: SiteInfo = { ...CALL_E, id: 6, cls: 'ctl', event: 'op' };
    for (const s of [CALL_B, CALL_E, CMD_B, CMD_E, CTL_B, CTL_E]) store.ingest(w.site(s));
    store.ingest(w.source({ id: 1, path: 'machine.debug.logpoints.entries[0]', cls: 'logpoint' }));
    store.ingest(w.source({ id: 2, path: 'machine.bus', cls: 'bus' }));
    store.ingest(w.source({ id: 3, path: 'machine.ctl', cls: 'ctl' }));
    const rec = (site: SiteInfo, source: number, span: number, parent: number, time: number) =>
      store.ingest(
        w.record(
          { site: site.id, source, span, parent, level: 2, pc: 0, instr: time, time, values: [0] },
          site.fields,
        ),
      );
    // A command with a core parent on the controller, inside a guest call
    rec(CALL_B, 1, 1, 0, 100);
    rec(CTL_B, 3, 9, 0, 150);
    rec(CMD_B, 2, 2, 9, 200);
    rec(CMD_E, 2, 2, 0, 300);
    rec(CTL_E, 3, 9, 0, 350);
    rec(CALL_E, 1, 1, 0, 400);
    const profile: Profile = {
      v: 1,
      name: 't',
      timeline: { contain: [{ inner: { cls: 'bus' }, outer: { cls: 'logpoint', event: 'call' } }] },
    };
    const meta = store.meta();
    const plan = planLanes(meta, profile);
    const input = await fetchTimeline(store, plan, 0, 1000, meta.tmax, {
      limit: 1000,
      binWidth: 1,
      spanLimit: 1000,
    });
    const a = buildTimeline(plan, input);
    const b = buildTimeline(plan, {
      ...input,
      spans: [...input.spans].reverse(),
      windows: [...input.windows].reverse(),
    });
    expect(plan.nest.get('src:2')).toBe('src:1');
    expect([...a.nest]).toEqual([...b.nest]);
    expect(a.nest.get('src:2')).toBe('src:1');
    expect(a.items.map((i) => i.seq)).toEqual(b.items.map((i) => i.seq));
  });

  it('keeps the nesting when the outer lane is idle, showing it as a heading', async () => {
    const w = new WireWriter();
    const store = new LogStore();
    for (const s of [CALL_B, CALL_E, CMD_B, CMD_E]) store.ingest(w.site(s));
    store.ingest(w.source({ id: 1, path: 'machine.debug.logpoints.entries[0]', cls: 'logpoint' }));
    store.ingest(w.source({ id: 2, path: 'machine.bus', cls: 'bus' }));
    const rec = (site: SiteInfo, source: number, span: number, time: number) =>
      store.ingest(
        w.record(
          {
            site: site.id,
            source,
            span,
            parent: 0,
            level: 2,
            pc: 0,
            instr: time,
            time,
            values: [0],
          },
          site.fields,
        ),
      );
    rec(CALL_B, 1, 1, 100);
    rec(CMD_B, 2, 2, 200);
    rec(CMD_E, 2, 2, 300);
    rec(CALL_E, 1, 1, 400);
    rec(CMD_B, 2, 3, 500);
    rec(CMD_E, 2, 3, 600);
    const profile: Profile = {
      v: 1,
      name: 't',
      timeline: { contain: [{ inner: { cls: 'bus' }, outer: { cls: 'logpoint', event: 'call' } }] },
    };
    // Both windows lay the bus lane out under the calls' lane, in its group
    const layout = async (t0: number, t1: number) => {
      const { plan, model } = await timeline(store, profile, t0, t1);
      const idle = idleLanes(plan, model);
      return {
        idle,
        rows: laneRows(plan, {
          splitValues: model.splitValues,
          nest: model.nest,
          collapsed: new Set(),
          hidden: idle,
        }),
      };
    };
    const busy = await layout(0, 1000);
    const quiet = await layout(450, 700); // only the command outside every call
    expect(quiet.idle.has('src:1')).toBe(true);
    const pick = (rows: typeof busy.rows) =>
      rows.map((r) => ({ key: r.key, depth: r.depth, group: r.group }));
    expect(pick(quiet.rows)).toEqual(pick(busy.rows));
    expect(quiet.rows.find((r) => r.key === 'src:1')!.idle).toBe(true);
    expect(busy.rows.find((r) => r.key === 'src:1')!.idle).toBeUndefined();
  });

  it('fills a label template with display names', () => {
    const site: SiteInfo = { ...CALL_B, fields: [f('sel'), f('target')] };
    const p: Profile = { v: 1, name: 't', names: { target: { '7': 'Mac' } } };
    expect(fillTemplate('{sel} to {target} {nope}', site, [3, 7], p)).toBe('3 to Mac {nope}');
  });
});

describe('timeline lanes: order and empty lanes', () => {
  const SEL: SiteInfo = {
    id: 1,
    level: 2,
    kind: KIND_INSTANT,
    line: 1,
    file: 'x.c',
    cls: 'bus_device',
    event: 'select',
    tmpl: '',
    value: '',
    duration: '',
    from: '',
    to: '',
    fields: [{ name: 'target', type: FT_U32, flags: 0, width: 4, names: [] }],
  };

  // A store with one record on each of device[n] for the given n, in that order
  function devices(ns: number[]): LogStore {
    const w = new WireWriter();
    const store = new LogStore();
    store.ingest(w.site(SEL));
    ns.forEach((n, i) => {
      store.ingest(
        w.source({ id: i + 1, path: `machine.scsi.bus.device[${n}]`, cls: 'bus_device' }),
      );
      store.ingest(
        w.record(
          {
            site: SEL.id,
            source: i + 1,
            span: 0,
            parent: 0,
            level: 2,
            pc: 0,
            instr: i,
            time: 100 * (i + 1),
            values: [n],
          },
          SEL.fields,
        ),
      );
    });
    return store;
  }

  const rowsOf = (plan: LanePlan, hidden?: Set<string>) =>
    laneRows(plan, { splitValues: new Map(), nest: new Map(), collapsed: new Set(), hidden });

  it('compares names with their numbers by value', () => {
    const names = ['device[10]', 'device[2]', 'device[1]', 'bus', 'device[02]', 'Device[3]'];
    expect([...names].sort(naturalCompare)).toEqual([
      'bus',
      'device[1]',
      'device[02]',
      'device[2]',
      'Device[3]',
      'device[10]',
    ]);
    expect(naturalCompare('machine.scsi', 'machine.scsi.bus')).toBeLessThan(0);
  });

  it('orders sibling lanes naturally, within their group', () => {
    const plan = planLanes(devices([10, 2, 0, 1]).meta(), null);
    const rows = rowsOf(plan);
    expect(rows.filter((r) => r.kind === 'group').map((r) => r.label)).toEqual([
      'machine.scsi.bus',
    ]);
    expect(rows.filter((r) => r.kind === 'lane').map((r) => r.label)).toEqual([
      'device[0]',
      'device[1]',
      'device[2]',
      'device[10]',
    ]);
  });

  it('finds the lanes idle in a window, and leaves hidden lanes out of the rows', async () => {
    // device[0], [1], [2] have one record each, at 100, 200 and 300 ns
    const store = devices([0, 1, 2]);
    const { plan, model } = await timeline(store, null, 150, 250);
    const idle = idleLanes(plan, model);
    const labels = (keys: Iterable<string>) =>
      [...keys].map((k) => plan.lanes.get(k)!.label).sort();
    expect(labels(idle)).toEqual(['device[0]', 'device[2]']);
    expect(
      rowsOf(plan, idle)
        .filter((r) => r.kind === 'lane')
        .map((r) => r.label),
    ).toEqual(['device[1]']);
    expect(rowsOf(plan).filter((r) => r.kind === 'lane').length).toBe(3);
    // A window holding every record leaves no lane idle
    const all = await timeline(store, null, 0, 400);
    expect(idleLanes(all.plan, all.model).size).toBe(0);
  });
});

describe('timeline lanes: labels and colours', () => {
  const f = (name: string, names: string[] = []): FieldInfo => ({
    name,
    type: names.length ? FT_ENUM : FT_U32,
    flags: 0,
    width: 4,
    names,
  });
  const base = { file: 'x.c', line: 1, value: '', duration: '', from: '', to: '', level: 2 };
  const DDP: SiteInfo = {
    ...base,
    id: 1,
    kind: KIND_INSTANT,
    cls: 'appletalk',
    event: 'ddp',
    tmpl: '',
    fields: [f('type', ['ddp', 'rtmp', 'nbp'])],
  };
  const TEXT: SiteInfo = {
    ...base,
    id: 2,
    kind: KIND_TEXT,
    cls: 'appletalk',
    event: '',
    tmpl: '%s',
    fields: [],
  };
  const TREQ: SiteInfo = {
    ...base,
    id: 3,
    kind: KIND_INSTANT,
    cls: 'atalk_atp',
    event: 'treq',
    tmpl: '',
    fields: [f('src')],
  };

  // A store with a stack's lanes: two that would both be "appletalk"
  function stack(): LogStore {
    const w = new WireWriter();
    const store = new LogStore();
    for (const s of [DDP, TEXT, TREQ]) store.ingest(w.site(s));
    store.ingest(w.source({ id: 1, path: 'appletalk', cls: 'appletalk' }));
    store.ingest(w.source({ id: 2, path: '', cls: 'appletalk' }));
    store.ingest(w.source({ id: 3, path: 'appletalk.atp', cls: 'atalk_atp' }));
    const rec = (site: SiteInfo, source: number, time: number, values: (number | string)[]) =>
      store.ingest(
        w.record(
          { site: site.id, source, span: 0, parent: 0, level: 2, pc: 0, instr: time, time, values },
          site.fields,
        ),
      );
    rec(DDP, 1, 100, [0]);
    rec(TEXT, 2, 150, ['hello']);
    rec(TREQ, 3, 200, [10]);
    rec(TREQ, 3, 300, [33]);
    rec(DDP, 1, 400, [2]);
    return store;
  }

  it('makes lane labels unique and split rows "<field> <value>"', async () => {
    const profile: Profile = {
      v: 1,
      name: 't',
      names: { src: { '33': 'server' } },
      timeline: { lanes: [{ match: { cls: 'atalk_atp', event: 'treq' }, split: 'src' }] },
    };
    const { plan, model } = await timeline(stack(), profile, 0, 1000);
    const labels = [...plan.lanes.values()].map((l) => l.label);
    expect(new Set(labels).size).toBe(labels.length);
    expect(labels).toContain('appletalk · ddp');
    expect(labels).toContain('appletalk · text');
    const rows = laneRows(plan, {
      splitValues: model.splitValues,
      nest: model.nest,
      collapsed: new Set(),
    });
    const sub = rows.filter((r) => r.key.includes('='));
    expect(sub.map((r) => r.label)).toEqual(['src 10', 'src server']);
  });

  it('tells two logpoints of one name apart by source, not by repeating the name', async () => {
    const base = { file: 'x.c', line: 1, value: '', duration: '', from: '', to: '', level: 2 };
    const clock = (id: number): SiteInfo => ({
      ...base,
      id,
      kind: KIND_INSTANT,
      cls: 'logpoint',
      event: 'clock',
      tmpl: '',
      fields: [],
    });
    const w = new WireWriter();
    const store = new LogStore();
    for (const s of [clock(1), clock(2)]) store.ingest(w.site(s));
    store.ingest(w.source({ id: 1, path: 'machine.debug.logpoints.entries[0]', cls: 'logpoint' }));
    store.ingest(w.source({ id: 2, path: 'machine.debug.logpoints.entries[1]', cls: 'logpoint' }));
    for (const [site, source, time] of [
      [1, 1, 100],
      [2, 2, 200],
    ])
      store.ingest(
        w.record(
          { site, source, span: 0, parent: 0, level: 2, pc: 0, instr: time, time, values: [] },
          [],
        ),
      );
    const { plan } = await timeline(store, null, 0, 1000);
    const labels = [...plan.lanes.values()].map((l) => l.label).sort();
    expect(labels).toEqual([
      'clock (machine.debug.logpoints.entries[0])',
      'clock (machine.debug.logpoints.entries[1])',
    ]);
  });

  it("keeps a value's colour key domain from the store, not the window", async () => {
    const profile: Profile = {
      v: 1,
      name: 't',
      timeline: { lanes: [{ match: { cls: 'appletalk', event: 'ddp' }, colorBy: 'type' }] },
    };
    const store = stack();
    const a = await timeline(store, profile, 0, 120); // ddp only
    const b = await timeline(store, profile, 0, 1000); // ddp and nbp
    expect(a.model.domain.values.get('type')).toEqual(['ddp', 'nbp', 'rtmp']);
    expect(b.model.domain).toBe(b.plan.colors);
    expect(a.model.domain.values.get('type')).toEqual(b.model.domain.values.get('type'));
    expect(a.model.domain.lanes).toEqual(b.model.domain.lanes);
  });
});

describe('timeline lanes: one hot lane', () => {
  it('draws a single lane of many exceptions as density, in a live window', async () => {
    // Program-check exceptions, all on one lane, every 13.6 µs (1.1 M in 15 s)
    const hex = (name: string): FieldInfo => ({
      name,
      type: FT_U32,
      flags: 1,
      width: 4,
      names: [],
    });
    const EXC: SiteInfo = {
      id: 1,
      level: 3,
      kind: KIND_INSTANT,
      line: 1,
      file: 'd.c',
      cls: 'cpu',
      event: 'exception',
      tmpl: 'vec={vector}',
      value: '',
      duration: '',
      from: '',
      to: '',
      fields: ['vector', 'dar', 'pc', 'srr0', 'msr'].map(hex),
    };
    const w = new WireWriter();
    const store = new LogStore();
    store.ingest(w.site(EXC));
    store.ingest(w.source({ id: 1, path: 'machine.cpu', cls: 'cpu' }));
    const n = 220000; // 3 s of them
    for (let i = 0; i < n; i++) {
      const time = 27e9 + i * 13636;
      store.ingest(
        w.record(
          {
            site: 1,
            source: 1,
            span: 0,
            parent: 0,
            level: 3,
            pc: 0,
            instr: i,
            time,
            values: [0x700, 0, 1, 1, 0x3000],
          },
          EXC.fields,
        ),
      );
    }
    const meta = store.meta();
    const plan = planLanes(meta, null);
    const t1 = meta.tmax;
    const t0 = t1 - 2e9;
    // As the view asks: rows up to a limit, the rollup past a total
    const input = await fetchTimeline(store, plan, t0, t1, meta.tmax, {
      limit: 4200,
      binWidth: ((t1 - t0) / 1400) * 2,
      spanLimit: 20000,
      total: 20000,
    });
    const model = buildTimeline(plan, input);
    expect(model.items.length).toBeGreaterThan(100);
    expect(model.items.every((i) => i.type === 'density')).toBe(true);
    expect(idleLanes(plan, model).size).toBe(0);
    const rows = laneRows(plan, {
      splitValues: model.splitValues,
      nest: model.nest,
      collapsed: new Set(),
      hidden: idleLanes(plan, model),
    });
    expect(rows.filter((r) => r.kind === 'lane').length).toBe(1);
  }, 60000);
});

describe('timeline lanes: filters, names and the state held until now', () => {
  const f = (name: string, names: string[] = []): FieldInfo => ({
    name,
    type: names.length ? FT_ENUM : FT_U32,
    flags: 0,
    width: 4,
    names,
  });
  const base = { file: 'x.c', line: 1, value: '', duration: '', from: '', to: '', tmpl: '' };
  const PHASE: SiteInfo = {
    ...base,
    id: 1,
    level: 4,
    kind: KIND_STATE,
    cls: 'bus',
    event: 'phase',
    value: 'phase',
    tmpl: '{phase}',
    fields: [f('phase', ['free', 'command', 'data'])],
  };
  const CMD: SiteInfo = {
    ...base,
    id: 2,
    level: 3,
    kind: KIND_BEGIN,
    cls: 'bus',
    event: 'cmd',
    tmpl: '{op} lba={lba}',
    fields: [f('op', ['READ', 'WRITE']), f('lba')],
  };
  const DONE: SiteInfo = {
    ...base,
    id: 3,
    level: 3,
    kind: KIND_END,
    cls: 'bus',
    event: 'done',
    fields: [],
  };
  const DATA: SiteInfo = {
    ...base,
    id: 4,
    level: 4,
    kind: KIND_INSTANT,
    cls: 'bus',
    event: 'data',
    tmpl: 'data {bytes}',
    fields: [f('bytes')],
  };

  // A bus with a phase state and, on device[0], commands and data
  function bus(): LogStore {
    const w = new WireWriter();
    const store = new LogStore();
    for (const s of [PHASE, CMD, DONE, DATA]) store.ingest(w.site(s));
    store.ingest(w.source({ id: 1, path: 'machine.scsi.bus', cls: 'bus' }));
    store.ingest(w.source({ id: 2, path: 'machine.scsi.bus.device[0]', cls: 'bus' }));
    const rec = (
      site: SiteInfo,
      source: number,
      span: number,
      parent: number,
      time: number,
      values: number[],
    ) =>
      store.ingest(
        w.record(
          {
            site: site.id,
            source,
            span,
            parent,
            level: site.level,
            pc: 0,
            instr: time,
            time,
            values,
          },
          site.fields,
        ),
      );
    // Phases every 10 ns up to 500, then free until the newest record (1000)
    for (let t = 0; t < 500; t += 10) rec(PHASE, 1, 0, 0, t, [(t / 10) % 3]);
    rec(PHASE, 1, 0, 0, 500, [0]);
    rec(CMD, 2, 1, 0, 600, [0, 2869]);
    rec(DATA, 2, 0, 1, 650, [512]);
    rec(DONE, 2, 1, 0, 700, []);
    rec(CMD, 2, 2, 0, 800, [1, 17]);
    rec(DATA, 2, 0, 2, 850, [1024]);
    rec(DONE, 2, 2, 0, 1000, []);
    return store;
  }

  it("names a source's lanes by their events, its instants beside its spans", () => {
    const plan = planLanes(bus().meta(), null);
    const labels = [...plan.lanes.values()].map((l) => l.label).sort();
    expect(labels).toEqual(['bus · phase', 'device[0] · cmd', 'device[0] · data']);
  });

  it('nests the instants lane under the spans they ran inside', async () => {
    const { plan, model } = await timeline(bus(), null, 0, 1000);
    const cmd = plan.streams.get(1)!.lane;
    const data = plan.streams.get(2)!.lane;
    expect(model.nest.get(data)).toBe(cmd);
  });

  it('labels a bar with its event and main field without a template', async () => {
    const { model } = await timeline(bus(), null, 0, 1000);
    const cmds = model.items.filter((i) => i.stream === 1);
    expect(cmds.map((i) => i.label)).toEqual(['cmd READ', 'cmd WRITE']);
    const p: Profile = {
      v: 1,
      name: 't',
      timeline: { lanes: [{ match: { cls: 'bus', event: 'cmd' }, label: '{op} {lba}' }] },
    };
    const named = await timeline(bus(), p, 0, 1000);
    expect(named.model.items.filter((i) => i.stream === 1).map((i) => i.label)).toEqual([
      'READ 2869',
      'WRITE 17',
    ]);
  });

  it('gives lanes only to the streams the filters let through', () => {
    const meta = bus().meta();
    const plan = planLanes(meta, null, [0]); // the phase stream alone
    expect([...plan.lanes.values()].map((l) => l.label)).toEqual(['bus · phase']);
    expect([...plan.streams.keys()]).toEqual([0]);
  });

  it('draws only the raw records the level and text filters match', async () => {
    const store = bus();
    const meta = store.meta();
    const plan = planLanes(meta, null);
    const opts = { limit: 1e5, binWidth: 1, spanLimit: 1e5 };
    const text = buildTimeline(
      plan,
      await fetchTimeline(store, plan, 0, 1000, meta.tmax, { ...opts, match: { text: 'read' } }),
    );
    // The READ command alone (by its text); no phase run or data says "read"
    expect(text.items.map((i) => i.label)).toEqual(['cmd READ']);
    const level = buildTimeline(
      plan,
      await fetchTimeline(store, plan, 0, 1000, meta.tmax, { ...opts, match: { maxLevel: 3 } }),
    );
    expect(level.items.every((i) => i.stream === 1)).toBe(true);
    expect(level.items.length).toBe(2);
    expect(drawnRecords(level, 0, 1000)).toBe(2);
  });

  it('ends a filtered state run at the next change, not at the next match', async () => {
    const store = bus();
    const meta = store.meta();
    const plan = planLanes(meta, null, [0]);
    const input = await fetchTimeline(store, plan, 0, 1000, meta.tmax, {
      limit: 1e5,
      binWidth: 1,
      spanLimit: 1e5,
      match: { text: 'command' },
    });
    const runs = buildTimeline(plan, input).items;
    expect(runs.length).toBeGreaterThan(0);
    for (const r of runs) {
      expect(r.value).toBe('command');
      expect(r.t1 - r.t0).toBe(10);
    }
  });

  it('draws no density under a level or text filter, only the matching records, capped', async () => {
    const store = bus();
    const meta = store.meta();
    const plan = planLanes(meta, null);
    // A limit of 10 rows: unfiltered, the phase answers from its rollup
    const opts = { limit: 10, binWidth: 1e6, spanLimit: 1e5, total: 10 };
    const plain = buildTimeline(plan, await fetchTimeline(store, plan, 0, 1000, meta.tmax, opts));
    expect(plain.items.some((i) => i.type === 'density')).toBe(true);
    // At level 3 or below (the phase is level 4): the commands alone, no density
    const level = buildTimeline(
      plan,
      await fetchTimeline(store, plan, 0, 1000, meta.tmax, { ...opts, match: { maxLevel: 3 } }),
    );
    expect(level.items.some((i) => i.type === 'density')).toBe(false);
    expect(level.items.every((i) => i.stream === 1)).toBe(true);
    expect(drawnRecords(level, 0, 1000)).toBe(2);
    expect(level.capped).toBeFalsy();
    // A text filter matching more than the rows asked for: the earliest, capped
    const many = buildTimeline(
      plan,
      await fetchTimeline(store, plan, 0, 1000, meta.tmax, {
        ...opts,
        limit: 3,
        total: 3,
        match: { text: 'command' },
      }),
    );
    expect(many.items.some((i) => i.type === 'density')).toBe(false);
    expect(many.capped).toBe(true);
  });

  it("matches the text as shown with the profile's names, or as the core wrote it", async () => {
    const store = bus();
    const meta = store.meta();
    const plan = planLanes(meta, null);
    const opts = { limit: 1e5, binWidth: 1, spanLimit: 1e5 };
    const names = { lba: { '2869': 'Boot blocks' } };
    const shown = buildTimeline(
      plan,
      await fetchTimeline(store, plan, 0, 1000, meta.tmax, {
        ...opts,
        match: { text: 'boot blocks', names },
      }),
    );
    expect(shown.items.map((i) => i.label)).toEqual(['cmd READ']);
    const raw = buildTimeline(
      plan,
      await fetchTimeline(store, plan, 0, 1000, meta.tmax, {
        ...opts,
        match: { text: '2869', names },
      }),
    );
    expect(raw.items.map((i) => i.label)).toEqual(['cmd READ']);
  });

  it('holds the newest state until now when the state answers from its rollup', async () => {
    const store = bus();
    const meta = store.meta();
    const plan = planLanes(meta, null, [0]);
    // A limit of 10 rows: the phase answers from its rollup
    const input = await fetchTimeline(store, plan, 0, 1000, meta.tmax, {
      limit: 10,
      binWidth: 1e6,
      spanLimit: 1e5,
    });
    expect(input.windows[0].rows).toBeNull();
    const runs = buildTimeline(plan, input).items.filter((i) => i.type === 'bar');
    expect(runs).toHaveLength(1);
    expect(runs[0].t0).toBe(500);
    expect(runs[0].t1).toBe(1000);
    expect(runs[0].value).toBe('free');
  });
});

describe('timeline lanes: colorBy at every zoom', () => {
  const f = (name: string, names: string[]): FieldInfo => ({
    name,
    type: FT_ENUM,
    flags: 0,
    width: 4,
    names,
  });
  const base = { file: 'x.c', line: 1, value: '', duration: '', from: '', to: '', tmpl: '' };
  const TK: SiteInfo = {
    ...base,
    id: 1,
    level: 3,
    kind: KIND_STATE,
    cls: 'logpoint',
    event: 'tk',
    value: 'phase',
    fields: [f('phase', ['p0', 'p1', 'p2', 'p3']), f('parity', ['even', 'odd'])],
  };
  const TICK: SiteInfo = {
    ...base,
    id: 2,
    level: 3,
    kind: KIND_INSTANT,
    cls: 'logpoint',
    event: 'tick',
    fields: [f('parity', ['even', 'odd'])],
  };
  const tk = { cls: 'logpoint', event: 'tk' };
  const tick = { cls: 'logpoint', event: 'tick' };
  const profile: Profile = {
    v: 1,
    name: 'colorby',
    timeline: {
      lanes: [
        { match: tk, kind: 'state', field: 'phase', colorBy: 'parity' },
        { match: tick, colorBy: 'parity' },
      ],
    },
  };

  // A state and an instant every ms for 0.2 s, by a counter's phase and parity
  function ticks(): LogStore {
    const w = new WireWriter();
    const store = new LogStore();
    for (const s of [TK, TICK]) store.ingest(w.site(s));
    store.ingest(w.source({ id: 1, path: 'machine.tk', cls: 'logpoint' }));
    const rec = (s: SiteInfo, time: number, values: number[]) =>
      store.ingest(
        w.record(
          { site: s.id, source: 1, span: 0, parent: 0, level: 3, pc: 0, instr: time, time, values },
          s.fields,
        ),
      );
    for (let i = 0; i < 200; i++) {
      rec(TK, i * 1e6, [i % 4, i % 2]);
      rec(TICK, i * 1e6, [i % 2]);
    }
    return store;
  }

  // The marks of the run, drawn as rows or (under a small limit) as density
  async function marks(limit: number): Promise<{ meta: StoreMeta; model: TimelineModel }> {
    const store = ticks();
    const meta = store.meta();
    const plan = planLanes(meta, profile);
    const input = await fetchTimeline(store, plan, 0, 2e8, meta.tmax, {
      limit,
      binWidth: 1e7,
      spanLimit: 1e5,
    });
    return { meta, model: buildTimeline(plan, input) };
  }

  it('colours density bins by the colorBy field, as the rows, not by the value', async () => {
    const parity = [colorKey('parity', 'even'), colorKey('parity', 'odd')];
    const rows = await marks(100000);
    expect(rows.model.items.some((i) => i.type === 'density')).toBe(false);
    expect([...rows.model.legend.keys()].sort()).toEqual(parity);
    const dens = await marks(10);
    const bins = dens.model.items.filter((i) => i.type === 'density');
    expect(bins.length).toBeGreaterThan(0);
    // Every mark of both lanes (the newest run's included) a parity colour,
    // and the legend the same as zoomed in: no phase entries
    expect(dens.model.items.every((i) => parity.includes(i.color))).toBe(true);
    expect([...dens.model.legend.keys()].sort()).toEqual(parity);
    // The state's bin of [50, 60) ms: half of it even, half odd, one stack;
    // the parts keep the state's value for the range totals
    const tkBin = bins.filter(
      (i) => i.stream === streamOf(dens.meta, 'logpoint', 'tk') && i.t0 === 5e7,
    );
    const share = (c: string) =>
      tkBin.filter((i) => i.color === c).reduce((a, i) => a + i.frac!, 0);
    expect(share(parity[0])).toBeCloseTo(0.5);
    expect(share(parity[1])).toBeCloseTo(0.5);
    expect(new Set(tkBin.map((i) => i.value))).toEqual(new Set(['p0', 'p1', 'p2', 'p3']));
    // The instant's bin: split by the count of each parity, 5 and 5
    const tickBin = bins.filter(
      (i) => i.stream === streamOf(dens.meta, 'logpoint', 'tick') && i.t0 === 5e7,
    );
    expect(tickBin.map((i) => [i.color, i.count])).toEqual([
      [parity[0], 5],
      [parity[1], 5],
    ]);
    expect(tickBin[1].base).toBeCloseTo(tickBin[0].frac!);
  });
});
