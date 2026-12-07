// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Scales map data values to pixels and choose readable tick values:
// linear (numbers), time (durations or clock time) and band (categories).

// A continuous scale from a data domain onto a pixel range.
export interface Scale {
  readonly kind: 'linear' | 'time';
  readonly domain: readonly [number, number];
  readonly range: readonly [number, number];
  // Data value to pixel.
  map(v: number): number;
  // Pixel to data value.
  invert(px: number): number;
  // Tick values inside the domain, about `count` of them.
  ticks(count?: number): number[];
  // Label for a tick value; `ticks` gives the spacing context.
  format(v: number, count?: number): string;
}

// Options for a linear scale.
export interface LinearScaleOptions {
  // Extend the domain to round tick values.
  nice?: boolean | number;
  // Override the tick label format.
  format?: (v: number) => string;
}

// A step of 1, 2 or 5 times a power of ten near span / count.
export function niceStep(span: number, count: number): number {
  if (!(span > 0) || !(count > 0)) return 1;
  const raw = span / count;
  const mag = Math.pow(10, Math.floor(Math.log10(raw)));
  const norm = raw / mag;
  // Snap the normalised step to the nearest of 1, 2, 5, 10.
  const k = norm < 1.5 ? 1 : norm < 3 ? 2 : norm < 7 ? 5 : 10;
  return k * mag;
}

// Number of decimals needed to print multiples of a step exactly.
export function stepDecimals(step: number): number {
  if (!(step > 0)) return 0;
  return Math.max(0, Math.min(12, -Math.floor(Math.log10(step) + 1e-9)));
}

// Extend a domain outward to multiples of a nice step.
export function niceDomain(d0: number, d1: number, count = 5): [number, number] {
  if (d0 === d1) return d0 === 0 ? [0, 1] : [Math.min(0, d0), Math.max(0, d1)];
  const step = niceStep(d1 - d0, count);
  return [Math.floor(d0 / step) * step, Math.ceil(d1 / step) * step];
}

// Multiples of `step` between d0 and d1, rounded to the step's precision.
function stepTicks(d0: number, d1: number, step: number): number[] {
  if (!(step > 0) || !Number.isFinite(d0) || !Number.isFinite(d1)) return [];
  const lo = Math.min(d0, d1);
  const hi = Math.max(d0, d1);
  const first = Math.ceil(lo / step - 1e-9);
  const last = Math.floor(hi / step + 1e-9);
  const dec = stepDecimals(step);
  const out: number[] = [];
  // Cap the tick count so a degenerate step cannot run away.
  for (let i = first; i <= last && out.length < 1000; i++)
    out.push(Number((i * step).toFixed(dec)));
  return out;
}

// SI suffixes for large magnitudes.
const SI: readonly [number, string][] = [
  [1e12, 'T'],
  [1e9, 'G'],
  [1e6, 'M'],
  [1e3, 'k'],
];

// Format a number for a tick spaced `step` apart: SI suffix when large.
export function formatNumber(v: number, step = 0): string {
  const a = Math.abs(v);
  for (const [k, suffix] of SI) {
    if (a >= k && a >= 10000) {
      const dec = step > 0 ? stepDecimals(step / k) : 1;
      return `${trimZeros((v / k).toFixed(Math.min(dec, 3)))}${suffix}`;
    }
  }
  if (step > 0) return (Object.is(v, -0) ? 0 : v).toFixed(stepDecimals(step));
  if (Number.isInteger(v)) return String(v);
  return trimZeros(v.toPrecision(4));
}

// Strip trailing zeros after a decimal point.
function trimZeros(s: string): string {
  return s.includes('.') ? s.replace(/\.?0+$/, '') : s;
}

// The affine map shared by linear and time scales.
function affine(domain: readonly [number, number], range: readonly [number, number]) {
  const span = domain[1] - domain[0] || 1;
  const k = (range[1] - range[0]) / span;
  return {
    map: (v: number) => range[0] + (v - domain[0]) * k,
    invert: (px: number) => domain[0] + (px - range[0]) / (k || 1),
  };
}

// A linear scale.
export function linearScale(
  domain: readonly [number, number],
  range: readonly [number, number],
  opts: LinearScaleOptions = {},
): Scale {
  const count = typeof opts.nice === 'number' ? opts.nice : 5;
  const d: [number, number] = opts.nice ? niceDomain(domain[0], domain[1], count) : [...domain];
  const { map, invert } = affine(d, range);
  return {
    kind: 'linear',
    domain: d,
    range,
    map,
    invert,
    ticks: (n = 5) => stepTicks(d[0], d[1], niceStep(Math.abs(d[1] - d[0]), n)),
    format: (v, n = 5) =>
      opts.format ? opts.format(v) : formatNumber(v, niceStep(Math.abs(d[1] - d[0]), n)),
  };
}

// Options for a time scale.
export interface TimeScaleOptions {
  // Seconds per domain unit (1e-6 when values are microseconds).
  unit?: number;
  // 'elapsed' prints durations (1.5 ms, 2:30); 'clock' treats values as
  // time since the Unix epoch and prints UTC wall-clock time.
  mode?: 'elapsed' | 'clock';
  format?: (v: number) => string;
}

