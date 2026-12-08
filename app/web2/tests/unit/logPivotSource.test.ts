// The Pivot view's column source: a real LogStore's columns through the
// adapter into the pivot engine -- counts by time bin, by the task running
// (the as-of join), display names, and the rollups answering time bins over
// records the raw store dropped.

import { describe, expect, it } from 'vitest';
import { cellValue, computePivot, defaultConfig, type PivotConfig } from '@granny-smith/pivot';
import { LogStore, type Columns } from '@/logstore/store';
import { WireWriter } from '@/logstore/wire';
import { demoMessages } from '@/logstore/demo';
import type { Profile } from '@/logstore/profile';
import {
  asOfJoin,
  asOfSpecs,
  initialConfig,
  logPivotSource,
  matchingStreams,
  pivotStreams,
  TIME_BIN_ATTR,
  timeBinPlaced,
  timeBinWidth,
  withTimeBin,
  type AsOfInput,
  type StreamBins,
} from '@/logstore/pivotSource';
import {
  FT_BYTES,
  FT_ENUM,
  FT_STR,
  FT_U32,
  KIND_INSTANT,
  KIND_STATE,
  type FieldInfo,
  type SiteInfo,
} from '@/logstore/types';

const w = new WireWriter();

const f = (name: string, type: number): FieldInfo => ({
  name,
  type,
  flags: 0,
  width: 4,
  names: [],
});

const base = { file: 'x.c', line: 1, value: '', duration: '', from: '', to: '' };

const TASK: SiteInfo = {
  ...base,
  id: 1,
  level: 2,
  kind: KIND_STATE,
  cls: 'logpoint',
  event: 'task',
  tmpl: '{task}',
  value: 'task',
  fields: [f('task', FT_STR)],
};
const FAULT: SiteInfo = {
  ...base,
  id: 2,
  level: 3,
  kind: KIND_INSTANT,
  cls: 'mmu',
  event: 'page_fault',
  tmpl: '{addr}',
  fields: [f('addr', FT_U32), f('kind', FT_STR)],
};

const MS = 1e6;

// A store with the task state and page-fault sites
function freshStore(settings = {}): LogStore {
  const s = new LogStore(settings);
  for (const site of [TASK, FAULT]) s.ingest(w.site(site));
  s.ingest(w.source({ id: 1, path: 'machine.debug.logpoints[0]', cls: 'logpoint' }));
  s.ingest(w.source({ id: 2, path: 'machine.mmu', cls: 'mmu' }));
  return s;
}

const rec = (site: SiteInfo, source: number, time: number, values: (number | string)[]) =>
  w.record(
    {
      site: site.id,
      source,
      span: 0,
      parent: 0,
      level: site.level,
      pc: 0,
      instr: time,
      time,
      values,
    },
    site.fields,
  );

const PROFILE: Profile = {
  v: 1,
  name: 'faults',
  names: { task: { A: 'Alpha' } },
  pivot: {
    streams: [{ event: 'page_fault' }],
    asOf: [{ name: 'task', match: { cls: 'logpoint', event: 'task' }, field: 'task' }],
  },
};

// Everything the view fetches, fetched from a store directly
async function sourceOf(s: LogStore, profile: Profile | null, binWidthMs?: number) {
  const meta = s.meta();
  const streams = pivotStreams(meta, profile);
  const columns = await s.columns({ streams });
  const asOf: AsOfInput[] = [];
  for (const spec of asOfSpecs(meta, profile)) {
    const states = await s.columns({ streams: matchingStreams(meta, [spec.match]) });
    asOf.push({ name: spec.name, field: spec.field, states });
  }
  let bins: StreamBins | null = null;
  if (binWidthMs) {
    const wns = binWidthMs * MS;
    bins = {
      width: wns,
      streams: streams.map((id) => s.binned([id], meta.tmin, meta.tmax + 1, wns)),
    };
  }
  return logPivotSource({ columns, meta, profile, asOf, bins });
}

// A config: rows by the time bin, columns by `cols`, count
function byBin(width: number, cols: string[]): PivotConfig {
  return {
    ...withTimeBin(defaultConfig(), width),
    rows: [TIME_BIN_ATTR],
    cols,
    renderer: 'bars-stacked',
  };
}

