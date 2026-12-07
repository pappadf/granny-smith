// The Logs panel's export holds the records the Table's filters select:
// class, source and event (by stream) and also the level and the text.

import { afterEach, describe, expect, it, vi } from 'vitest';

const saved: { text: string; name: string }[] = [];
vi.mock('@/lib/saveBlob', () => ({
  // Keeps what would have been saved
  saveBlob: (blob: Blob, name: string) => {
    void blob.text().then((text) => saved.push({ text, name }));
    return true;
  },
}));

import { exportLogs } from '@/state/logExport.svelte';
import { logQuery, logStore, pushLogRecord, resetLogStoreForTests } from '@/state/logStore.svelte';
import {
  filteredStreams,
  logFilter,
  resetLogFilter,
  rowFilter,
} from '@/components/panel-views/logs/logFilter.svelte';
import { demoMessages } from '@/logstore/demo';

// Feeds the demo run to the page's store and waits for its meta
async function feed(): Promise<void> {
  for (const m of demoMessages(0.5)) pushLogRecord(m);
  await logQuery.rows({ limit: 1, anchor: 'end' }); // flushes
  await vi.waitFor(() => expect(logStore.meta?.records).toBeGreaterThan(0));
}

describe('exportLogs', () => {
  afterEach(() => {
    resetLogFilter();
    resetLogStoreForTests();
    saved.length = 0;
  });

  it('applies the text and level filters as the Table does', async () => {
    await feed();
    logFilter.text = 'IFR write';
    logFilter.maxLevel = 4;
    const meta = logStore.meta!;
    const streams = filteredStreams(meta);
    const table = await logQuery.rows({ streams, ...rowFilter(), limit: 1e6, anchor: 'start' });
    const all = await logQuery.rows({ streams, limit: 1e6, anchor: 'start' });
    expect(table.length).toBeGreaterThan(0);
    expect(table.length).toBeLessThan(all.length);
    await exportLogs('csv', streams);
    await vi.waitFor(() => expect(saved.length).toBe(1));
    const lines = saved[0].text.trimEnd().split('\n');
    expect(lines.length - 1).toBe(table.length);
    expect(lines.slice(1).every((l) => l.includes('IFR write'))).toBe(true);
  });

  it('takes the Table’s streams when none are given', async () => {
    await feed();
    logFilter.cls = 'scsi_bus';
    await exportLogs('jsonl');
    await vi.waitFor(() => expect(saved.length).toBe(1));
    const objs = saved[0].text
      .trimEnd()
      .split('\n')
      .map((l) => JSON.parse(l));
    expect(objs.length).toBeGreaterThan(0);
    expect(objs.every((o) => o.cls === 'scsi_bus')).toBe(true);
  });
});
