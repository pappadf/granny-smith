// A synthetic run, as core log messages, for the gallery's stories and the
// views' tests: SCSI commands (begin/end spans with message ends, under
// a guest call), a task state, a counter, selections, AppleTalk frames
// nested under ATP transactions, key and mouse input, screen frames and
// free text.  Deterministic for a given seed.

import { WireWriter } from './wire';
import {
  FF_HEX,
  FT_BOOL,
  FT_ENUM,
  FT_STR,
  FT_U32,
  FT_U64,
  KIND_BEGIN,
  KIND_COUNTER,
  KIND_END,
  KIND_INSTANT,
  KIND_STATE,
  KIND_TEXT,
  type FieldInfo,
  type SiteInfo,
} from './types';

const f = (name: string, type: number, extra: Partial<FieldInfo> = {}): FieldInfo => ({
  name,
  type,
  flags: 0,
  width: 4,
  names: [],
  ...extra,
});

const base = { file: 'demo.c', line: 1, value: '', duration: '', from: '', to: '' };

export const DEMO_SITES: SiteInfo[] = [
  {
    ...base,
    id: 1,
    level: 3,
    kind: KIND_BEGIN,
    cls: 'scsi_bus',
    event: 'cmd',
    tmpl: '{op} lba={lba} len={len}',
    from: 'initiator',
    to: 'target',
    fields: [
      f('op', FT_ENUM, { names: ['READ', 'WRITE', 'INQUIRY', 'TEST UNIT READY'] }),
      f('lba', FT_U32, { flags: FF_HEX }),
      f('len', FT_U32),
      f('initiator', FT_U32),
      f('target', FT_U32),
    ],
  },
  {
    ...base,
    id: 2,
    level: 3,
    kind: KIND_END,
    cls: 'scsi_bus',
    event: 'done',
    tmpl: 'status={status}',
    from: 'target',
    to: 'initiator',
    fields: [f('status', FT_U32), f('target', FT_U32), f('initiator', FT_U32)],
  },
  {
    ...base,
    id: 3,
    level: 2,
    kind: KIND_STATE,
    cls: 'logpoint',
    event: 'task',
    tmpl: 'task={task}',
    value: 'task',
    fields: [f('task', FT_STR), f('reason', FT_ENUM, { names: ['blocked', 'preempted'] })],
  },
  {
    ...base,
    id: 4,
    level: 4,
    kind: KIND_TEXT,
    cls: 'via6522',
    event: '',
    tmpl: '%s',
    fields: [],
  },
  {
    ...base,
    id: 5,
    level: 3,
    kind: KIND_INSTANT,
    cls: 'scsi_bus',
    event: 'select',
    tmpl: 'select {target} {ok}',
    fields: [f('target', FT_U32), f('ok', FT_BOOL)],
  },
  {
    ...base,
    id: 6,
    level: 3,
    kind: KIND_COUNTER,
    cls: 'scc',
    event: 'queued',
    tmpl: 'queued {n}',
    value: 'n',
    fields: [f('n', FT_U32)],
  },
  {
    ...base,
    id: 7,
    level: 3,
    kind: KIND_BEGIN,
    cls: 'atalk_atp',
    event: 'treq',
    tmpl: 'TReq tid={tid}',
    from: 'src',
    to: 'dst',
    fields: [f('tid', FT_U32), f('src', FT_U32), f('dst', FT_U32)],
  },
  {
    ...base,
    id: 8,
    level: 3,
    kind: KIND_END,
    cls: 'atalk_atp',
    event: 'tresp',
    tmpl: 'TResp tid={tid}',
    from: 'dst',
    to: 'src',
    fields: [f('tid', FT_U32), f('src', FT_U32), f('dst', FT_U32)],
  },
  {
    ...base,
    id: 9,
    level: 4,
    kind: KIND_INSTANT,
    cls: 'atalk_llap',
    event: 'frame',
    tmpl: '{type} {src}->{dst} {len}',
    from: 'src',
    to: 'dst',
    duration: 'wire',
    fields: [
      f('type', FT_ENUM, { names: ['data', 'enq', 'ack', 'rts', 'cts'] }),
      f('src', FT_U32),
      f('dst', FT_U32),
      f('len', FT_U32),
      f('wire', FT_U64),
    ],
  },
  {
    ...base,
    id: 10,
    level: 2,
    kind: KIND_INSTANT,
    cls: 'host_mouse',
    event: 'mouse',
    tmpl: 'mouse {action} {x},{y}',
    fields: [
      f('action', FT_ENUM, { names: ['move', 'down', 'up'] }),
      f('x', FT_U32),
      f('y', FT_U32),
    ],
  },
  {
    ...base,
    id: 11,
    level: 3,
    kind: KIND_INSTANT,
    cls: 'screen',
    event: 'frame',
    tmpl: 'frame {n}',
    fields: [f('n', FT_U64)],
  },
  {
    ...base,
    id: 12,
    level: 2,
    kind: KIND_BEGIN,
    cls: 'logpoint',
    event: 'scsi_call',
    tmpl: 'scsi_call {selector}',
    fields: [f('selector', FT_STR)],
  },
  {
    ...base,
    id: 13,
    level: 2,
    kind: KIND_END,
    cls: 'logpoint',
    event: 'scsi_call',
    tmpl: 'return {addr}',
    fields: [f('addr', FT_U32, { flags: FF_HEX })],
  },
];

