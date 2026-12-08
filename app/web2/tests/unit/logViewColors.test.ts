// The views' value colours: keyed by the value (not by when it was first
// seen) and distinct within one legend; the Timeline's marker labels.

import { describe, expect, it } from 'vitest';
import { CATEGORICAL_WIDE, lightTheme, SvgSurface } from '@granny-smith/draw';
import {
  assignSlots,
  drawTimeline,
  stableHash,
  timeTicks,
  valuePalette,
  valueSlot,
  errorLike,
  fitLabel,
  softFill,
  stateSlot,
} from '@/components/panel-views/logs/timelineDraw';
import { timeScale } from '@granny-smith/draw';
import { colorKey, type ColorDomain } from '@/logstore/lanes';
import {
  gutterWidth,
  MIN_COL,
  rowYs,
  sequenceWidth,
  visibleColumns,
} from '@/components/panel-views/logs/sequenceDraw';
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

describe('stable value colours', () => {
  const domain: ColorDomain = {
    values: new Map([['phase', ['bus_free', 'command', 'data_in', 'data_out', 'status']]]),
    lanes: [],
  };

  it("gives a value its field's slot, whatever else a window holds", () => {
    const slot = (field: string, v: string) => valueSlot(domain, colorKey(field, v), 20);
    // A dictionary's values never share a slot, and keep it
    const phases = domain.values.get('phase')!.map((v) => slot('phase', v));
    expect(new Set(phases).size).toBe(phases.length);
    // A field of up to ten values takes the palette's first, most distinct ten
    const dict = domain.values.get('phase')!;
    expect(slot('phase', 'command')).toBe(
      assignSlots(dict, dict.length <= 10 ? 10 : 20).get('command'),
    );
    if (dict.length <= 10) expect(phases.every((p) => p < 10)).toBe(true);
    // A number outside any dictionary: by its value, neighbours apart
    expect(slot('status', '0x00')).not.toBe(slot('status', '0x02'));
    expect(slot('status', '0x00')).toBe(slot('status', '0x00'));
    // Text outside any dictionary: a free slot on first sight, kept after
    const names = ['FileMgr', 'Finder', 'Idle', 'Server', 'SlideShow'];
    const first = names.map((v) => slot('task', v));
    expect(new Set(first).size).toBe(names.length);
    expect(first.every((s) => s < 10)).toBe(true);
    expect(names.map((v) => slot('task', v))).toEqual(first);
    // ... and as states: none moved off the red onto another's colour
    const states = names.map((v) => stateSlot(domain, colorKey('task', v), CATEGORICAL_WIDE));
    expect(new Set(states).size).toBe(names.length);
  });

  it('draws the same value in the same colour in two windows', () => {
    // Two windows: "command" alone, then with every other phase
    const fills = (values: string[]): Map<string, string> => {
      const model: TimelineModel = {
        items: values.map((v, i) => ({
          lane: 'a',
          type: 'bar',
          t0: 1000 + i * 100,
          t1: 1090 + i * 100,
          color: colorKey('phase', v),
          level: 0,
          stream: 0,
          seq: i,
          time: 1000 + i * 100,
          values: null,
          span: 0,
          parent: 0,
        })),
        counters: [],
        markers: [],
        frames: [],
        splitValues: new Map(),
        nest: new Map(),
        legend: new Map(values.map((v) => [colorKey('phase', v), `phase: ${v}`])),
        domain,
      };
      const s = new SvgSurface({ width: 800, height: 200 });
      drawTimeline(
        s,
        {
          rows: [{ kind: 'lane', key: 'a', label: 'a', depth: 1, draw: 'state', group: 'g' }],
          model,
          t0: 1000,
          t1: 2000,
          selection: { span: null, seq: null },
          range: null,
          scrollY: 0,
        },
        { theme: lightTheme, legend: true, full: true },
      );
      // The legend's swatch colour per label
      const out = new Map<string, string>();
      const svg = s.toString();
      for (const v of values) {
        const pal = valuePalette(lightTheme);
        const c = pal[valueSlot(domain, colorKey('phase', v), pal.length)];
        expect(svg).toContain(c);
        out.set(v, c);
      }
      return out;
    };
    const alone = fills(['command']);
    const all = fills(['bus_free', 'data_in', 'command', 'status', 'data_out']);
    expect(all.get('command')).toBe(alone.get('command'));
  });
});

