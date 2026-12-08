// The log store: the wire decoder, streams, chunks, rollups, spans, budgets
// and the queries, fed with messages built as the core builds them.

import { describe, expect, it } from 'vitest';
import { droppedIn, LogStore } from '@/logstore/store';
import { WireDecoder, WireWriter } from '@/logstore/wire';
import { renderText } from '@/logstore/render';
import {
  FF_HEX,
  FT_ENUM,
  FT_STR,
  FT_U32,
  KIND_BEGIN,
  KIND_END,
  KIND_INSTANT,
  KIND_STATE,
  KIND_TEXT,
  type FieldInfo,
  type SiteInfo,
  type StreamInfo,
} from '@/logstore/types';

const w = new WireWriter();

const f = (name: string, type: number, extra: Partial<FieldInfo> = {}): FieldInfo => ({
  name,
  type,
  flags: 0,
  width: 4,
  names: [],
  ...extra,
});

const base = { file: 'x.c', line: 1, value: '', duration: '', from: '', to: '' };

const CMD: SiteInfo = {
  ...base,
  id: 1,
  level: 3,
  kind: KIND_BEGIN,
  cls: 'scsi_bus',
  event: 'cmd',
  tmpl: '{op} lba={lba}',
  from: 'initiator',
  to: 'target',
  fields: [
    f('op', FT_ENUM, { names: ['read', 'write'] }),
    f('lba', FT_U32, { flags: FF_HEX }),
    f('initiator', FT_U32),
    f('target', FT_U32),
  ],
};
const DONE: SiteInfo = {
  ...base,
  id: 2,
  level: 3,
  kind: KIND_END,
  cls: 'scsi_bus',
  event: 'done',
  tmpl: 'status={status}',
  fields: [f('status', FT_U32)],
};
const TASK: SiteInfo = {
  ...base,
  id: 3,
  level: 2,
  kind: KIND_STATE,
  cls: 'logpoint',
  event: 'task',
  tmpl: '{task}',
  value: 'task',
  fields: [f('task', FT_STR)],
};
const TEXT: SiteInfo = {
  ...base,
  id: 4,
  level: 1,
  kind: KIND_TEXT,
  cls: 'via6522',
  event: '',
  tmpl: 'x %d',
  fields: [],
};
const MARK: SiteInfo = {
  ...base,
  id: 5,
  level: 3,
  kind: KIND_INSTANT,
  cls: 'scsi_bus',
  event: 'select',
  tmpl: '',
  fields: [f('target', FT_U32)],
};

// A store holding the sites and one source
function freshStore(settings = {}): LogStore {
  const s = new LogStore(settings);
  for (const site of [CMD, DONE, TASK, TEXT, MARK]) s.ingest(w.site(site));
  s.ingest(w.source({ id: 1, path: 'machine.scsi.bus', cls: 'scsi_bus' }));
  s.ingest(w.source({ id: 2, path: 'machine.debug.logpoints[0]', cls: 'logpoint' }));
  return s;
}

const rec = (
  site: SiteInfo,
  source: number,
  time: number,
  values: (number | string)[],
  span = 0,
  parent = 0,
) =>
  w.record(
    {
      site: site.id,
      source,
      span,
      parent,
      level: site.level,
      pc: 0x400,
      instr: time / 10,
      time,
      values,
    },
    site.fields,
  );

describe('wire decoder', () => {
  it('reads every message type back as written', () => {
    const d = new WireDecoder();
    expect(d.decode(w.epoch(3))).toEqual({ type: 'epoch', epoch: 3 });
    const site = d.decode(w.site(CMD));
    expect(site?.type === 'site' && site.site).toEqual({ ...CMD, classes: [CMD.cls] });
    const src = d.decode(w.source({ id: 7, path: 'machine.cpu', cls: 'm68030' }));
    expect(src).toEqual({ type: 'source', source: { id: 7, path: 'machine.cpu', cls: 'm68030' } });
    const r = d.decode(rec(CMD, 7, 5e9, [1, 0x1234, 7, 0], 9, 3));
    expect(r?.type === 'record' && r.record).toMatchObject({
      site: 1,
      source: 7,
      span: 9,
      parent: 3,
      time: 5e9,
    });
    expect(r?.type === 'record' && r.record.values).toEqual([1, 0x1234, 7, 0]);
  });

  it('gives a free-text site one text field and reads its text', () => {
    const d = new WireDecoder();
    d.decode(w.site(TEXT));
    expect(d.site(4)?.fields.map((x) => x.name)).toEqual(['text']);
    const r = d.decode(rec(TEXT, 1, 1, ['timer2 expired']));
    expect(r?.type === 'record' && r.record.values).toEqual(['timer2 expired']);
  });

  it('counts a message it cannot read and goes on', () => {
    const d = new WireDecoder();
    expect(d.decode(new Uint8Array([9, 0, 0, 0]))).toBeUndefined();
    expect(d.decode(rec(CMD, 1, 1, [0, 0, 0, 0]))).toBeUndefined(); // site not defined
    expect(d.lost).toBe(2);
  });
});

