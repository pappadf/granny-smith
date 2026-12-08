// Turns a record's values into text: each field as the core's text sink
// renders it (hex, enum names, booleans), and the event's template filled
// in.  Shared by the Logs table, the text search and the exports.
//
// Where the page has a loaded profile, its display names (`names`: per
// field, per value) replace the values they name; the page registers where
// they come from (setDisplayNames).  The worker registers none, so its text
// is the core's; the text filter (textMatches) takes the names with the
// query and matches either text.

import { FF_HEX, FT_BOOL, FT_ENUM, KIND_TEXT, type FieldInfo, type SiteInfo } from './types';

// Display names: per field, per value as text
export type DisplayNames = Record<string, Record<string, string>>;

// Where the display names come from now (the loaded profile's), if anywhere
let namesSource: (() => DisplayNames | null | undefined) | null = null;

// Registers where the display names come from (null: none)
export function setDisplayNames(source: (() => DisplayNames | null | undefined) | null): void {
  namesSource = source;
}

// Control characters (C0, DEL, C1) a value may carry from guest memory (a
// Pascal string read past its end)
// eslint-disable-next-line no-control-regex -- matching them is the point
const CONTROL = /[\u0000-\u001f\u007f-\u009f]/g;

// Text with its control characters shown as escapes ("Sinder\x01"), so
// they neither vanish nor draw as boxes
export function visibleText(text: string): string {
  return text.replace(CONTROL, (c) => `\\x${c.charCodeAt(0).toString(16).padStart(2, '0')}`);
}

// The display name of a value of `field` as text: the loaded profile's
// name for it, else the value itself, its control characters escaped (the
// Pivot's, the Table's and the Timeline's labels)
export function displayValue(field: string, value: number | string | null | undefined): string {
  if (value === null || value === undefined) return '';
  const text = String(value);
  return namesSource?.()?.[field]?.[text] ?? visibleText(text);
}

// The value as the core renders it, without display names
function rawValue(f: FieldInfo, v: number | string): string {
  if (typeof v === 'string') return v;
  if (f.type === FT_ENUM) return f.names[v] ?? String(v);
  if (f.type === FT_BOOL) return v ? 'true' : 'false';
  if (f.flags & FF_HEX) return '0x' + v.toString(16).padStart(Math.max(1, f.width) * 2, '0');
  return String(v);
}

// One value as text: its display name, unless `raw` asks for the core's text
export function formatValue(
  f: FieldInfo,
  v: number | string | null | undefined,
  raw = false,
): string {
  if (v === null || v === undefined) return '';
  const text = rawValue(f, v);
  return raw ? text : displayValue(f.name, text);
}

// The template `{name}` references, compiled once per site
const compiled = new WeakMap<SiteInfo, (string | number)[]>();

// The template as literal runs and field indices
function compile(site: SiteInfo): (string | number)[] {
  let parts = compiled.get(site);
  if (parts) return parts;
  parts = [];
  const re = /\{([A-Za-z_][A-Za-z0-9_]*)\}/g;
  let last = 0;
  for (let m = re.exec(site.tmpl); m; m = re.exec(site.tmpl)) {
    const idx = site.fields.findIndex((f) => f.name === m![1]);
    if (idx < 0) continue; // not a field: kept as written
    if (m.index > last) parts.push(site.tmpl.slice(last, m.index));
    parts.push(idx);
    last = m.index + m[0].length;
  }
  if (last < site.tmpl.length) parts.push(site.tmpl.slice(last));
  compiled.set(site, parts);
  return parts;
}

// The record's text with each value as `text` gives it
function fill(
  site: SiteInfo,
  values: readonly (number | string | null)[],
  text: (f: FieldInfo, v: number | string | null | undefined) => string,
): string {
  if (site.kind === KIND_TEXT) return String(values[0] ?? '');
  if (!site.tmpl) {
    const kv = site.fields.map((f, i) => `${f.name}=${text(f, values[i])}`);
    return [site.event, ...kv].join(' ');
  }
  let out = '';
  for (const p of compile(site)) out += typeof p === 'number' ? text(site.fields[p], values[p]) : p;
  return out;
}

// The record's text: a free-text record's own, an event's template filled
// in (or `name field=value ...` when it has none); `raw` keeps the core's
// own value text instead of the profile's display names (the exports)
export function renderText(
  site: SiteInfo,
  values: readonly (number | string | null)[],
  raw = false,
): string {
  return fill(site, values, (f, v) => formatValue(f, v, raw));
}

// Whether the record's text holds `needle` (lower case): its text as the
// core renders it, or as shown with `names` (a profile's display names),
// so the text filter finds what the Table shows and what the core wrote
// alike, in every view and in the worker's queries
export function textMatches(
  site: SiteInfo,
  values: readonly (number | string | null)[],
  needle: string,
  names?: DisplayNames | null,
): boolean {
  if (!needle) return true;
  // The core's own text
  const raw = (f: FieldInfo, v: number | string | null | undefined): string =>
    v === null || v === undefined ? '' : rawValue(f, v);
  if (fill(site, values, raw).toLowerCase().includes(needle)) return true;
  if (!names || site.kind === KIND_TEXT) return false;
  // The text with the display names in place of the values they name
  const named = (f: FieldInfo, v: number | string | null | undefined): string => {
    const t = raw(f, v);
    return names[f.name]?.[t] ?? t;
  };
  return fill(site, values, named).toLowerCase().includes(needle);
}

// The record's fields as name=value pairs, for a table cell or a tooltip
export function renderFields(
  site: SiteInfo,
  values: readonly (number | string | null)[],
): [string, string][] {
  if (site.kind === KIND_TEXT) return [];
  return site.fields.map((f, i) => [f.name, formatValue(f, values[i])]);
}

// Guest time as text: seconds with microseconds ("12.345678 s")
export function formatTime(ns: number): string {
  if (!Number.isFinite(ns)) return '';
  return (ns / 1e9).toFixed(6);
}
