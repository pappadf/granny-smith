// The Logs panel's exports: CSV (fields as columns), JSON lines and
// Perfetto trace-event JSON, from a store fed the synthetic run.
import { describe, it, expect } from 'vitest';
import { LogStore } from '@/logstore/store';
import { demoMessages } from '@/logstore/demo';
import { lookupFromMeta, toCsv, toJsonLines, toPerfetto } from '@/logstore/export';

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

  it('JSON lines carry class, source, event, kind and named fields', async () => {
    const s = demoStore();
    const meta = s.meta();
    const rows = await s.rows({ limit: 1e6, anchor: 'start' });
    const out = toJsonLines(rows, lookupFromMeta(meta))
      .trimEnd()
      .split('\n')
      .map((l) => JSON.parse(l));
    expect(out.length).toBe(rows.length);
    const task = out.find((o) => o.event === 'task');
    expect(task).toMatchObject({ class: 'logpoint', kind: 'state' });
    expect(['blocked', 'preempted']).toContain(task.fields.reason);
    const text = out.find((o) => o.class === 'via6522');
    expect(text.event).toBeUndefined();
    expect(text.msg).toMatch(/^IFR write/);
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
  });
});
