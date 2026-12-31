// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it, vi } from 'vitest';
import { fireEvent, render, screen } from '@testing-library/svelte';
import PivotTable from '../src/component/PivotTable.svelte';
import { fromObjects } from '../src/core/source';
import type { PivotConfig } from '../src/core/config';
import { cfg, rows } from './fixtures';

describe('PivotTable component', () => {
  it('renders the table and reports configuration changes', async () => {
    const onchange = vi.fn();
    const { container } = render(PivotTable, {
      props: { source: fromObjects(rows), config: cfg({ rows: ['task'] }), onchange },
    });
    // The table shows the grouped counts.
    const cells = [...container.querySelectorAll('tbody tr')].map((r) => r.textContent);
    expect(cells).toEqual(['Finder4', 'MacWrite3', 'System1']);
    expect(screen.getByText('8 records')).toBeTruthy();

    // Add an attribute to the columns with the picker.
    const picker = screen.getByLabelText('Add attribute to cols') as HTMLSelectElement;
    picker.value = 'kind';
    await fireEvent.change(picker);
    const last = onchange.mock.calls.at(-1)![0] as PivotConfig;
    expect(last.cols).toEqual(['kind']);
    expect(container.querySelector('thead')!.textContent).toContain('fault');

    // Cycle the row sort order.
    await fireEvent.click(screen.getByLabelText('Sort rows'));
    expect((onchange.mock.calls.at(-1)![0] as PivotConfig).sort.rows).toBe('key-desc');

    // Switch to a chart renderer: a canvas replaces the table.
    const renderer = screen.getByLabelText('Renderer') as HTMLSelectElement;
    renderer.value = 'bars-stacked';
    await fireEvent.change(renderer);
    expect(container.querySelector('canvas')).not.toBeNull();
    expect(container.querySelector('table')).toBeNull();
  });

  it('filters values through the popup', async () => {
    const onchange = vi.fn();
    const { container } = render(PivotTable, {
      props: { source: fromObjects(rows), config: cfg({ rows: ['task'] }), onchange },
    });
    await fireEvent.click(screen.getByLabelText('Filter task'));
    const box = screen.getByLabelText('System', { exact: false }) as HTMLInputElement;
    await fireEvent.click(box);
    await fireEvent.click(screen.getByText('Apply'));
    expect((onchange.mock.calls.at(-1)![0] as PivotConfig).filters).toEqual({
      task: { exclude: ['System'] },
    });
    expect([...container.querySelectorAll('tbody tr')].map((r) => r.textContent)).toEqual([
      'Finder4',
      'MacWrite3',
    ]);
  });

  it('closes the popup on Escape and on a press outside, not inside', async () => {
    render(PivotTable, {
      props: { source: fromObjects(rows), config: cfg({ rows: ['task'] }) },
    });
    const open = () => fireEvent.click(screen.getByLabelText('Filter task'));
    const popup = () => screen.queryByRole('dialog');
    await open();
    expect(document.activeElement).toBe(popup());
    await fireEvent.pointerDown(screen.getByPlaceholderText('Search values'));
    expect(popup()).not.toBeNull();
    await fireEvent.keyDown(popup()!, { key: 'Escape' });
    expect(popup()).toBeNull();
    await open();
    await fireEvent.pointerDown(document.body);
    expect(popup()).toBeNull();
  });

  it('moves an attribute by drag and drop', async () => {
    const onchange = vi.fn();
    const { container } = render(PivotTable, {
      props: { source: fromObjects(rows), config: cfg({}), onchange },
    });
    const chip = container.querySelector('[data-zone="unused"] [data-attr="kind"]')!;
    const zone = container.querySelector('[data-zone="rows"]')!;
    const data = new Map<string, string>();
    const dataTransfer = {
      setData: (k: string, v: string) => data.set(k, v),
      getData: (k: string) => data.get(k) ?? '',
      effectAllowed: '',
      dropEffect: '',
    };
    await fireEvent.dragStart(chip, { dataTransfer });
    await fireEvent.dragOver(zone, { dataTransfer });
    await fireEvent.drop(zone, { dataTransfer });
    expect((onchange.mock.calls.at(-1)![0] as PivotConfig).rows).toEqual(['kind']);
  });
});

describe('PivotTable host parts', () => {
  it("gives the controls the host's classes and attributes", () => {
    const { container } = render(PivotTable, {
      props: {
        source: fromObjects(rows),
        config: cfg({ rows: ['task'] }),
        parts: {
          button: { class: 'host-btn', 'data-variant': 'secondary' },
          select: { class: 'host-sel' },
          selectWrap: { class: 'host-wrap', 'data-size': 'sm' },
        },
      },
    });
    const sort = screen.getByLabelText('Sort rows');
    expect(sort.classList.contains('pvt-btn')).toBe(true);
    expect(sort.classList.contains('host-btn')).toBe(true);
    expect(sort.getAttribute('data-variant')).toBe('secondary');
    const renderer = screen.getByLabelText('Renderer');
    expect(renderer.classList.contains('host-sel')).toBe(true);
    const wrap = renderer.closest('.pvt-select')!;
    expect(wrap.classList.contains('host-wrap')).toBe(true);
    expect(wrap.getAttribute('data-size')).toBe('sm');
    expect(container.querySelectorAll('select.host-sel').length).toBeGreaterThan(1);
  });
});
