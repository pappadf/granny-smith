// The Logs table's filters, shared with the exports and the Pivot (which
// read what the table selects) and kept across tab switches.

import {
  recordClass,
  type Row,
  type SiteInfo,
  type SourceInfo,
  type StoreMeta,
} from '@/logstore/types';
import type { RowQuery } from '@/logstore/store';
import type { DisplayNames } from '@/logstore/render';
import { activeProfile } from '@/state/logViews.svelte';

interface LogFilterState {
  cls: string; // '' all
  source: string; // an object path; '' all
  event: string; // '' all
  maxLevel: number | null;
  text: string;
}

export const logFilter: LogFilterState = $state({
  cls: '',
  source: '',
  event: '',
  maxLevel: null,
  text: '',
});

// A table row: the record and what it was resolved to
export interface TableRow {
  row: Row;
  site: SiteInfo | undefined;
  source: SourceInfo | undefined;
  text: string;
}

// The streams the class, source and event filters let through.  A
// record's class is its site's (the event's), whichever object emitted it
export function filteredStreams(meta: StoreMeta): number[] {
  // A lookup built and dropped within the call, not reactive state
  // eslint-disable-next-line svelte/prefer-svelte-reactivity
  const sites = new Map(meta.sites.map((s) => [s.id, s]));
  // eslint-disable-next-line svelte/prefer-svelte-reactivity
  const sources = new Map(meta.sources.map((s) => [s.id, s]));
  const out: number[] = [];
  for (const st of meta.streams) {
    const site = sites.get(st.site);
    const src = sources.get(st.source);
    if (!site) continue;
    if (logFilter.cls && recordClass(site, src) !== logFilter.cls) continue;
    if (logFilter.source && (src?.path ?? '') !== logFilter.source) continue;
    if (logFilter.event && site.event !== logFilter.event) continue;
    out.push(st.id);
  }
  return out;
}

// The level and text filters as a rows query takes them (the Table's
// query and the exports, which must select the same records).  The text
// matches a record's text as the core wrote it or as shown with the loaded
// profile's display names (`names`, a plain copy the worker can take), so
// every view and export finds the same records
export function rowFilter(): Pick<RowQuery, 'maxLevel' | 'text' | 'names'> {
  const text = logFilter.text || undefined;
  const names = text ? activeProfile()?.names : undefined;
  return {
    maxLevel: logFilter.maxLevel ?? undefined,
    text,
    ...(names ? { names: $state.snapshot(names) as DisplayNames } : {}),
  };
}

// What the class, source and event pickers offer: what the store holds,
// the sources and events narrowed to the chosen class
export interface FilterChoices {
  classes: string[];
  sources: string[];
  events: string[];
}

// The pickers' choices from the store's streams
export function filterChoices(meta: StoreMeta | null): FilterChoices {
  // Sets built and dropped within the call, not reactive state
  // eslint-disable-next-line svelte/prefer-svelte-reactivity
  const sites = new Map((meta?.sites ?? []).map((s) => [s.id, s]));
  // eslint-disable-next-line svelte/prefer-svelte-reactivity
  const sources = new Map((meta?.sources ?? []).map((s) => [s.id, s]));
  // eslint-disable-next-line svelte/prefer-svelte-reactivity
  const classes = new Set<string>();
  // eslint-disable-next-line svelte/prefer-svelte-reactivity
  const paths = new Set<string>();
  // eslint-disable-next-line svelte/prefer-svelte-reactivity
  const events = new Set<string>();
  for (const st of meta?.streams ?? []) {
    const site = sites.get(st.site);
    if (!site) continue;
    const src = sources.get(st.source);
    const cls = recordClass(site, src);
    if (cls) classes.add(cls);
    if (logFilter.cls && cls !== logFilter.cls) continue;
    const path = src?.path;
    if (path) paths.add(path);
    if (site.event) events.add(site.event);
  }
  return { classes: [...classes].sort(), sources: [...paths].sort(), events: [...events].sort() };
}

// Drops a chosen source or event the chosen class no longer offers (after
// the class changed), so no filter is left in force that the pickers do
// not show
export function pruneLogFilter(meta: StoreMeta | null): void {
  if (!meta) return;
  const c = filterChoices(meta);
  if (logFilter.source && !c.sources.includes(logFilter.source)) logFilter.source = '';
  if (logFilter.event && !c.events.includes(logFilter.event)) logFilter.event = '';
}

// The epoch the filters were chosen in: a new machine's records start a
// new epoch, and filters on the old machine's classes and sources would
// hide everything (the pickers showing them blank)
let filterEpoch: number | null = null;

// Clears the filters when the store has moved to a new epoch
export function followEpoch(meta: StoreMeta | null): void {
  if (!meta) return;
  if (filterEpoch !== null && meta.epoch !== filterEpoch) resetLogFilter();
  filterEpoch = meta.epoch;
}

// Clears every filter
export function resetLogFilter(): void {
  logFilter.cls = '';
  logFilter.source = '';
  logFilter.event = '';
  logFilter.maxLevel = null;
  logFilter.text = '';
}

// The filters set, each as "what value", for the chip the other views show
// (the exports and the Pivot follow the Table's filters)
export function filterParts(): string[] {
  const out: string[] = [];
  if (logFilter.cls) out.push(`class ${logFilter.cls}`);
  if (logFilter.source) out.push(`source ${logFilter.source}`);
  if (logFilter.event) out.push(`event ${logFilter.event}`);
  if (logFilter.maxLevel !== null) out.push(`level ≤ ${logFilter.maxLevel}`);
  if (logFilter.text) out.push(`text “${logFilter.text}”`);
  return out;
}

// A count as the Logs panel shows it everywhere: grouped, "2,394"
export function formatCount(n: number): string {
  return n.toLocaleString('en-US');
}
