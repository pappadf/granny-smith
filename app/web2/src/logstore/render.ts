// Turns a record's values into text: each field as the core's text sink
// renders it (hex, enum names, booleans), and the event's template filled
// in.  Shared by the Logs table, the text search and the exports.

import { FF_HEX, FT_BOOL, FT_ENUM, KIND_TEXT, type FieldInfo, type SiteInfo } from './types';

// One value as text
export function formatValue(f: FieldInfo, v: number | string | null | undefined): string {
  if (v === null || v === undefined) return '';
  if (typeof v === 'string') return v;
  if (f.type === FT_ENUM) return f.names[v] ?? String(v);
  if (f.type === FT_BOOL) return v ? 'true' : 'false';
  if (f.flags & FF_HEX) return '0x' + v.toString(16).padStart(Math.max(1, f.width) * 2, '0');
  return String(v);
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

// The record's text: a free-text record's own, an event's template filled
// in (or `name field=value ...` when it has none)
export function renderText(site: SiteInfo, values: readonly (number | string | null)[]): string {
  if (site.kind === KIND_TEXT) return String(values[0] ?? '');
  if (!site.tmpl) {
    const kv = site.fields.map((f, i) => `${f.name}=${formatValue(f, values[i])}`);
    return [site.event, ...kv].join(' ');
  }
  let out = '';
  for (const p of compile(site))
    out += typeof p === 'number' ? formatValue(site.fields[p], values[p]) : p;
  return out;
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