// The result as { rowLabel: { colLabel: value } }, empty cells left out
function table(r: ReturnType<typeof computePivot>): Record<string, Record<string, number>> {
  const out: Record<string, Record<string, number>> = {};
  r.rowKeys.forEach((rk, i) => {
    const row: Record<string, number> = {};
    r.colKeys.forEach((ck, j) => {
      const v = cellValue(r, i, j);
      if (!Number.isNaN(v)) row[ck.join('/')] = v;
    });
    out[rk.join('/')] = row;
  });
  return out;
}

describe('asOfJoin', () => {
  it('finds the state in effect, ties broken by arrival', () => {
    const st = Float64Array.from([30, 10, 20]);
    const sq = Float64Array.from([5, 1, 3]);
    const t = Float64Array.from([5, 10, 15, 20, 20, 40]);
    const s = Float64Array.from([0, 2, 2, 2, 4, 9]);
    // Indices into the (unsorted) states: before any, at 10, at 10, at 10
    // (the state at 20 arrived later), at 20, at 30
    expect([...asOfJoin(t, s, st, sq)]).toEqual([-1, 1, 1, 1, 2, 0]);
  });
});

describe('the pivot source over a store', () => {
  // Tasks: A from 5 ms, B from 150 ms, A again from 250 ms
  function faultStore(settings = {}): LogStore {
    const s = freshStore(settings);
    s.ingest(rec(FAULT, 2, 1 * MS, [0x1000, 'r']));
    s.ingest(rec(TASK, 1, 5 * MS, ['A']));
    for (const t of [10, 20]) s.ingest(rec(FAULT, 2, t * MS, [0x2000, 'r']));
    s.ingest(rec(TASK, 1, 150 * MS, ['B']));
    // Same time as the change, after it: B's
    s.ingest(rec(FAULT, 2, 150 * MS, [0x3000, 'w']));
    for (const t of [160, 170, 180]) s.ingest(rec(FAULT, 2, t * MS, [0x3000, 'w']));
    s.ingest(rec(TASK, 1, 250 * MS, ['A']));
    s.ingest(rec(FAULT, 2, 260 * MS, [0x4000, 'r']));
    return s;
  }

  it("reads the profile's streams that the filters let through", () => {
    const meta = faultStore().meta();
    const fault = meta.streams.find((st) => st.site === FAULT.id)!.id;
    const task = meta.streams.find((st) => st.site === TASK.id)!.id;
    expect(pivotStreams(meta, PROFILE)).toEqual([fault]);
    expect(pivotStreams(meta, PROFILE, [fault, task])).toEqual([fault]);
    // A class filter that leaves out the profile's streams leaves nothing
    expect(pivotStreams(meta, PROFILE, [task])).toEqual([]);
    expect(pivotStreams(meta, null, [task])).toEqual([task]);
    expect(pivotStreams(meta, null).sort()).toEqual([fault, task].sort());
  });

  it('reads only the records the level and text filters match', async () => {
    const s = faultStore();
    const meta = s.meta();
    const fault = meta.streams.find((st) => st.site === FAULT.id)!.id;
    const all = await s.columns({ streams: [fault] });
    expect(all.length).toBe(8);
    // The text is the address ({addr}): 0x3000 is 12288
    const text = await s.columns({ streams: [fault], text: '12288' });
    expect(text.length).toBe(4);
    expect([...text.time]).toEqual([150, 160, 170, 180].map((t) => t * MS));
    const level = await s.columns({ streams: meta.streams.map((x) => x.id), maxLevel: 2 });
    expect(level.length).toBe(3); // the task changes alone
    const src = logPivotSource({ columns: text, meta });
    expect(src.length).toBe(4);
  });

  it('counts page faults per 100 ms by the task running', async () => {
    const src = await sourceOf(faultStore(), PROFILE);
    expect(src.length).toBe(8);
    const r = computePivot(src, byBin(100, ['task']));
    expect(r.binned).toBe(false);
    expect(table(r)).toEqual({
      '0.0 s': { '(none)': 1, Alpha: 2 },
      '0.1 s': { B: 4 },
      '0.2 s': { Alpha: 1 },
    });
    expect(r.grandTotal).toBe(8);
  });

  it('bins at other widths and groups by fields, class and event', async () => {
    const src = await sourceOf(faultStore(), PROFILE);
    const r10 = computePivot(src, byBin(10, []));
    expect(r10.rowKeys.map((k) => k[0])).toEqual([
      '0.00 s',
      '0.01 s',
      '0.02 s',
      '0.15 s',
      '0.16 s',
      '0.17 s',
      '0.18 s',
      '0.26 s',
    ]);
    const byKind = computePivot(src, { ...defaultConfig(), rows: ['kind'], cols: ['event'] });
    expect(table(byKind)).toEqual({ r: { page_fault: 4 }, w: { page_fault: 4 } });
    const names = src.attributes.map((a) => a.name);
    expect(names).toEqual(['time', 'class', 'source', 'event', 'level', 'addr', 'kind', 'task']);
    expect(src.dictionary('class')).toEqual(['mmu']);
  });

  it('answers a time-binned count from the rollups, past dropped raw records', async () => {
    const s = freshStore({ chunkRows: 16, rawBudget: 4000 });
    for (let i = 0; i < 400; i++) s.ingest(rec(FAULT, 2, i * MS, [i, i % 4 === 0 ? 'w' : 'r']));
    const src = await sourceOf(s, PROFILE, 100);
    expect(src.length).toBeLessThan(400);
    const r = computePivot(src, byBin(100, ['kind']));
    expect(r.binned).toBe(true);
    expect(r.grandTotal).toBe(400);
    expect(table(r)).toEqual({
      '0.0 s': { r: 75, w: 25 },
      '0.1 s': { r: 75, w: 25 },
      '0.2 s': { r: 75, w: 25 },
      '0.3 s': { r: 75, w: 25 },
    });
    // A width the bins were not fetched for reads the raw records
    const raw = computePivot(src, byBin(10, []));
    expect(raw.binned).toBe(false);
    expect(raw.grandTotal).toBe(src.length);
    // So does an attribute the rollups cannot break down (the as-of join)
    expect(computePivot(src, byBin(100, ['task'])).binned).toBe(false);
  });

  it('a sum over the rollups matches the raw sum', async () => {
    const s = freshStore();
    for (let i = 0; i < 50; i++) s.ingest(rec(FAULT, 2, i * 4 * MS, [i, 'r']));
    const src = await sourceOf(s, PROFILE, 100);
    const cfg = { ...byBin(100, []), aggregator: { name: 'sum', attr: 'addr' } };
    const viaBins = computePivot(src, cfg);
    expect(viaBins.binned).toBe(true);
    const raw = await sourceOf(s, PROFILE);
    const viaRows = computePivot(raw, cfg);
    expect(viaRows.binned).toBe(false);
    expect([...viaBins.rowTotals]).toEqual([...viaRows.rowTotals]);
  });

  it('without a profile, reads every stream and joins each state as of', async () => {
    const s = new LogStore();
    for (const m of demoMessages(1)) s.ingest(m);
    const meta = s.meta();
    const specs = asOfSpecs(meta, null);
    expect(specs.map((x) => x.name)).toEqual(['task (as of)']);
    const src = await sourceOf(s, null);
    expect(src.length).toBe(meta.streams.reduce((n, st) => n + st.stored, 0));
    const r = computePivot(src, byBin(100, ['task (as of)']));
    expect(r.grandTotal).toBe(src.length);
    expect(r.colKeys.map((k) => k[0])).toEqual(
      expect.arrayContaining(['Finder', 'FileMgr', 'Idle']),
    );
    // A task record's own value and its as-of value agree
    const both = computePivot(src, {
      ...defaultConfig(),
      rows: ['task'],
      cols: ['task (as of)'],
      filters: { event: { include: ['task'] } },
    });
    both.rowKeys.forEach((rk, i) =>
      both.colKeys.forEach((ck, j) => {
        if (!Number.isNaN(cellValue(both, i, j))) expect(ck[0]).toBe(rk[0]);
      }),
    );
  });
});