// Candidate tick steps in seconds, smallest first.
const TIME_STEPS: readonly number[] = (() => {
  const out: number[] = [];
  // Decimal steps from a nanosecond to a second.
  for (let e = -9; e < 0; e++) for (const m of [1, 2, 5]) out.push(m * Math.pow(10, e));
  // Clock-friendly steps from a second to a week.
  out.push(1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800);
  out.push(3600, 7200, 10800, 21600, 43200, 86400, 172800, 604800);
  // Decimal multiples of a day beyond that.
  for (let e = 1; e < 6; e++) for (const m of [1, 2, 5]) out.push(m * Math.pow(10, e) * 86400);
  return out;
})();

// The smallest time step (seconds) giving at most about `count` ticks.
export function timeStep(spanSeconds: number, count: number): number {
  const raw = spanSeconds / Math.max(1, count);
  for (const s of TIME_STEPS) if (s >= raw * 0.999) return s;
  return TIME_STEPS[TIME_STEPS.length - 1];
}

// Format a duration in seconds for ticks `step` seconds apart.
export function formatDuration(seconds: number, step: number): string {
  const sign = seconds < 0 ? '-' : '';
  const s = Math.abs(seconds);
  // Sub-second steps print in the largest unit that keeps them readable.
  if (step < 1) {
    const [div, unit] =
      step < 1e-6 ? [1e-9, 'ns'] : step < 1e-3 ? [1e-6, 'µs'] : s < 1 ? [1e-3, 'ms'] : [1, 's'];
    if (s === 0) return '0';
    return `${sign}${(s / div).toFixed(stepDecimals(step / div))} ${unit}`;
  }
  if (step < 60 && s < 60) return `${sign}${s.toFixed(0)} s`;
  const h = Math.floor(s / 3600);
  const m = Math.floor((s % 3600) / 60);
  const sec = Math.round(s % 60);
  const mm = String(m).padStart(h > 0 ? 2 : 1, '0');
  const ss = String(sec).padStart(2, '0');
  if (step >= 86400) return `${sign}${trimZeros((s / 86400).toFixed(1))} d`;
  return h > 0 ? `${sign}${h}:${mm}:${ss}` : `${sign}${mm}:${ss}`;
}

// Format epoch seconds as UTC clock time for ticks `step` seconds apart.
export function formatClock(seconds: number, step: number): string {
  const iso = new Date(seconds * 1000).toISOString(); // 2024-01-02T03:04:05.678Z
  if (step >= 86400) return iso.slice(0, 10);
  if (step >= 60) return iso.slice(11, 16);
  if (step >= 1) return iso.slice(11, 19);
  return iso.slice(11, 23);
}

// A time scale: linear in value, ticks on clock-friendly steps.
export function timeScale(
  domain: readonly [number, number],
  range: readonly [number, number],
  opts: TimeScaleOptions = {},
): Scale {
  const unit = opts.unit ?? 1;
  const d: [number, number] = [domain[0], domain[1]];
  const { map, invert } = affine(d, range);
  // Tick step in domain units for a requested count.
  const stepFor = (n: number) => timeStep(Math.abs(d[1] - d[0]) * unit, n) / unit;
  return {
    kind: 'time',
    domain: d,
    range,
    map,
    invert,
    ticks: (n = 6) => stepTicks(d[0], d[1], stepFor(n)),
    format: (v, n = 6) => {
      if (opts.format) return opts.format(v);
      const step = stepFor(n) * unit;
      return opts.mode === 'clock' ? formatClock(v * unit, step) : formatDuration(v * unit, step);
    },
  };
}

// A band scale: n equal bands with padding, for categories.
export interface BandScale {
  readonly count: number;
  readonly range: readonly [number, number];
  // Distance between band starts.
  readonly step: number;
  // Width of a band.
  readonly bandwidth: number;
  // Start pixel of band i.
  start(i: number): number;
  // Centre pixel of band i.
  center(i: number): number;
  // Band under a pixel, or -1.
  indexAt(px: number): number;
}

// Options for a band scale (fractions of a step).
export interface BandScaleOptions {
  paddingInner?: number;
  paddingOuter?: number;
}

// A band scale over n categories.
export function bandScale(
  count: number,
  range: readonly [number, number],
  opts: BandScaleOptions = {},
): BandScale {
  const inner = opts.paddingInner ?? 0.2;
  const outer = opts.paddingOuter ?? inner / 2;
  const len = range[1] - range[0];
  // n bands, n-1 inner gaps and two outer margins share the length.
  const step = count > 0 ? len / Math.max(1, count - inner + 2 * outer) : 0;
  const bandwidth = step * (1 - inner);
  const origin = range[0] + step * outer;
  const start = (i: number) => origin + i * step;
  return {
    count,
    range,
    step,
    bandwidth,
    start,
    center: (i) => start(i) + bandwidth / 2,
    indexAt: (px) => {
      if (step === 0) return -1;
      const i = Math.floor((px - origin) / step);
      if (i < 0 || i >= count) return -1;
      return px - start(i) <= bandwidth ? i : -1;
    },
  };
}
