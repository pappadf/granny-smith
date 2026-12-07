// State shared by the Logs panel's views (Table, Timeline, Sequence,
// Pivot): which one shows, the Timeline's visible window (the Sequence view
// shows the records of the same window), the linked selection, and the
// loaded profile, whose rules every view reads.

import type { LoadedProfile, Profile } from '@/logstore/profile';

export type LogViewName = 'table' | 'timeline' | 'sequence' | 'pivot';

export interface LogSelection {
  span: number | null; // a span (bar, arrow pair)
  seq: number | null; // a record, by arrival number
  stream: number | null;
}

interface LogViewsState {
  view: LogViewName;
  // The Timeline's visible window in guest ns; null follows the newest
  // records (live)
  window: { t0: number; t1: number } | null;
  live: boolean;
  // Live, the Timeline shows every record held (Fit) rather than the newest
  // stretch, still following new ones; a zoom or pan, or followLive, ends it
  liveFit: boolean;
  selection: LogSelection;
  loaded: LoadedProfile | null;
  settingsOpen: boolean; // the Levels popover
}

export const logViews: LogViewsState = $state({
  view: 'table',
  window: null,
  live: true,
  liveFit: false,
  selection: { span: null, seq: null, stream: null },
  loaded: null,
  settingsOpen: false,
});

// The loaded profile's rules, or null
export function activeProfile(): Profile | null {
  return logViews.loaded?.profile ?? null;
}

export function selectSpan(span: number | null, stream: number | null = null): void {
  logViews.selection = { span, seq: null, stream };
}

export function selectRecord(
  seq: number | null,
  stream: number | null = null,
  span: number | null = null,
): void {
  logViews.selection = { span, seq, stream };
}

export function setLogWindow(t0: number, t1: number): void {
  logViews.window = { t0, t1 };
  logViews.live = false;
  logViews.liveFit = false;
}

export function followLive(): void {
  logViews.window = null;
  logViews.live = true;
  logViews.liveFit = false;
}

// Live, shows every record held while still following new ones
export function fitLive(): void {
  logViews.window = null;
  logViews.live = true;
  logViews.liveFit = true;
}