describe('time-binned counts by category', () => {
  // A SCSI-like command: an enum op, a target and a CDB of bytes
  const CMD: SiteInfo = {
    ...base,
    id: 3,
    level: 3,
    kind: KIND_INSTANT,
    cls: 'scsi_bus',
    event: 'cmd',
    tmpl: '{op}',
    fields: [
      { ...f('op', FT_ENUM), names: ['READ(6)', 'WRITE(6)', 'REQUEST_SENSE'] },
      f('target', FT_U32),
      f('cdb', FT_BYTES),
    ],
  };
  const CMD_PROFILE: Profile = { v: 1, name: 'cmd', pivot: { streams: [{ event: 'cmd' }] } };

  // Per 1 s bin: READ(6) / WRITE(6) / REQUEST_SENSE counts that differ per bin
  const PLAN = [
    [300, 0, 10],
    [200, 2, 0],
    [149, 1, 20],
  ];

  // A store with the plan's commands, every CDB distinct (past the tuple cap)
  function cmdStore(settings = {}): LogStore {
    const s = new LogStore(settings);
    s.ingest(w.site(CMD));
    s.ingest(w.source({ id: 3, path: 'machine.scsi.bus', cls: 'scsi_bus' }));
    let n = 0;
    PLAN.forEach((counts, bin) => {
      const ops = counts.flatMap((c, op) => Array<number>(c).fill(op));
      ops.forEach((op, k) => {
        const t = bin * 1000 * MS + k * MS;
        s.ingest(rec(CMD, 3, t, [op, 0, `08 00 ${(n++).toString(16)} 00 01 00`]));
      });
    });
    return s;
  }

  // The plan as the pivot's table
  function expected(): Record<string, Record<string, number>> {
    const names = ['READ(6)', 'WRITE(6)', 'REQUEST_SENSE'];
    const out: Record<string, Record<string, number>> = {};
    PLAN.forEach((counts, bin) => {
      const row: Record<string, number> = {};
      counts.forEach((c, op) => {
        if (c) row[names[op]] = c;
      });
      out[`${bin}.0 s`] = row;
    });
    return out;
  }

  it('attributes each op to its own bin from the rollups', async () => {
    const src = await sourceOf(cmdStore(), CMD_PROFILE, 1000);
    const r = computePivot(src, byBin(1000, ['op']));
    expect(r.binned).toBe(true);
    expect(table(r)).toEqual(expected());
    expect(src.dictionary('op')).not.toContain('other');
  });

  it('agrees with the raw records, and past dropped raw records', async () => {
    const raw = computePivot(await sourceOf(cmdStore(), CMD_PROFILE), byBin(1000, ['op']));
    expect(raw.binned).toBe(false);
    expect(table(raw)).toEqual(expected());
    const s = cmdStore({ chunkRows: 16, rawBudget: 8000 });
    const src = await sourceOf(s, CMD_PROFILE, 1000);
    expect(src.length).toBeLessThan(682);
    const r = computePivot(src, byBin(1000, ['op']));
    expect(r.binned).toBe(true);
    expect(table(r)).toEqual(expected());
  });

  it('reads the raw records for a breakdown the tuples cannot answer', async () => {
    // Bytes are no tuple field; past the tuple cap the values are unknown
    const src = await sourceOf(cmdStore(), CMD_PROFILE, 1000);
    expect(computePivot(src, byBin(1000, ['cdb'])).binned).toBe(false);
    const s = freshStore();
    for (let i = 0; i < 600; i++) s.ingest(rec(FAULT, 2, i * MS, [i, `k${i % 300}`]));
    const many = await sourceOf(s, PROFILE, 100);
    const r = computePivot(many, byBin(100, ['kind']));
    expect(r.binned).toBe(false);
    expect(r.grandTotal).toBe(600);
    expect(many.dictionary('kind')).not.toContain('other');
  });
});