const SOURCES = [
  { id: 1, path: 'machine.scsi.bus', cls: 'scsi_bus' },
  { id: 2, path: 'machine.debug.logpoints.entries[0]', cls: 'logpoint' },
  { id: 3, path: 'machine.via1', cls: 'via6522' },
  { id: 4, path: 'machine.scc', cls: 'scc' },
  { id: 5, path: 'appletalk.atp', cls: 'atalk_atp' },
  { id: 6, path: 'appletalk.llap', cls: 'atalk_llap' },
  { id: 7, path: 'host.mouse', cls: 'host_mouse' },
  { id: 8, path: 'machine.screen', cls: 'screen' },
  { id: 9, path: 'machine.debug.logpoints.entries[1]', cls: 'logpoint' },
];

// A small deterministic generator
function rng(seed: number): () => number {
  let s = seed >>> 0 || 1;
  return () => {
    s ^= s << 13;
    s ^= s >>> 17;
    s ^= s << 5;
    return (s >>> 0) / 4294967296;
  };
}

// The messages of a run of `seconds` of guest time
export function demoMessages(seconds = 2, seed = 7): Uint8Array[] {
  const w = new WireWriter();
  const out: Uint8Array[] = [w.epoch(1)];
  const site = (id: number) => DEMO_SITES.find((s) => s.id === id)!;
  for (const s of DEMO_SITES) out.push(w.site(s));
  for (const s of SOURCES) out.push(w.source(s));
  const rand = rng(seed);
  type Ev = {
    t: number;
    site: number;
    source: number;
    values: (number | string)[];
    span?: number;
    parent?: number;
  };
  const evs: Ev[] = [];
  let span = 1;
  const end = seconds * 1e9;
  // Tasks: a state change every 2-30 ms
  const tasks = ['Finder', 'FileMgr', 'Idle', 'Server', 'SlideShow'];
  for (let t = 0; t < end; t += 2e6 + rand() * 28e6)
    evs.push({
      t,
      site: 3,
      source: 2,
      values: [tasks[Math.floor(rand() * tasks.length)], rand() < 0.6 ? 0 : 1],
    });
  // SCSI: a guest call around one or two commands, every ~40 ms
  for (let t = 1e6; t < end; t += 2e7 + rand() * 4e7) {
    const call = span++;
    evs.push({ t, site: 12, source: 9, values: ['read'], span: call });
    let tt = t + 5e4;
    const n = 1 + Math.floor(rand() * 2);
    for (let i = 0; i < n; i++) {
      const target = rand() < 0.8 ? 0 : 3;
      evs.push({ t: tt, site: 5, source: 1, values: [target, target === 0 ? 1 : 0] });
      if (target === 0) {
        const c = span++;
        const op = rand() < 0.7 ? 0 : 1;
        evs.push({
          t: tt + 2e4,
          site: 1,
          source: 1,
          values: [op, Math.floor(rand() * 0x40000), 8, 7, target],
          span: c,
          parent: call,
        });
        tt += 2e4 + 3e5 + rand() * 2e6;
        evs.push({ t: tt, site: 2, source: 1, values: [0, target, 7], span: c });
      } else tt += 2.5e5;
      tt += 3e4;
    }
    evs.push({ t: tt + 1e4, site: 13, source: 9, values: [0x40a2c8], span: call });
  }
  // AppleTalk: a transaction every ~100 ms with LLAP frames under it
  for (let t = 3e6; t < end; t += 6e7 + rand() * 8e7) {
    const tx = span++;
    const tid = Math.floor(rand() * 65536);
    evs.push({ t, site: 7, source: 5, values: [tid, 1, 254], span: tx });
    const frame = (tt: number, type: number, src: number, dst: number, len: number) =>
      evs.push({
        t: tt,
        site: 9,
        source: 6,
        values: [type, src, dst, len, len * 8 * 4340],
        parent: tx,
      });
    frame(t + 1e4, 3, 1, 254, 3);
    frame(t + 2e5, 4, 254, 1, 3);
    frame(t + 4e5, 0, 1, 254, 40);
    frame(t + 3e6, 3, 254, 1, 3);
    frame(t + 3.2e6, 4, 1, 254, 3);
    frame(t + 3.4e6, 0, 254, 1, 590);
    evs.push({
      t: t + 3.4e6 + 590 * 8 * 4340,
      site: 8,
      source: 5,
      values: [tid, 1, 254],
      span: tx,
    });
  }
  // A counter, text, frames and two clicks
  for (let t = 0; t < end; t += 5e6)
    evs.push({
      t,
      site: 6,
      source: 4,
      values: [Math.floor(16 + 16 * Math.sin(t / 1e8) + rand() * 8)],
    });
  for (let t = 0; t < end; t += 9e6 + rand() * 9e6)
    evs.push({
      t,
      site: 4,
      source: 3,
      values: [`IFR write $${Math.floor(rand() * 256).toString(16)}`],
    });
  for (let t = 0, n = 0; t < end; t += 1e9 / 60, n++)
    evs.push({ t, site: 11, source: 8, values: [n] });
  for (const c of [0.3, 0.7]) {
    evs.push({ t: c * end, site: 10, source: 7, values: [1, 200, 120] });
    evs.push({ t: c * end + 9e7, site: 10, source: 7, values: [2, 200, 120] });
  }
  evs.sort((a, b) => a.t - b.t);
  let instr = 0;
  for (const e of evs) {
    const s = site(e.site);
    instr = Math.max(instr + 1, Math.floor(e.t / 125));
    out.push(
      w.record(
        {
          site: e.site,
          source: e.source,
          span: e.span ?? 0,
          parent: e.parent ?? 0,
          level: s.level,
          pc: 0x400000 + e.site * 0x100,
          instr,
          time: e.t,
          values: e.values,
        },
        s.fields,
      ),
    );
  }
  return out;
}