describe('render', () => {
  it('fills the template, hex and enum names included', () => {
    expect(renderText(CMD, [1, 0x20, 7, 0])).toBe('write lba=0x00000020');
    expect(renderText(MARK, [3])).toBe('select target=3');
    expect(renderText(TEXT, ['hello'])).toBe('hello');
  });
});

describe('log store', () => {
  it('keeps a stream per (source, site) and interleaves rows by time', async () => {
    const s = freshStore();
    s.ingest(rec(CMD, 1, 100, [0, 1, 7, 0], 11));
    s.ingest(rec(TASK, 2, 150, ['Finder']));
    s.ingest(rec(DONE, 1, 200, [0], 11));
    s.ingest(rec(TEXT, 1, 250, ['hello']));
    const m = s.meta();
    expect(m.streams).toHaveLength(4);
    expect(m.records).toBe(4);
    const rows = await s.rows({ limit: 10, anchor: 'end' });
    expect(rows.map((r) => r.time)).toEqual([100, 150, 200, 250]);
    const last2 = await s.rows({ limit: 2, anchor: 'end' });
    expect(last2.map((r) => r.time)).toEqual([200, 250]);
    const first1 = await s.rows({ limit: 1, anchor: 'start' });
    expect(first1.map((r) => r.time)).toEqual([100]);
    const text = await s.rows({ limit: 10, anchor: 'end', text: 'FINDER' });
    expect(text).toHaveLength(1);
  });

  it('pairs a begin and an end into a span with its parent and depth', async () => {
    const s = freshStore();
    s.ingest(rec(CMD, 1, 100, [0, 1, 7, 0], 11));
    s.ingest(rec(CMD, 1, 110, [0, 2, 7, 0], 12, 11));
    s.ingest(rec(DONE, 1, 120, [2], 12));
    s.ingest(rec(DONE, 1, 130, [0], 11));
    const spans = await s.spansIn({ t0: 0, t1: 1000, limit: 10, withValues: true });
    expect(spans.map((x) => [x.span, x.parent, x.depth, x.t0, x.t1])).toEqual([
      [11, 0, 0, 100, 130],
      [12, 11, 1, 110, 120],
    ]);
    expect(spans[1].end).toEqual([2]);
    expect(s.depthOf(0, 12)).toBe(2);
  });

  it('a retransmitted begin keeps its first start', async () => {
    const s = freshStore();
    s.ingest(rec(CMD, 1, 100, [0, 1, 7, 0], 11));
    s.ingest(rec(CMD, 1, 150, [0, 1, 7, 0], 11));
    s.ingest(rec(DONE, 1, 200, [0], 11));
    const spans = await s.spansIn({ t0: 0, t1: 1000, limit: 10 });
    expect(spans.map((x) => [x.t0, x.t1])).toEqual([[100, 200]]);
  });

  it('answers messages with their ends for the sequence view', async () => {
    const s = freshStore();
    s.ingest(rec(CMD, 1, 100, [0, 1, 7, 3], 11));
    const q = await s.sequence({ t0: 0, t1: 1000, limit: 10 });
    expect(q.rows.map((r) => [r.from, r.to])).toEqual([['7', '3']]);
  });

  it('seals full chunks and still answers from them', async () => {
    const s = freshStore({ chunkRows: 4 });
    for (let i = 0; i < 10; i++) s.ingest(rec(MARK, 1, i * 10, [i]));
    s.sealAll();
    const rows = await s.rows({ limit: 100, anchor: 'start' });
    expect(rows.map((r) => r.values[0])).toEqual([0, 1, 2, 3, 4, 5, 6, 7, 8, 9]);
    const mid = await s.rows({ t0: 25, t1: 65, limit: 100, anchor: 'start' });
    expect(mid.map((r) => r.values[0])).toEqual([3, 4, 5, 6]);
  });

  it('drops the oldest raw chunks over the budget and keeps the rollup exact', async () => {
    const s = freshStore({ chunkRows: 16, rawBudget: 4000 });
    for (let i = 0; i < 400; i++) s.ingest(rec(MARK, 1, i * 1e6, [i % 4]));
    const m = s.meta();
    const st = m.streams[0];
    expect(st.emitted).toBe(400);
    expect(st.dropped).toBeGreaterThan(0);
    expect(st.stored + st.dropped).toBe(400);
    expect(st.rawFrom).toBeGreaterThan(0);
    // The rollup still counts every record
    const b = s.binned([0], 0, 400e6, 100e6)!;
    expect([...b.counts]).toEqual([100, 100, 100, 100]);
    // A number field is summed: targets 0..3, 25 of each per 100 ms
    expect([...b.sums.get('target')!]).toEqual([150, 150, 150, 150]);
  });

  it('a count-only stream rolls up and keeps no raw records', async () => {
    const s = freshStore();
    s.setCountOnly([LogStore.siteKey(MARK)], true);
    for (let i = 0; i < 5; i++) s.ingest(rec(MARK, 1, i, [1]));
    const st = s.meta().streams[0];
    expect([st.stored, st.dropped, st.counted, st.countOnly]).toEqual([0, 0, 5, true]);
    expect(await s.rows({ limit: 10, anchor: 'end' })).toEqual([]);
    expect([...s.binned([0], 0, 1e6, 1e6)!.counts]).toEqual([5]);
  });

  it('a state stream rolls up the time each value held', () => {
    const s = freshStore();
    s.ingest(rec(TASK, 2, 0, ['A']));
    s.ingest(rec(TASK, 2, 30e6, ['B']));
    s.ingest(rec(TASK, 2, 100e6, ['A']));
    const b = s.binned([0], 0, 100e6, 100e6)!;
    expect(b.byTuple.get('A')!.held[0]).toBe(30e6);
    expect(b.byTuple.get('B')!.held[0]).toBe(70e6);
  });

  it('answers a window with its rows, or its rollup past the limit, and a state value at t0', async () => {
    const s = freshStore();
    s.ingest(rec(TASK, 2, 0, ['A']));
    for (let i = 0; i < 50; i++) s.ingest(rec(MARK, 1, 10e6 + i * 1e6, [i]));
    const [task, mark] = await s.window({
      t0: 5e6,
      t1: 100e6,
      streams: [0, 1],
      limit: 20,
      binWidth: 10e6,
    });
    expect(task.rows).toEqual([]);
    expect(task.prior?.values).toEqual(['A']);
    expect(mark.rows).toBeNull();
    expect(mark.bins?.counts.reduce((a, b) => a + b, 0)).toBe(50);
  });

  it("bounds a window's rows in all, the quietest streams first, and skips unwanted priors", async () => {
    const s = freshStore();
    s.ingest(rec(TASK, 2, 0, ['A']));
    for (let i = 0; i < 30; i++) s.ingest(rec(MARK, 1, 10e6 + i * 1e6, [i]));
    for (let i = 0; i < 5; i++) s.ingest(rec(TASK, 2, 12e6 + i * 1e6, [i % 2 ? 'A' : 'B']));
    const [task, mark] = await s.window({
      t0: 5e6,
      t1: 100e6,
      streams: [0, 1],
      limit: 100,
      binWidth: 10e6,
      total: 20,
      prior: [0],
    });
    expect(task.rows?.length).toBe(5);
    expect(task.prior?.values).toEqual(['A']);
    expect(mark.rows).toBeNull();
    expect(mark.prior).toBeNull();
    expect(mark.bins?.counts.reduce((a, b) => a + b, 0)).toBe(30);
  });

  it("pages rows after a given one, a record at the window's end included", async () => {
    const s = freshStore();
    const t = 500739855.6012101; // where t + 1e-9 === t
    for (let i = 0; i < 10; i++) s.ingest(rec(MARK, 1, t - 9 + i, [i]));
    s.ingest(rec(MARK, 1, t, [10]));
    const all = await s.rows({ t1: t, limit: 100, anchor: 'start' });
    expect(all.length).toBe(11);
    const first = await s.rows({ limit: 4, anchor: 'start' });
    const next = await s.rows({
      limit: 100,
      anchor: 'start',
      after: { time: first[3].time, seq: first[3].seq },
    });
    expect([...first, ...next].map((r) => r.seq)).toEqual(all.map((r) => r.seq));
  });

  it('gives the pivot columns, fields by name, categories coded', async () => {
    const s = freshStore();
    s.ingest(rec(CMD, 1, 100, [0, 1, 7, 0], 11));
    s.ingest(rec(CMD, 1, 200, [1, 2, 7, 0], 12));
    const c = await s.columns({ streams: [0] });
    expect(c.length).toBe(2);
    const op = c.fields.op;
    expect(op.type === 'category' && [...op.codes].map((k) => op.dictionary[k])).toEqual([
      'read',
      'write',
    ]);
    const lba = c.fields.lba;
    expect(lba.type === 'number' && [...lba.values]).toEqual([1, 2]);
  });

  it('clears everything at an epoch', async () => {
    const s = freshStore();
    s.ingest(rec(CMD, 1, 100, [0, 1, 7, 0], 11));
    s.ingest(w.epoch(2));
    const m = s.meta();
    expect([m.epoch, m.records, m.streams.length, m.sites.length]).toEqual([2, 0, 0, 0]);
  });

  it('Clear drops the records but keeps the sites and sources, so logging goes on', async () => {
    const s = freshStore();
    s.ingest(rec(CMD, 1, 100, [0, 1, 7, 0], 11));
    s.ingest(rec(MARK, 1, 200, [3]));
    s.clear();
    let m = s.meta();
    expect([m.records, m.streams.length, m.rawBytes]).toEqual([0, 0, 0]);
    expect(await s.spansIn({ t0: 0, t1: 1e9, limit: 10 })).toEqual([]);
    // The core does not define them again in this epoch: records still arrive
    s.ingest(rec(MARK, 1, 300, [4]));
    s.ingest(rec(TASK, 2, 400, ['A']));
    m = s.meta();
    expect([m.records, m.lost]).toEqual([2, 0]);
    const rows = await s.rows({ limit: 10, anchor: 'start' });
    expect(rows.map((r) => r.values[0])).toEqual([4, 'A']);
  });

  it('counts a record of an undefined site or source as unreadable', () => {
    const s = freshStore();
    s.ingest(
      w.record(
        { site: 99, source: 1, span: 0, parent: 0, level: 3, pc: 0, instr: 0, time: 1, values: [] },
        [],
      ),
    );
    s.ingest(rec(MARK, 42, 2, [1]));
    s.ingest(rec(MARK, 0, 3, [1])); // no source at all is fine
    const m = s.meta();
    expect([m.records, m.lost]).toEqual([1, 2]);
  });

  it('count-only per stream: one source’s stream, not the others of its event', () => {
    const s = freshStore();
    s.ingest(w.source({ id: 3, path: 'machine.scsi.bus.device[0]', cls: 'scsi_device' }));
    s.setCountOnly([LogStore.streamKey(MARK, 'machine.scsi.bus.device[0]')], true);
    for (let i = 0; i < 3; i++) {
      s.ingest(rec(MARK, 3, i, [1]));
      s.ingest(rec(MARK, 1, i, [1]));
    }
    const [dev, bus] = s.meta().streams;
    expect([dev.source, dev.countOnly, dev.stored, dev.counted, dev.dropped]).toEqual([
      3,
      true,
      0,
      3,
      0,
    ]);
    expect([bus.source, bus.countOnly, bus.stored, bus.counted]).toEqual([1, false, 3, 0]);
  });

  it('takes a batch of length-prefixed messages', () => {
    const s = new LogStore();
    const msgs = [w.site(MARK), w.source({ id: 1, path: 'p', cls: 'c' }), rec(MARK, 1, 1, [1])];
    let size = 0;
    for (const m of msgs) size += 4 + ((m.length + 3) & ~3);
    const buf = new Uint8Array(size);
    const view = new DataView(buf.buffer);
    let pos = 0;
    for (const m of msgs) {
      view.setUint32(pos, m.length, true);
      buf.set(m, pos + 4);
      pos += 4 + ((m.length + 3) & ~3);
    }
    s.ingestBatch(buf);
    expect(s.meta().records).toBe(1);
  });
});

describe('droppedIn', () => {
  // A stream's info, as the store keeps it
  const info = (o: Partial<StreamInfo>): StreamInfo => ({
    id: 0,
    source: 0,
    site: 0,
    emitted: 0,
    stored: 0,
    dropped: 0,
    counted: 0,
    tmin: NaN,
    tmax: NaN,
    rawFrom: NaN,
    bytes: 0,
    countOnly: false,
    ...o,
  });

  it('flags a window its records were dropped from', () => {
    expect(droppedIn(info({ dropped: 5, tmin: 0, rawFrom: 50 }), 10, 20)).toBe(true);
  });

  it('does not flag a window before the stream began, however much it dropped later', () => {
    expect(droppedIn(info({ dropped: 5, tmin: 100, rawFrom: 150 }), 10, 20)).toBe(false);
  });

  it('does not flag a window its held records reach back to, or a stream that dropped none', () => {
    expect(droppedIn(info({ dropped: 5, tmin: 0, rawFrom: 5 }), 10, 20)).toBe(false);
    expect(droppedIn(info({ tmin: 0, rawFrom: 50 }), 10, 20)).toBe(false);
  });
});