describe('configuration helpers', () => {
  it('adds or changes the time bin', () => {
    const c = initialConfig(null);
    expect(timeBinWidth(c)).toBe(100);
    expect(timeBinWidth(withTimeBin(c, 10))).toBe(10);
    expect(withTimeBin(c, 10).derived).toHaveLength(1);
    const p = initialConfig({
      v: 1,
      name: 'x',
      pivot: { config: { ...defaultConfig(), rows: ['op'] } },
    });
    expect(p.rows).toEqual(['op']);
    expect(timeBinWidth(p)).toBe(100);
  });

  it('knows when the time bin is on the rows or columns', () => {
    const c = initialConfig(null);
    expect(timeBinPlaced(c)).toBe(false);
    expect(timeBinPlaced({ ...c, rows: [TIME_BIN_ATTR] })).toBe(true);
    expect(timeBinPlaced({ ...c, cols: ['event', TIME_BIN_ATTR] })).toBe(true);
  });
});

describe('the default layout', () => {
  it('counts each event per class when no profile gives a layout', async () => {
    const c = initialConfig(null);
    expect(c.rows).toEqual(['event']);
    expect(c.cols).toEqual(['class']);
    expect(c.aggregator).toEqual({ name: 'count' });
    // A profile's own layout wins
    const p = initialConfig({ v: 1, name: 'x', pivot: { config: defaultConfig() } });
    expect(p.rows).toEqual([]);
    expect(p.cols).toEqual([]);

    // scsi_bus-like records: one source, five events
    const s = new LogStore({});
    const events = ['select', 'cmd', 'phase', 'data', 'done'];
    const sites: SiteInfo[] = events.map((event, i) => ({
      ...base,
      id: 10 + i,
      level: 3,
      kind: KIND_INSTANT,
      cls: 'scsi_bus',
      event,
      tmpl: '',
      fields: [],
    }));
    for (const site of sites) s.ingest(w.site(site));
    s.ingest(w.source({ id: 7, path: 'machine.scsi.bus', cls: 'scsi_bus' }));
    const counts = [1, 1, 4, 2, 1];
    let t = 0;
    sites.forEach((site, i) => {
      for (let k = 0; k < counts[i]; k++) s.ingest(rec(site, 7, ++t * MS, []));
    });
    const r = computePivot(await sourceOf(s, null), c);
    expect(r.colKeys).toHaveLength(1);
    const got = table(r);
    expect(Object.keys(got).sort()).toEqual([...events].sort());
    const col = r.colKeys[0].join('/');
    events.forEach((e, i) => expect(got[e][col]).toBe(counts[i]));
    expect(r.grandTotal).toBe(9);
  });
});

