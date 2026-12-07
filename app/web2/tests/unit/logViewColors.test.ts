// The views' value colours: keyed by the value (not by when it was first
// seen) and distinct within one legend; the Timeline's marker labels.

import { describe, expect, it } from 'vitest';
import { lightTheme, SvgSurface } from '@granny-smith/draw';
import {
  assignSlots,
  drawTimeline,
  stableHash,
  valuePalette,
} from '@/components/panel-views/logs/timelineDraw';
import { rowYs } from '@/components/panel-views/logs/sequenceDraw';
import type { TimelineModel } from '@/logstore/lanes';
import type { SequenceModel, SeqItem } from '@/logstore/sequence';

describe('value colours', () => {
  it('gives a value the same slot whatever order or company it comes in', () => {
    const keys = ['status\u00010x00', 'status\u00010x02', 'phase\u0001bus_free'];
    const a = assignSlots(keys, 20);
    const b = assignSlots([...keys].reverse(), 20);
    expect([...a].sort()).toEqual([...b].sort());
    // Alone, a key takes its own hash's slot
    expect(assignSlots(['status\u00010x00'], 20).get('status\u00010x00')).toBe(
      stableHash('status\u00010x00') % 20,
    );
  });

  it('repeats no colour while the legend fits the palette', () => {
    const pal = valuePalette(lightTheme);
    expect(pal.length).toBeGreaterThanOrEqual(20);
    expect(new Set(pal).size).toBe(pal.length);
    const keys = Array.from({ length: pal.length }, (_, i) => `v\u0001${i}`);
    const slots = assignSlots(keys, pal.length);
    expect(new Set(slots.values()).size).toBe(pal.length);
  });
});

describe('timeline markers', () => {
  it('leaves out a label that would run into the one before', () => {
    const model: TimelineModel = {
      items: [],
      counters: [],
      markers: [0, 1, 2, 500].map((t, i) => ({ t: 1000 + t, label: 'click', stream: 1, seq: i })),
      frames: [],
      splitValues: new Map(),
      nest: new Map(),
      legend: new Map(),
    };
    const s = new SvgSurface({ width: 800, height: 200 });
    drawTimeline(
      s,
      {
        rows: [{ kind: 'lane', key: 'a', label: 'a', depth: 1, draw: 'instant', group: 'g' }],
        model,
        t0: 1000,
        t1: 2000,
        selection: { span: null, seq: null },
        range: null,
        scrollY: 0,
      },
      { theme: lightTheme, legend: false, full: true },
    );
    const svg = s.toString();
    expect(svg.match(/>click</g)?.length).toBe(2);
  });
});

describe('sequence to scale', () => {
  it('keeps every row apart and inside the height, time expanding where crowded', () => {
    const times = [0, 1, 2, 3, 4, 1e6, 1e6 + 1, 2e6];
    const items = times.map((time, index) => ({ index, time }) as SeqItem);
    const model = { items, t0: 0, t1: 2e6 } as SequenceModel;
    const ys = rowYs(model, 'scaled', 0, 400);
    for (let i = 1; i < ys.length; i++) expect(ys[i] - ys[i - 1]).toBeGreaterThanOrEqual(18);
    expect(ys[ys.length - 1]).toBeLessThanOrEqual(400);
    // The long gaps take the room the crowded rows leave
    expect(ys[5] - ys[4]).toBeGreaterThan(ys[1] - ys[0]);
  });
});
