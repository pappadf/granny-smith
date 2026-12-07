// The Sequence view's model: participants from the declared message ends
// with display names, arrows and notes, depth by parent span, expanding
// one span alone, activations, gaps and the arrow limit; driven by the
// real store fed with the demo run.

import { describe, expect, it } from 'vitest';
import { LogStore } from '@/logstore/store';
import { demoMessages } from '@/logstore/demo';
import { buildSequence, formatGap } from '@/logstore/sequence';
import type { Profile } from '@/logstore/profile';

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

  it('asks to narrow past the arrow limit', async () => {
    const { meta, rows } = await rowsOf(0, 1e9);
    const m = buildSequence(rows, meta, profile, { depth: 9, expanded: new Set(), limit: 10 });
    expect(m.arrows).toBeGreaterThan(10);
    expect(m.tooMany).toBe(true);
  });
});
