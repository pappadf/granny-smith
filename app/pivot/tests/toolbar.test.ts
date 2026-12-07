// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it } from 'vitest';
import { createRawSnippet } from 'svelte';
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
