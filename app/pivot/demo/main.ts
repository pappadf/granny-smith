// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The demo: sample records through fromObjects into the Svelte component
// and into the <pivot-table> custom element.

import { mount } from 'svelte';
import { PivotTable } from '../src/component/index.ts';
import { defaultConfig, fromObjects, type PivotConfig } from '../src/index.ts';
import '../element/index.ts';

// Deterministic sample: page faults and disk I/O by task over ten seconds.
function sample(n: number): Record<string, unknown>[] {
  const tasks = ['Finder', 'MacWrite', 'MacPaint', 'System', 'HyperCard', 'ResEdit'];
  const kinds = ['page fault', 'disk read', 'disk write', 'trap'];
  let seed = 7;
  // A small LCG, high bits only.
  const rnd = (k: number) => {
    seed = (seed * 1103515245 + 12345) >>> 0;
    return (seed >>> 16) % k;
  };
  const out: Record<string, unknown>[] = [];
  for (let i = 0; i < n; i++) {
    const task = tasks[Math.min(rnd(8), tasks.length - 1)];
    out.push({
      task,
      kind: kinds[rnd(kinds.length)],
      size: 512 * (1 + rnd(16)),
      t: Math.round((i / n) * 10_000), // milliseconds
    });
  }
  return out;
}

const source = fromObjects(sample(5000), { types: { t: 'time' } });

// The component, binned by second, as stacked bars.
const config: PivotConfig = {
  ...defaultConfig(),
  derived: [{ name: 'second', fn: 'timeBin', attr: 't', width: 1000 }],
  rows: ['second'],
  cols: ['task'],
  renderer: 'bars-stacked',
};
const shown = document.getElementById('config')!;
mount(PivotTable, {
  target: document.getElementById('component')!,
  props: {
    source,
    config,
    title: 'Events per second by task',
    onchange: (c: PivotConfig) => (shown.textContent = JSON.stringify(c, null, 2)),
  },
});
shown.textContent = JSON.stringify(config, null, 2);

// The custom element: properties in, a change event out.
const el = document.getElementById('element')!;
Object.assign(el, {
  source,
  config: { ...defaultConfig(), rows: ['task'], cols: ['kind'], renderer: 'table-heatmap' },
});
el.addEventListener('change', (e) => console.log('pivot-table change', (e as CustomEvent).detail));
