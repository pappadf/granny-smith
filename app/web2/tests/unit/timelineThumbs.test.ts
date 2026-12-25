// The Timeline's image export draws the Screen lane's thumbnails, placed as
// the live view places them (#508)

import { describe, expect, it } from 'vitest';
import { exportSvg, lightTheme } from '@granny-smith/draw';
import {
  drawTimeline,
  thumbPlacements,
  type TimelineGeom,
  type TimelineScene,
} from '@/components/panel-views/logs/timelineDraw';
import { FRAME_LANE, type TimelineModel } from '@/logstore/lanes';

// Frames every 100 ns over a window of 1000 to 2000 ns
const frames = Array.from({ length: 10 }, (_, i) => ({
  time: 1000 + i * 100,
  url: `data:image/jpeg;base64,F${i}`,
}));
const at = (t: number) => {
  let f: (typeof frames)[number] | null = null;
  for (const q of frames) if (q.time <= t) f = q;
  return f ?? frames[0];
};
const model: TimelineModel = {
  items: [],
  counters: [],
  markers: [],
  frames: frames.map((f) => f.time),
  splitValues: new Map(),
  nest: new Map(),
  legend: new Map(),
  domain: { values: new Map(), lanes: [] },
};
const scene = (thumbs: TimelineScene['thumbs']): TimelineScene => ({
  rows: [{ kind: 'frames', key: FRAME_LANE, label: 'Screen', depth: 0, draw: 'frames', group: '' }],
  model,
  t0: 1000,
  t1: 2000,
  selection: { span: null, seq: null },
  range: null,
  scrollY: 0,
  thumbs,
});
const opts = { width: 800, height: 200, theme: lightTheme, legend: false };

describe('Timeline export thumbnails', () => {
  it('embeds an <image> per thumbnail the live view would lay over the frame lane', () => {
    let geom: TimelineGeom | null = null;
    const svg = exportSvg((s, c) => {
      geom = drawTimeline(s, scene({ at }), { theme: c.theme, legend: false, full: true });
    }, opts);
    const placed = thumbPlacements(geom!, 1000, 2000, at);
    expect(placed.length).toBeGreaterThan(5);
    const images = svg.match(/<image [^>]*>/g) ?? [];
    expect(images.length).toBe(placed.length);
    placed.forEach((p, i) => expect(images[i]).toContain(`href="${p.thumb.url}"`));
    // Left to right in time, from the first frame
    expect(images[0]).toContain('href="data:image/jpeg;base64,F0"');
  });

  it('draws the frame lane as ticks only without thumbnails (the live canvas)', () => {
    const svg = exportSvg(
      (s, c) =>
        void drawTimeline(s, scene(undefined), { theme: c.theme, legend: false, full: true }),
      opts,
    );
    expect(svg).not.toContain('<image');
  });
});
