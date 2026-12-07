// The Logs panel's table over the record store: records arrive as core
// log messages, show newest last, and filter by class, event and text;
// one event chosen makes its fields the columns.
import { describe, it, expect, beforeEach } from 'vitest';
import { render, waitFor } from '@testing-library/svelte';
import LogsView from '@/components/panel-views/logs/LogsView.svelte';
import {
  pushLogRecord,
  flushLogRecords,
  resetLogStoreForTests,
  logStore,
} from '@/state/logStore.svelte';
import { logViews } from '@/state/logViews.svelte';
import { logFilter, resetLogFilter } from '@/components/panel-views/logs/logFilter.svelte';
import { demoMessages } from '@/logstore/demo';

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
  logViews.window = null;
  logViews.live = true;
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
    expect(container.querySelector('.logs-status')?.textContent).toMatch(/\d+ shown/);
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

  it('opens the settings from Levels', async () => {
    const { getByRole } = render(LogsView);
    getByRole('button', { name: 'Levels' }).click();
    await waitFor(() => expect(logViews.settingsOpen).toBe(true));
    logViews.settingsOpen = false;
  });
});
