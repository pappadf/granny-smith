// The Logs panel's exports of records: CSV, JSON lines and a Perfetto
// trace of the streams the Table's filters select, over the Timeline's
// window (or all the store holds).

import { lookupFromMeta, toCsv, toJsonLines, toPerfetto } from '@/logstore/export';
import { logViews } from './logViews.svelte';
import { logStore, logQuery } from './logStore.svelte';
import { showNotification } from './toasts.svelte';
import { saveBlob } from '@/lib/saveBlob';
import { compactLocalStamp } from '@/lib/time';

export type LogExportFormat = 'csv' | 'jsonl' | 'perfetto';

// The most records an export writes
const EXPORT_LIMIT = 2_000_000;

// Saves the records of `streams` (the table's filters) over the timeline's
// window (or all the store holds)
export async function exportLogs(format: LogExportFormat, streams: number[]): Promise<void> {
  const meta = logStore.meta;
  if (!meta || !streams.length) {
    showNotification('No records to export', 'error');
    return;
  }
  const w = logViews.window;
  const rows = await logQuery.rows({
    streams,
    t0: w?.t0,
    t1: w?.t1,
    limit: EXPORT_LIMIT,
    anchor: 'start',
  });
  const look = lookupFromMeta(meta);
  const stamp = compactLocalStamp();
  let text: string;
  let type: string;
  let name: string;
  if (format === 'csv') {
    text = toCsv(rows, look);
    type = 'text/csv';
    name = `logs-${stamp}.csv`;
  } else if (format === 'jsonl') {
    text = toJsonLines(rows, look);
    type = 'application/x-ndjson';
    name = `logs-${stamp}.jsonl`;
  } else {
    const t0 = w?.t0 ?? meta.tmin;
    const t1 = w?.t1 ?? meta.tmax;
    const spans = await logQuery.spansIn({
      t0,
      t1,
      streams,
      limit: EXPORT_LIMIT,
      withValues: true,
    });
    text = toPerfetto(rows, spans, look, t1);
    type = 'application/json';
    name = `logs-${stamp}.perfetto.json`;
  }
  saveBlob(new Blob([text], { type }), name);
  if (rows.length >= EXPORT_LIMIT)
    showNotification(
      `Exported the first ${EXPORT_LIMIT} records; narrow the window for the rest`,
      'warning',
    );
}
