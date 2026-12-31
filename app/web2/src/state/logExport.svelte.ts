// The Logs panel's exports of records: CSV, JSON lines and a Perfetto
// trace of the records the Table's filters select (class, source, event,
// level and text, as the Table's own query applies them), over the time
// every view shows (shownWindow: the held window, or live the newest
// stretch the scope follows, or everything held under Everything).
//
// The store builds the file (LogStore.exportBlob, in the worker), a page of
// records at a time into a Blob, so a large export neither holds every row
// on this page nor blocks it; past a moment a toast shows its progress.

import { scopeBounds } from './logViews.svelte';
import { logStore, logQuery } from './logStore.svelte';
import { dismissToast, showNotification, toasts } from './toasts.svelte';
import { saveBlob } from '@/lib/saveBlob';
import { compactLocalStamp } from '@/lib/time';
import { filteredStreams, rowFilter } from '@/components/panel-views/logs/logFilter.svelte';

export type LogExportFormat = 'csv' | 'jsonl' | 'perfetto';

// The most records an export writes
const EXPORT_LIMIT = 2_000_000;
// How long an export runs before its progress shows
const PROGRESS_AFTER_MS = 700;

const SUFFIX: Record<LogExportFormat, string> = {
  csv: 'csv',
  jsonl: 'jsonl',
  perfetto: 'perfetto.json',
};

// Saves the records the table's filters select of `streams` (by default
// the streams those filters select) over the time the views show
export async function exportLogs(format: LogExportFormat, streams?: number[]): Promise<void> {
  const meta = logStore.meta;
  if (meta && !streams) streams = filteredStreams(meta);
  if (!meta || !streams?.length) {
    showNotification('No records to export', 'error');
    return;
  }
  const bounds = scopeBounds(meta);
  const started = performance.now();
  let toast = 0;
  // The toast's text, kept current while the export runs
  const setProgress = (text: string): void => {
    if (!toast) {
      toast = showNotification(text, 'info');
      return;
    }
    const t =
      toasts.active.find((x) => x.id === toast) ?? toasts.queued.find((x) => x.id === toast);
    if (t) t.msg = text;
  };
  const onProgress = (done: number, total: number): void => {
    if (performance.now() - started < PROGRESS_AFTER_MS) return;
    const pct = total > 0 ? Math.min(99, Math.floor((done / total) * 100)) : 0;
    setProgress(`Exporting records… ${done.toLocaleString()} (${pct}%)`);
  };
  let result;
  try {
    result = await logQuery.exportBlob(
      {
        format,
        streams,
        ...bounds,
        ...rowFilter(),
        limit: EXPORT_LIMIT,
      },
      onProgress,
    );
  } catch (e) {
    if (toast) dismissToast(toast);
    showNotification(`Export failed: ${e instanceof Error ? e.message : String(e)}`, 'error');
    return;
  }
  if (toast) dismissToast(toast);
  // Streams were selected, but the text, the level or the time leave nothing
  if (result.rows === 0) {
    showNotification('No records to export', 'error');
    return;
  }
  saveBlob(result.blob, `logs-${compactLocalStamp()}.${SUFFIX[format]}`);
  if (result.truncated)
    showNotification(
      `Exported the first ${EXPORT_LIMIT} records; narrow the window for the rest`,
      'warning',
    );
}
