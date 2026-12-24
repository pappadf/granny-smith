// The Logs panel's table over the record store: records arrive as core
// log messages, show newest last, and filter by class, event and text;
// one event chosen makes its fields the columns.
import { describe, it, expect, beforeEach, onTestFinished, vi } from 'vitest';
import { render, waitFor } from '@testing-library/svelte';
import LogsView from '@/components/panel-views/logs/LogsView.svelte';
import {
  pushLogRecord,
  flushLogRecords,
  resetLogStoreForTests,
  logStore,
  logQuery,
} from '@/state/logStore.svelte';
import { logViews, followLive, setInView } from '@/state/logViews.svelte';
import { logFilter, resetLogFilter } from '@/components/panel-views/logs/logFilter.svelte';
import { demoMessages } from '@/logstore/demo';
import { logSettings, type GateRow } from '@/state/logSettings.svelte';
import { machine } from '@/state/machine.svelte';

// Feeds the demo run and waits for the store's meta
async function feed(): Promise<void> {
  for (const m of demoMessages(0.3)) pushLogRecord(m);
  flushLogRecords();
  await waitFor(() => expect(logStore.meta?.records).toBeGreaterThan(0));
}

beforeEach(() => {
  resetLogStoreForTests();
  resetLogFilter();
  logViews.view = 'table';
  followLive();
});

