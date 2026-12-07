// State shared by the Logs panel's views (Table, Timeline, Sequence,
// Pivot): which one shows, the Timeline's visible window (the Sequence view
// shows the records of the same window), the linked selection, and the
// loaded profile, whose rules every view reads.

import type { LoadedProfile, Profile } from '@/logstore/profile';
import type { StoreMeta } from '@/logstore/types';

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
  // Live, the stretch of newest guest time shown (ns); a zoom sets it
  liveSpan: number;
  selection: LogSelection;
  loaded: LoadedProfile | null;
  settingsOpen: boolean; // the Levels popover
}

export const logViews: LogViewsState = $state({
  view: 'table',
  window: null,
  live: true,
  liveFit: false,
  liveSpan: 2e9,
  selection: { span: null, seq: null, stream: null },
  loaded: null,
  settingsOpen: false,
});

// The narrowest window (ns)
export const MIN_SPAN = 1e3;

// The window every view shows: the shared one, else (live) every record
// held under Fit, or the newest liveSpan of records -- the Timeline's, so
// the Sequence view covers the same stretch while live too
export function shownWindow(
  meta: Pick<StoreMeta, 'tmin' | 'tmax'> | null,
): { t0: number; t1: number } | null {
  if (logViews.window) return logViews.window;
  if (!meta || !Number.isFinite(meta.tmax)) return null;
  if (logViews.liveFit && meta.tmax - meta.tmin >= MIN_SPAN)
    return { t0: meta.tmin, t1: meta.tmax };
  let t1 = meta.tmax;
  let t0 = t1 - logViews.liveSpan;
  if (t0 < meta.tmin) {
    t0 = meta.tmin;
    t1 = t0 + logViews.liveSpan;
  }
  return { t0, t1 };
}

// The Sequence view's own settings, kept across view switches until
// another profile loads (profile: the name they were set under; undefined
// before the view first shows)
export interface SequenceSettings {
  profile: string | null | undefined;
  depth: number;
  mode: 'scaled' | 'compressed';
  expanded: ReadonlySet<number>;
}

export const sequenceSettings: SequenceSettings = $state({
  profile: undefined,
  depth: 0,
  mode: 'compressed',
  // eslint-disable-next-line svelte/prefer-svelte-reactivity -- replaced whole, never mutated
  expanded: new Set<number>(),
});

// The loaded profile's rules, or null
export function activeProfile(): Profile | null {
  return logViews.loaded?.profile ?? null;
}

// Selects a span (a bar, an arrow pair) and, when known, its begin record,
// so the Table (which highlights records) shows it too
export function selectSpan(
  span: number | null,
  stream: number | null = null,
  seq: number | null = null,
): void {
  logViews.selection = { span, seq: seq !== null && seq >= 0 ? seq : null, stream };
}

// Selects a record (and the span it belongs to, if any)
export function selectRecord(
  seq: number | null,
  stream: number | null = null,
  span: number | null = null,
): void {
  logViews.selection = { span, seq, stream };
}

// Sets the shared window (the Timeline's zoom or pan): no longer live
export function setLogWindow(t0: number, t1: number): void {
  logViews.window = { t0, t1 };
  logViews.liveSpan = t1 - t0;
  logViews.live = false;
  logViews.liveFit = false;
}

// Follows the newest records again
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
