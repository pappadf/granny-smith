// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it } from 'vitest';
import { createRawSnippet, tick } from 'svelte';
import { render, screen } from '@testing-library/svelte';
import PivotTable from '../src/component/PivotTable.svelte';
import type { PivotActions } from '../src/component/actions';
import { fromObjects } from '../src/core/source';
import { cfg, rows } from './fixtures';

// A toolbar snippet that records the actions it was handed.
function probe(label: string, seen: PivotActions[]) {
  return createRawSnippet((actions: () => PivotActions) => ({
    render: () => `<button type="button">${label}</button>`,
    setup: () => {
      seen.push(actions());
    },
  }));
}

describe('PivotTable toolbar', () => {
  it('shows the built-in export buttons by default', () => {
    render(PivotTable, { props: { source: fromObjects(rows), config: cfg({ rows: ['task'] }) } });
    for (const name of ['CSV', 'SVG', 'PNG'])
      expect(screen.getByRole('button', { name })).toBeTruthy();
  });

  it('hides them and renders the host snippets in the same toolbar', () => {
    const seen: PivotActions[] = [];
    const { container } = render(PivotTable, {
      props: {
        source: fromObjects(rows),
        config: cfg({ rows: ['task'] }),
        exports: false,
        toolbar: probe('Extra', seen),
        toolbarEnd: probe('Export', seen),
      },
    });
    expect(screen.queryByRole('button', { name: 'CSV' })).toBeNull();
    const bar = container.querySelector('[role="toolbar"]')!;
    expect(bar.textContent).toContain('Extra');
    expect(bar.textContent).toContain('Export');
    expect(seen).toHaveLength(2);
    expect(seen[0].canExport).toBe(true);
    expect(typeof seen[0].exportCsv).toBe('function');
    expect(typeof seen[0].exportSvg).toBe('function');
    expect(typeof seen[0].exportPng).toBe('function');
  });

  it('has accessible names without glyphs', () => {
    render(PivotTable, { props: { source: fromObjects(rows), config: cfg({ rows: ['task'] }) } });
    expect(screen.getByRole('button', { name: 'Add field…' })).toBeTruthy();
    expect(screen.getByRole('button', { name: 'Fields' })).toBeTruthy();
    expect(screen.getByRole('button', { name: 'Sort rows' })).toBeTruthy();
    for (const b of screen.getAllByRole('button')) {
      const name = b.getAttribute('aria-label') ?? b.textContent ?? '';
      expect(name).not.toMatch(/[▾×→+]/);
    }
  });
});

describe('PivotTable fields drawer', () => {
  it('folds when the view turns narrow, whatever was chosen while wide', async () => {
    // A ResizeObserver the test drives: each observer gets the width set
    const observers: ((w: number) => void)[] = [];
    const saved = globalThis.ResizeObserver;
    globalThis.ResizeObserver = class {
      cb: ResizeObserverCallback;
      constructor(cb: ResizeObserverCallback) {
        this.cb = cb;
      }
      observe(): void {
        observers.push((w) =>
          this.cb([{ contentRect: { width: w } } as ResizeObserverEntry], this as never),
        );
      }
      unobserve(): void {}
      disconnect(): void {}
    } as unknown as typeof ResizeObserver;
    try {
      render(PivotTable, {
        props: { source: fromObjects(rows), config: cfg({ rows: ['task'] }) },
      });
      const fields = () => screen.getByRole('button', { name: 'Fields' });
      const resize = async (w: number) => {
        for (const o of observers) o(w);
        await tick();
      };
      await resize(900);
      expect(fields().getAttribute('aria-expanded')).toBe('true');
      // Folded, then unfolded again by hand while wide
      fields().click();
      await tick();
      fields().click();
      await tick();
      expect(fields().getAttribute('aria-expanded')).toBe('true');
      // Docked narrow: folded
      await resize(400);
      expect(fields().getAttribute('aria-expanded')).toBe('false');
      // A choice in the narrow view holds while it stays narrow
      fields().click();
      await tick();
      await resize(420);
      expect(fields().getAttribute('aria-expanded')).toBe('true');
    } finally {
      globalThis.ResizeObserver = saved;
    }
  });
});