describe('LogsView (table)', () => {
  it('says how to get records when the store is empty', () => {
    const { container } = render(LogsView);
    expect(container.textContent).toContain('No records yet');
  });

  it('shows records with their source and rendered text', async () => {
    const { container } = render(LogsView);
    await feed();
    await waitFor(() => expect(container.querySelectorAll('.row').length).toBeGreaterThan(0));
    await waitFor(() =>
      expect(container.querySelector('.logs-status')?.textContent).toMatch(
        /\d+ records in the last 10 s/,
      ),
    );
    // The rows are drawn only where the list is scrolled to, so look for a
    // source the first rows hold
    const text = container.textContent ?? '';
    expect(text).toMatch(/machine\.(scc|screen|via1|debug|scsi)/);
  });

  it('filters by class and shows an event’s fields as columns', async () => {
    const { container } = render(LogsView);
    await feed();
    logFilter.cls = 'scsi_bus';
    logFilter.event = 'cmd';
    await waitFor(() => {
      const heads = [...container.querySelectorAll('.head .c-field')].map((e) => e.textContent);
      expect(heads).toEqual(['op', 'lba', 'len', 'initiator', 'target']);
    });
    await waitFor(() => {
      const rows = [...container.querySelectorAll('.row')];
      expect(rows.length).toBeGreaterThan(0);
      expect(rows.every((r) => r.textContent?.includes('machine.scsi.bus'))).toBe(true);
    });
  });

  it('filters by text', async () => {
    const { container } = render(LogsView);
    await feed();
    logFilter.text = 'IFR write';
    await waitFor(() => {
      const rows = [...container.querySelectorAll('.row')];
      expect(rows.length).toBeGreaterThan(0);
      expect(rows.every((r) => r.textContent?.includes('IFR write'))).toBe(true);
    });
  });

  it('opens the Levels drawer from its button, and closes it with Esc', async () => {
    const { getByRole, queryByRole } = render(LogsView);
    getByRole('button', { name: 'Levels' }).click();
    await waitFor(() => expect(logViews.settingsOpen).toBe(true));
    const drawer = await waitFor(() => getByRole('complementary', { name: 'Levels' }));
    drawer.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }));
    await waitFor(() => expect(logViews.settingsOpen).toBe(false));
    expect(queryByRole('complementary', { name: 'Levels' })).toBeNull();
  });

  it('shows the filters above every view, with Clear while one is set', async () => {
    const { container, getByLabelText, getByText } = render(LogsView);
    logViews.view = 'sequence';
    expect(getByLabelText('Filter by text')).toBeTruthy();
    expect(container.textContent).not.toContain('Clear');
    logFilter.cls = 'scsi_bus';
    await waitFor(() => expect(getByText('Clear')).toBeTruthy());
    getByText('Clear').click();
    await waitFor(() => expect(logFilter.cls).toBe(''));
    expect(container.textContent).not.toContain('Exports & Pivot');
  });

  it('puts what the view holds and what the store holds in the status line', async () => {
    const { container } = render(LogsView);
    await feed();
    await waitFor(() =>
      expect(container.querySelector('.logs-status')?.textContent).toMatch(
        /[\d,]+ records in the last 10 s · [\d,]+ held · [\d.]+ MB/,
      ),
    );
    expect(container.querySelector('.logs-status')?.textContent).not.toContain('Back to live');
    logViews.window = { t0: 0, t1: 1e9 };
    logViews.live = false;
    await waitFor(() =>
      expect(container.querySelector('.logs-status')?.textContent).toMatch(
        /[\d,]+ records in window/,
      ),
    );
    const back = [...container.querySelectorAll('.logs-status button')].find(
      (e) => e.textContent?.trim() === 'Back to live',
    ) as HTMLElement;
    back.click();
    await waitFor(() => expect(logViews.window).toBeNull());
  });

  it('counts the new filter\'s rows while records keep arriving during its query', async () => {
    const { container } = render(LogsView);
    await feed();
    const status = () => container.querySelector('.logs-status')?.textContent ?? '';
    logFilter.cls = 'scsi_bus';
    await waitFor(() => expect(status()).toMatch(/^[\d,]+ records/));
    const before = status().match(/^([\d,]+) records/)![1];
    // Every answer comes after a new store report (records arriving while
    // the query ran), so the table's query loop goes round again and again
    let busy = true;
    const real = logQuery.rows;
    const spy = vi.spyOn(logQuery, 'rows').mockImplementation(async (q) => {
      const got = await real(q);
      // A turn of the event loop, as a real query takes
      await new Promise((r) => setTimeout(r, 5));
      const m = logStore.meta;
      if (busy && m) logStore.meta = { ...m, generation: m.generation + 1 };
      return got;
    });
    onTestFinished(() => {
      busy = false;
      spy.mockRestore();
    });
    logFilter.cls = '';
    await waitFor(() => {
      const now = status().match(/^([\d,]+)\+? records/);
      expect(now && now[1]).not.toBe(before);
    });
    busy = false;
  });

  it('counts what a view drew of how many, when it drew only some', async () => {
    const { container } = render(LogsView);
    setInView(400, 'arrows', true, 546);
    await waitFor(() =>
      expect(container.querySelector('.logs-status')?.textContent).toContain(
        '400 of 546 arrows in the last 10 s',
      ),
    );
    setInView(12, 'bars');
    await waitFor(() =>
      expect(container.querySelector('.logs-status')?.textContent).toContain(
        '12 bars in the last 10 s',
      ),
    );
  });

  it('says a quiet stretch was quiet, and offers Back to live and Fit', async () => {
    const { container, getByRole } = render(LogsView);
    await feed();
    await waitFor(() => expect(container.querySelectorAll('.row').length).toBeGreaterThan(0));
    // A stretch long after the run's records
    logViews.window = { t0: 500e9, t1: 501e9 };
    logViews.live = false;
    await waitFor(() =>
      expect(container.querySelector('.logs-empty')?.textContent).toContain(
        'Nothing was recorded in this window (500.0–501.0 s).',
      ),
    );
    expect(container.textContent).not.toContain('dropped');
    getByRole('button', { name: 'Fit' }).click();
    await waitFor(() => expect(logViews.window).toBeNull());
    expect(logViews.liveFit).toBe(true);
  });

  it('shows a part alone with its namesake class as one row, and a long name whole', async () => {
    const gate = (cls: string, role: string, level: number): GateRow => ({
      gate: cls,
      classes: [cls],
      role,
      level,
      from: 'class',
      stdout: true,
      file: 'off',
      filtered: false,
      present: true,
    });
    logSettings.gates = [
      gate('scsi_bus', 'scsi_bus', 3),
      gate('floppy', 'floppy_controller', 2),
      gate('iwm', 'floppy_controller', 0),
    ];
    logSettings.roles = [];
    logSettings.loaded = true;
    machine.status = 'running';
    logViews.settingsOpen = true;
    const { getByRole, queryByRole, getByText } = render(LogsView);
    onTestFinished(() => {
      logViews.settingsOpen = false;
      logSettings.gates = [];
      logSettings.loaded = false;
      machine.status = 'no-machine';
    });
    await waitFor(() => expect(getByRole('group', { name: 'Level for scsi_bus' })).toBeTruthy());
    expect(queryByRole('group', { name: 'Level for part scsi_bus' })).toBeNull();
    expect(getByRole('group', { name: 'Level for part floppy_controller' })).toBeTruthy();
    expect(getByText('floppy_controller').textContent).toBe('floppy_controller');
    // The Levels button counts the raised classes in a pill
    expect(
      getByRole('button', { name: 'Levels, 2 raised' }).querySelector('.gs-badge'),
    ).toBeTruthy();
  });

  it('offers Clear filters when the filters hide every record, the focus then in the text filter', async () => {
    const { container, getByRole } = render(LogsView);
    await feed();
    logFilter.text = 'no record says this';
    const clear = await waitFor(() => getByRole('button', { name: 'Clear filters' }));
    expect(container.querySelector('.logs-empty')?.textContent).toContain(
      'No records match the filters in the last 10 s.',
    );
    clear.click();
    await waitFor(() => expect(logFilter.text).toBe(''));
    await waitFor(() =>
      expect(document.activeElement).toBe(container.querySelector('.log-filters .text-filter')),
    );
  });

  it('lists raised classes first in a part, an inherited level not pressed', async () => {
    const gate = (cls: string, level: number, from: GateRow['from']): GateRow => ({
      gate: cls,
      classes: [cls],
      role: 'via',
      level,
      from,
      stdout: true,
      file: 'off',
      filtered: false,
      present: true,
    });
    logSettings.gates = [gate('aaa_via', 0, 'default'), gate('zzz_via', 3, 'class')];
    logSettings.roles = [];
    logSettings.loaded = true;
    machine.status = 'running';
    logViews.settingsOpen = true;
    const { getByRole } = render(LogsView);
    onTestFinished(() => {
      logViews.settingsOpen = false;
      logSettings.gates = [];
      logSettings.loaded = false;
      machine.status = 'no-machine';
    });
    const zzz = await waitFor(() => getByRole('group', { name: 'Level for zzz_via' }));
    const aaa = getByRole('group', { name: 'Level for aaa_via' });
    // The raised class comes first
    expect(zzz.compareDocumentPosition(aaa) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy();
    expect(zzz.querySelector('[aria-pressed="true"]')?.textContent).toBe('3');
    expect(aaa.querySelector('[aria-pressed="true"]')).toBeNull();
    expect(aaa.querySelector('[data-implied]')?.textContent).toBe('0, default');
    expect(aaa.querySelector('[aria-haspopup="menu"]')?.textContent).toBe('4+');
  });

  it('names the loaded profile on its button', () => {
    const { getByRole } = render(LogsView);
    expect(getByRole('button', { name: 'Profile: none' })).toBeTruthy();
  });
});