describe('performance', () => {
  it('builds and pivots a million records by time bin and as-of task', () => {
    const n = 1_000_000;
    const m = 20_000;
    const columns: Columns = {
      length: n,
      time: new Float64Array(n),
      seq: new Float64Array(n),
      level: new Float64Array(n).fill(3),
      span: new Float64Array(n),
      parent: new Float64Array(n),
      stream: new Uint32Array(n),
      streams: [1],
      fields: {
        kind: {
          type: 'category',
          codes: new Uint32Array(n).map((_, i) => 1 + (i % 2)),
          dictionary: ['', 'r', 'w'],
        },
        addr: { type: 'number', values: new Float64Array(n).map((_, i) => i) },
      },
    };
    for (let i = 0; i < n; i++) {
      columns.time[i] = i * 10_000; // 10 s of guest time
      columns.seq[i] = 2 * i + 1;
    }
    const states: Columns = {
      length: m,
      time: new Float64Array(m).map((_, k) => k * 500_000),
      seq: new Float64Array(m).map((_, k) => k * 50),
      level: new Float64Array(m),
      span: new Float64Array(m),
      parent: new Float64Array(m),
      stream: new Uint32Array(m),
      streams: [0],
      fields: {
        task: {
          type: 'category',
          codes: new Uint32Array(m).map((_, k) => 1 + (k % 5)),
          dictionary: ['', 'a', 'b', 'c', 'd', 'e'],
        },
      },
    };
    const meta = {
      sites: [TASK, FAULT],
      sources: [
        { id: 1, path: 'machine.debug.logpoints[0]', cls: 'logpoint' },
        { id: 2, path: 'machine.mmu', cls: 'mmu' },
      ],
      streams: [
        { id: 0, source: 1, site: 1 },
        { id: 1, source: 2, site: 2 },
      ] as never,
    };
    const t0 = performance.now();
    const src = logPivotSource({
      columns,
      meta,
      asOf: [{ name: 'task', field: 'task', states }],
    });
    const r = computePivot(src, byBin(100, ['task']));
    const ms = performance.now() - t0;
    expect(r.grandTotal).toBe(n);
    expect(r.rowKeys).toHaveLength(100);
    expect(r.colKeys).toHaveLength(5);
    expect(ms).toBeLessThan(3000);
  });
});