describe('timeline axis', () => {
  it('labels ticks in guest seconds, relative to the first when far in', () => {
    const x = timeScale([215.0476e9, 215.0486e9], [0, 1000], { unit: 1e-9 });
    const ticks = timeTicks(x, 8);
    expect(ticks.every((t) => / s$/.test(t.label))).toBe(true);
    expect(ticks[0].label).toMatch(/^215\.04\d+ s$/);
    // Far in: the first absolute, the rest "+n ns"
    const far = timeTicks(timeScale([215e9, 215e9 + 2000], [0, 1000], { unit: 1e-9 }), 8);
    expect(far[0].label).toMatch(/^215\.\d{7,9} s$/);
    expect(far.slice(1).every((t) => t.label.startsWith('+'))).toBe(true);
    // Zoomed out: whole seconds, never m:ss
    const out = timeTicks(timeScale([0, 300e9], [0, 1000], { unit: 1e-9 }), 8);
    expect(out.every((t) => /^\d+ s$/.test(t.label))).toBe(true);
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
      domain: { values: new Map(), lanes: [] },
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
    // Each label sits on a chip of the background, drawn after the lines
    const lastLine = svg.lastIndexOf('stroke-dasharray');
    expect(svg.indexOf('>click<')).toBeGreaterThan(lastLine);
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

describe('timeline: state colours and bar labels', () => {
  const pal = valuePalette(lightTheme);
  const red = pal.indexOf('#e15759');
  const domain = (values: string[]): ColorDomain => ({
    values: new Map([['phase', values]]),
    lanes: [],
  });

  it('keeps ordinary state values off the red, and puts errors on it', () => {
    expect(errorLike('timeout')).toBe(true);
    expect(errorLike('check failed')).toBe(true);
    expect(errorLike('bus_free')).toBe(false);
    expect(errorLike('status')).toBe(false);
    // Many values, so one would land on the red by its hash alone
    const values = Array.from({ length: 19 }, (_, i) => `v${i}`);
    const d = domain(values);
    const slots = values.map((v) => stateSlot(d, colorKey('phase', v), pal));
    expect(slots).not.toContain(red);
    expect(new Set(slots).size).toBe(values.length);
    expect(stateSlot(d, colorKey('phase', 'error'), pal)).toBe(red);
  });

  it('softens a state fill toward the background', () => {
    expect(softFill('#ff0000', '#ffffff')).not.toBe('#ff0000');
    expect(softFill('rgb(1,2,3)', '#ffffff')).toBe('rgb(1,2,3)');
  });

  it('cuts a label to fit, with an ellipsis', () => {
    const s = new SvgSurface({ width: 100, height: 100 });
    const style = { family: lightTheme.font, size: lightTheme.fontSize };
    const full = 'READ 2869 blocks=1';
    expect(fitLabel(s, full, 1000, style)).toBe(full);
    const cut = fitLabel(s, full, 40, style);
    expect(cut.endsWith('…')).toBe(true);
    expect(s.measureText(cut, style)).toBeLessThanOrEqual(40);
    expect(fitLabel(s, full, 2, style)).toBe('');
  });
});

describe('timeline bar labels', () => {
  // One lane holding bars at the given [t0, t1] with a label each
  const drawBars = (bars: [number, number, string][], labelW?: string): string => {
    const model: TimelineModel = {
      items: bars.map(([t0, t1, label], i) => ({
        lane: 'a',
        type: 'bar',
        t0,
        t1,
        color: '',
        label,
        level: 0,
        stream: 1,
        seq: i,
        time: t0,
        values: null,
        span: i + 1,
        parent: 0,
      })),
      counters: [],
      markers: [],
      frames: [],
      splitValues: new Map(),
      nest: new Map(),
      legend: new Map(),
      domain: { values: new Map(), lanes: [] },
    };
    const s = new SvgSurface({ width: 800, height: 200 });
    drawTimeline(
      s,
      {
        rows: [
          { kind: 'lane', key: 'a', label: labelW ?? 'a', depth: 1, draw: 'span', group: 'g' },
        ],
        model,
        t0: 0,
        t1: 1000,
        selection: { span: null, seq: null },
        range: null,
        scrollY: 0,
      },
      { theme: lightTheme, legend: false, full: true },
    );
    return s.toString();
  };

  it("stops a bar's label where the next bar on its row starts", () => {
    // Two long bars, the second starting just after the first: the first's
    // label has no room left and is left out, never drawn under the second
    const svg = drawBars([
      [100, 900, 'treq in'],
      [110, 900, 'treq out'],
    ]);
    expect(svg).toContain('>treq out<');
    expect(svg).not.toContain('>treq in<');
    expect(svg).not.toMatch(/>treq[^<]*…</);
  });

  it('ends a lane label too long for its column in an ellipsis', () => {
    const svg = drawBars(
      [[100, 200, 'x']],
      'machine.scsi.bus.device[0] · cmd · a very long lane name',
    );
    expect(svg).toMatch(/>machine[^<]*…</);
  });
});

describe('sequence columns', () => {
  // A model of arrows between the participants given per row
  const model = (rows: [number, number][]): SequenceModel =>
    ({
      participants: [0, 1, 2, 3].map((i) => ({ key: `p${i}`, label: `p${i}` })),
      items: rows.map(
        ([from, to], index) => ({ index, from, to, arrow: true, time: index }) as SeqItem,
      ),
      activations: [],
      t0: 0,
      t1: rows.length,
    }) as unknown as SequenceModel;

  it('gives columns only to the participants of the arrows in sight', () => {
    const m = model([
      [0, 1],
      [0, 1],
      [2, 3],
      [2, 3],
    ]);
    const ys = rowYs(m, 'compressed', 0, 0); // 22 apart
    expect(visibleColumns(m, ys, 0, ys[1] - 10)).toEqual([0, 1]);
    expect(visibleColumns(m, ys, ys[2] + 25, ys[3] + 10)).toEqual([2, 3]);
    expect(visibleColumns(m, ys, 0, 100)).toEqual([0, 1, 2, 3]);
    // Nothing in sight: every column
    expect(visibleColumns(m, ys, 500, 600)).toEqual([0, 1, 2, 3]);
  });

  it('sizes the columns to the view, a narrow view with a narrow time column', () => {
    expect(gutterWidth(340)).toBeLessThan(gutterWidth(900));
    // Two columns fit 340 px: no wider than the view
    expect(sequenceWidth(2, 340, gutterWidth(340))).toBe(340);
    // Many columns past the view: the narrowest each, scrolled sideways
    expect(sequenceWidth(6, 340, gutterWidth(340))).toBe(gutterWidth(340) + 16 + 6 * MIN_COL);
    expect(MIN_COL).toBeLessThanOrEqual(90);
  });
});
