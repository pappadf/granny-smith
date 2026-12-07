// The Logs panel's shell state and its global actions, shared by the body
// (LogsView), the panel's tab strip (LogsHeaderActions, and PanelHeader's
// folded ⋯ menu) and the status line: the Storage dialog's open state, the
// showing view's extra note for the status line, the scope (Live or the
// held window) as text, and the Export, scope and ⋯ menus' items.

import type { ContextMenuItem } from '@/components/common/ContextMenu.svelte';
import { logStore, clearLogStore } from '@/state/logStore.svelte';
import {
  logViews,
  followLive,
  setLiveScope,
  shownWindow,
  LIVE_SCOPES,
} from '@/state/logViews.svelte';
import { askConfirm } from '@/state/dialogs.svelte';
import { exportLogs, type LogExportFormat } from '@/state/logExport.svelte';
import { formatTime } from '@/logstore/render';
import { filterParts, filteredStreams, formatCount } from './logFilter.svelte';

interface LogPanelState {
  storageOpen: boolean; // the Storage dialog
  // A note the showing view adds to the status line ("holding still…")
  note: string;
}

export const logPanel: LogPanelState = $state({ storageOpen: false, note: '' });

// Decimals that show a stretch of `span` ns to about three figures
function digitsFor(span: number): number {
  const s = Math.max(span, 1) / 1e9;
  return Math.max(0, Math.min(9, Math.ceil(-Math.log10(s)) + 3));
}

// Seconds with the given decimals ("215.04")
function secs(ns: number, digits: number): string {
  return (ns / 1e9).toFixed(digits);
}

// A window as the scope control shows it: "215.04 – 241.10 s (26.1 s)"
export function formatWindow(t0: number, t1: number): string {
  const d = digitsFor(t1 - t0);
  return `${secs(t0, d)} – ${secs(t1, d)} s (${secs(t1 - t0, Math.max(0, d - 1))} s)`;
}

// A window to the nanosecond, for a tooltip
export function formatWindowPrecise(t0: number, t1: number): string {
  return `${formatTime(t0)} – ${formatTime(t1)} s (${formatTime(t1 - t0)} s)`;
}

// What Live follows, in words: "last 2 s", "everything"
export function liveScopeText(): string {
  if (logViews.liveFit) return 'everything';
  const preset = LIVE_SCOPES.find((p) => p.span === logViews.liveSpan);
  if (preset) return preset.label.charAt(0).toLowerCase() + preset.label.slice(1);
  return `last ${+(logViews.liveSpan / 1e9).toPrecision(3)} s`;
}

// A window in few figures, for a narrow tab strip: "21.5–23.4 s"
export function formatWindowShort(t0: number, t1: number): string {
  const d = Math.max(0, digitsFor(t1 - t0) - 2);
  return `${secs(t0, d)}–${secs(t1, d)} s`;
}

// What the views cover, as the status line says it after a count: "in
// window", "in the last 10 s", "in all" (Everything)
export function scopePhrase(): string {
  if (logViews.window) return 'in window';
  if (logViews.liveFit) return 'in all';
  return `in the ${liveScopeText()}`;
}

// The scope control's text (and its short form, for a narrow strip),
// accessible name and tooltip
export function scopeText(): { text: string; short: string; label: string; title: string } {
  const w = logViews.window;
  if (w)
    return {
      short: formatWindowShort(w.t0, w.t1),
      text: formatWindow(w.t0, w.t1),
      label: `Time window ${formatWindow(w.t0, w.t1).replace('–', 'to')}`,
      title: `Every view shows ${formatWindowPrecise(w.t0, w.t1)}`,
    };
  const live = liveScopeText();
  const shown = shownWindow(logStore.meta);
  return {
    short: 'Live',
    text: `Live · ${live}`,
    label: `Live, ${live}`,
    title: shown
      ? `Every view follows the newest records: now ${formatWindowPrecise(shown.t0, shown.t1)}`
      : 'Every view follows the newest records',
  };
}

// Whether a live preset is the one in force
function presetOn(span: number | null): boolean {
  if (logViews.window) return false;
  return span === null ? logViews.liveFit : !logViews.liveFit && logViews.liveSpan === span;
}

// The scope menu: the live presets, and the way back to Live while a
// window is held; `prefix` names them in the folded ⋯ menu
export function scopeItems(prefix = ''): ContextMenuItem[] {
  const items: ContextMenuItem[] = LIVE_SCOPES.map((p) => ({
    label: `${prefix}${prefix ? p.label.toLowerCase() : p.label}`,
    checked: presetOn(p.span),
    action: () => setLiveScope(p.span),
  }));
  if (logViews.window) items.push({ sep: true }, { label: 'Back to live', action: followLive });
  return items;
}

// The Export menu: the filtered records over the time shown, in each format
export function exportItems(prefix = ''): ContextMenuItem[] {
  const what = filterParts().length ? ' (filtered)' : '';
  const run = (f: LogExportFormat) => () =>
    void exportLogs(f, logStore.meta ? filteredStreams(logStore.meta) : []);
  return [
    { label: `${prefix}CSV${what}`, icon: 'download', action: run('csv') },
    { label: `${prefix}JSON lines${what}`, icon: 'download', action: run('jsonl') },
    { label: `${prefix}Perfetto trace${what}`, icon: 'download', action: run('perfetto') },
  ];
}

// The ⋯ menu: storage and clearing, and Export's formats when the strip
// is too narrow for the Export button (withExport)
export function moreItems(withExport = false): ContextMenuItem[] {
  return [
    ...(withExport ? [...exportItems('Export '), { sep: true as const }] : []),
    { label: 'Storage…', action: () => (logPanel.storageOpen = true) },
    { sep: true },
    { label: 'Clear records…', action: () => void clearRecords() },
  ];
}

// Every global action, for the panel header's folded ⋯ menu
export function logsActionItems(): ContextMenuItem[] {
  return [
    ...scopeItems('Live: '),
    { sep: true },
    ...exportItems('Export '),
    { sep: true },
    ...moreItems(),
  ];
}

// Empties the store once the user agrees: the run's records cannot come back
export async function clearRecords(): Promise<void> {
  const n = logStore.meta?.records ?? 0;
  if (
    n > 0 &&
    !(await askConfirm({
      title: 'Clear records',
      message: `Throw away the ${formatCount(n)} records collected so far? They cannot be brought back.`,
      confirmText: 'Clear',
      danger: true,
    }))
  )
    return;
  clearLogStore();
}
