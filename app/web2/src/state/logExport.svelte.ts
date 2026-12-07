// The Logs panel's exports of records: CSV, JSON lines and a Perfetto
// trace of the records the Table's filters select (class, source, event,
// level and text, as the Table's own query applies them), over the
// Timeline's window (or all the store holds).

import { lookupFromMeta, toCsv, toJsonLines, toPerfetto } from '@/logstore/export';
import { logViews } from './logViews.svelte';
import { logStore, logQuery } from './logStore.svelte';
import { showNotification } from './toasts.svelte';
import { saveBlob } from '@/lib/saveBlob';
import { compactLocalStamp } from '@/lib/time';
import { filteredStreams, rowFilter } from '@/components/panel-views/logs/logFilter.svelte';

export type LogExportFormat = 'csv' | 'jsonl' | 'perfetto';

// The most records an export writes
const EXPORT_LIMIT = 2_000_000;

// Saves the records the table's filters select of `streams` (by default
// the streams those filters select) over the timeline's window (or all the
// store holds)
export async function exportLogs(format: LogExportFormat, streams?: number[]): Promise<void> {
  const meta = logStore.meta;
  if (meta && !streams) streams = filteredStreams(meta);
  if (!meta || !streams?.length) {
    showNotification('No records to export', 'error');
    return;
  }
  const w = logViews.window;
  const filter = rowFilter();
  const rows = await logQuery.rows({
    streams,
    t0: w?.t0,
    t1: w?.t1,
    ...filter,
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
    let spans = await logQuery.spansIn({
      t0,
      t1,
      streams,
      limit: EXPORT_LIMIT,
      withValues: true,
    });
    // With a level or text filter, only the spans whose begin record it let through
    if (filter.maxLevel !== undefined || filter.text) {
      // A lookup built and dropped within the call, not reactive state
      // eslint-disable-next-line svelte/prefer-svelte-reactivity
      const kept = new Set(rows.map((r) => `${r.stream}:${r.seq}`));
      spans = spans.filter((s) => kept.has(`${s.beginStream}:${s.beginSeq}`));
    }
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
