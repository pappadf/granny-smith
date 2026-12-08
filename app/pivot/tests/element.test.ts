// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it } from 'vitest';
import { tick } from 'svelte';
import '../element/index';
import { defaultConfig, fromObjects, type PivotConfig } from '../src/core/index';
import { rows } from './fixtures';

describe('<pivot-table> custom element', () => {
  it('renders from properties and dispatches change events', async () => {
    const el = document.createElement('pivot-table') as HTMLElement & {
      source: unknown;
      config: PivotConfig;
    };
    document.body.appendChild(el);
    el.source = fromObjects(rows);
    el.config = { ...defaultConfig(), rows: ['task'] };
    await tick();
    await new Promise((r) => setTimeout(r, 0));
    const body = [...el.querySelectorAll('tbody tr')].map((r) => r.textContent);
    expect(body).toEqual(['Finder4', 'MacWrite3', 'System1']);
    const seen: PivotConfig[] = [];
    el.addEventListener('change', (e) => seen.push((e as CustomEvent<PivotConfig>).detail));
    (el.querySelector('[aria-label="Sort rows"]') as HTMLButtonElement).click();
    await tick();
    expect(seen.at(-1)?.sort.rows).toBe('key-desc');
    el.remove();
  });
});
