// The Logs panel's exports: CSV (fields as columns), JSON lines and
// Perfetto trace-event JSON, from a store fed the synthetic run.
import { describe, it, expect } from 'vitest';
import { LogStore } from '@/logstore/store';
import { demoMessages } from '@/logstore/demo';
import {
  formatG17,
  lookupFromMeta,
  toCsv,
  toJsonLines,
  toPerfetto,
  type StreamLookup,
} from '@/logstore/export';
import { WireWriter } from '@/logstore/wire';
import {
  FF_HEX,
  FT_BOOL,
  FT_BYTES,
  FT_ENUM,
  FT_F64,
  FT_I32,
  FT_STR,
  FT_U32,
  KIND_BEGIN,
  KIND_INSTANT,
  KIND_TEXT,
  type FieldInfo,
  type Row,
  type SiteInfo,
  type SourceInfo,
} from '@/logstore/types';

// A store holding the demo run
function demoStore(): LogStore {
  const s = new LogStore();
  for (const m of demoMessages(0.5)) s.ingest(m);
  return s;
}

describe('log exports', () => {
  it('CSV has a header, one line per record and the event fields as columns', async () => {
    const s = demoStore();
    const meta = s.meta();
    const scsi = meta.streams
      .filter((st) => meta.sites.find((x) => x.id === st.site)?.cls === 'scsi_bus')
      .map((st) => st.id);
    const rows = await s.rows({ streams: scsi, limit: 1e6, anchor: 'start' });
    const csv = toCsv(rows, lookupFromMeta(meta));
    const lines = csv.trimEnd().split('\n');
    expect(lines.length).toBe(rows.length + 1);
    const head = lines[0].split(',');
    expect(head.slice(0, 11)).toEqual([
      'instr',
      'seconds',
      'class',
      'source',
      'event',
      'kind',
      'level',
      'pc',
      'span',
      'parent',
      'message',
    ]);
    for (const f of ['op', 'lba', 'target', 'status', 'ok']) expect(head).toContain(f);
    const cmd = lines.find((l) => l.includes(',cmd,begin,'))!;
    expect(cmd).toContain('machine.scsi.bus');
    expect(cmd).toMatch(/READ|WRITE/);
  });

  it('CSV quotes cells that hold commas or quotes', async () => {
    const s = demoStore();
    const meta = s.meta();
    const rows = await s.rows({ limit: 1e6, anchor: 'start' });
    const csv = toCsv(rows, lookupFromMeta(meta));
    // The mouse template "mouse {action} {x},{y}" has a comma
    expect(csv).toMatch(/"mouse down 200,120"/);
  });

  it('JSON lines carry the file sink’s keys: cls, src, ev, named fields, msg', async () => {
    const s = demoStore();
    const meta = s.meta();
    const rows = await s.rows({ limit: 1e6, anchor: 'start' });
    const out = toJsonLines(rows, lookupFromMeta(meta))
      .trimEnd()
      .split('\n')
      .map((l) => JSON.parse(l));
    expect(out.length).toBe(rows.length);
    const task = out.find((o) => o.ev === 'task');
    expect(task).toMatchObject({ cls: 'logpoint' });
    expect(['blocked', 'preempted']).toContain(task.f.reason);
    const text = out.find((o) => o.cls === 'via6522');
    expect(text.ev).toBeUndefined();
    expect(text.f).toBeUndefined();
    expect(text.msg).toMatch(/^IFR write/);
  });

  it('JSON lines match the core sink key for key, the class the event’s', () => {
    const fld = (name: string, type: number, extra: Partial<FieldInfo> = {}): FieldInfo => ({
      name,
      type,
      flags: 0,
      width: 4,
      names: [],
      ...extra,
    });
    const site: SiteInfo = {
      id: 1,
      level: 3,
      kind: KIND_BEGIN,
      line: 812,
      file: 'core/peripherals/scsi_bus.c',
      cls: 'scsi_bus',
      event: 'cmd',
      tmpl: '{op}',
      value: '',
      duration: '',
      from: '',
      to: '',
      fields: [
        fld('op', FT_ENUM, { names: ['READ', 'WRITE'] }),
        fld('lba', FT_U32, { flags: FF_HEX }),
        fld('len', FT_U32),
        fld('delta', FT_I32),
        fld('ratio', FT_F64, { width: 8 }),
        fld('ok', FT_BOOL, { width: 1 }),
        fld('name', FT_STR, { width: 0 }),
        fld('raw', FT_BYTES, { width: 0 }),
      ],
    };
    const text: SiteInfo = {
      ...site,
      id: 2,
      kind: KIND_TEXT,
      line: 90,
      event: '',
      tmpl: 'x %d',
      fields: [fld('text', FT_STR)],
    };
    // The source is a device of another class: the record's class is still the event's
    const src: SourceInfo = { id: 7, path: 'machine.scsi.bus.device[0]', cls: 'scsi_device' };
    const look: StreamLookup = {
      site: (st) => (st === 0 ? site : st === 1 ? text : undefined),
      source: (st) => (st === 2 ? undefined : src),
    };
    const row = (stream: number, values: Row['values'], extra: Partial<Row> = {}): Row => ({
      seq: 0,
      stream,
      time: 1234567,
      instr: 42,
      pc: 0x40a2c8,
      span: 0,
      parent: 0,
      level: 3,
      values,
      ...extra,
    });
    const out = toJsonLines(
      [
        row(0, [0, 0x1234, 8, -2, 0.1, 1, 'a"b\n', '0aff'], { span: 7, parent: 3 }),
        row(1, ['tab\there\u0001'], { pc: 0 }),
      ],
      look,
    ).split('\n');
    expect(out[0]).toBe(
      '{"t":1234567.0,"i":42,"pc":"0x0040a2c8","src":"machine.scsi.bus.device[0]",' +
        '"cls":"scsi_bus","site":"core/peripherals/scsi_bus.c:812","ev":"cmd","lv":3,' +
        '"span":7,"parent":3,"f":{"op":"READ","lba":"0x00001234","len":8,"delta":-2,' +
        '"ratio":0.10000000000000001,"ok":true,"name":"a\\"b\\n","raw":"0aff"}}',
    );
    expect(out[1]).toBe(
      '{"t":1234567.0,"i":42,"src":"machine.scsi.bus.device[0]","cls":"scsi_bus",' +
        '"site":"core/peripherals/scsi_bus.c:90","lv":3,"msg":"tab\\there\\u0001"}',
    );
    expect(out[2]).toBe('');
  });

  it('formats doubles as %.17g', () => {
    expect(formatG17(0.1)).toBe('0.10000000000000001');
    expect(formatG17(1)).toBe('1');
    expect(formatG17(-2.5)).toBe('-2.5');
    expect(formatG17(1e21)).toBe('1e+21');
    expect(formatG17(1.5e-7)).toBe('1.4999999999999999e-07');
    expect(formatG17(0.0001)).toBe('0.0001');
    expect(formatG17(2 ** 63 + 2 ** 61)).toBe('1.152921504606847e+19');
    expect(formatG17(123456)).toBe('123456');
  });

  it('CSV columns are unique: a field named like a record column is f.<name>', async () => {
    const s = new LogStore();
    const w = new WireWriter();
    const lp: SiteInfo = {
      id: 1,
      level: 3,
      kind: KIND_INSTANT,
      line: 1,
      file: 'core/debug/debug.c',
      cls: 'logpoint',
      event: 'hit',
      tmpl: '',
      value: '',
      duration: '',
      from: '',
      to: '',
      fields: [
        { name: 'pc', type: FT_U32, flags: FF_HEX, width: 4, names: [] },
        { name: 'message', type: FT_STR, flags: 0, width: 0, names: [] },
      ],
    };
    s.ingest(w.site(lp));
    s.ingest(w.source({ id: 1, path: 'machine.debug.logpoints[0]', cls: 'logpoint' }));
    s.ingest(
      w.record(
        {
          site: 1,
          source: 1,
          span: 0,
          parent: 0,
          level: 3,
          pc: 0x10,
          instr: 1,
          time: 5,
          values: [0x10, 'hi'],
        },
        lp.fields,
      ),
    );
    const rows = await s.rows({ limit: 10, anchor: 'start' });
    const [head, line] = toCsv(rows, lookupFromMeta(s.meta())).trimEnd().split('\n');
    const cols = head.split(',');
    expect(new Set(cols).size).toBe(cols.length);
    expect(cols.slice(-2)).toEqual(['f.pc', 'f.message']);
    expect(line.split(',').slice(-2)).toEqual(['0x00000010', 'hi']);
  });

  it('Perfetto: spans and state runs are X, instants i, counters C, sources threads', async () => {
    const s = demoStore();
    const meta = s.meta();
    const rows = await s.rows({ limit: 1e6, anchor: 'start' });
    const spans = await s.spansIn({ t0: meta.tmin, t1: meta.tmax, limit: 1e6, withValues: true });
    const trace = JSON.parse(toPerfetto(rows, spans, lookupFromMeta(meta), meta.tmax));
    const ev = trace.traceEvents as {
      ph: string;
      name: string;
      dur?: number;
      args?: Record<string, unknown>;
      tid: number;
    }[];
    const threads = ev.filter((e) => e.ph === 'M').map((e) => e.args!.name);
    expect(threads).toContain('machine.scsi.bus');
    expect(threads).toContain('machine.scc');
    const cmd = ev.filter((e) => e.ph === 'X' && e.name === 'cmd');
    expect(cmd.length).toBeGreaterThan(0);
    expect(cmd.every((e) => (e.dur ?? 0) > 0)).toBe(true);
    expect(cmd[0].args).toHaveProperty('end.status');
    const states = ev.filter(
      (e) => e.ph === 'X' && ['Finder', 'FileMgr', 'Idle', 'Server', 'SlideShow'].includes(e.name),
    );
    expect(states.length).toBeGreaterThan(0);
    expect(ev.some((e) => e.ph === 'C' && e.name === 'queued')).toBe(true);
    expect(ev.some((e) => e.ph === 'i' && e.name === 'select')).toBe(true);
    // begin and end records are not instants of their own
    expect(ev.some((e) => e.ph === 'i' && (e.name === 'cmd' || e.name === 'done'))).toBe(false);
    // Numbers stay numbers in the args
    const sel = ev.find((e) => e.ph === 'i' && e.name === 'select')!;
    expect(Object.values(sel.args!).some((v) => typeof v === 'number')).toBe(true);
    // Free text is an instant named by its class, its text in the args
    const txt = ev.find((e) => e.ph === 'i' && e.name === 'via6522')!;
    expect(String(txt.args!.message)).toMatch(/^IFR write/);
    expect(ev.some((e) => e.ph === 'i' && /^IFR write/.test(e.name))).toBe(false);
  });

  it('the store builds an export a page at a time, the same as all at once', async () => {
    const s = demoStore();
    s.sealAll();
    const meta = s.meta();
    const look = lookupFromMeta(meta);
    const streams = meta.streams.map((st) => st.id);
    const rows = await s.rows({ streams, limit: 1e6, anchor: 'start' });
    expect(rows.length).toBeGreaterThan(100);
    const pages: number[] = [];
    const jsonl = await s.exportBlob({ format: 'jsonl', streams, limit: 1e6, page: 37 }, (done) =>
      pages.push(done),
    );
    expect(jsonl.rows).toBe(rows.length);
    expect(jsonl.truncated).toBe(false);
    expect(await jsonl.blob.text()).toBe(toJsonLines(rows, look));
    expect(pages.length).toBeGreaterThan(2);
    const spans = await s.spansIn({ t0: meta.tmin, t1: meta.tmax, limit: 1e6, withValues: true });
    const trace = await s.exportBlob({ format: 'perfetto', streams, limit: 1e6, page: 50 });
    expect(await trace.blob.text()).toBe(toPerfetto(rows, spans, look, meta.tmax));
    const csv = await s.exportBlob({ format: 'csv', streams, limit: 1e6, page: 64 });
    const lines = (await csv.blob.text()).trimEnd().split('\n');
    expect(lines.length).toBe(rows.length + 1);
    expect(new Set(lines[0].split(','))).toEqual(
      new Set(toCsv(rows, look).split('\n')[0].split(',')),
    );
    // A limit cuts it short and says so
    const cut = await s.exportBlob({ format: 'jsonl', streams, limit: 100, page: 30 });
    expect(cut.rows).toBe(100);
    expect(cut.truncated).toBe(true);
    expect(await cut.blob.text()).toBe(toJsonLines(rows.slice(0, 100), look));
  });
});
