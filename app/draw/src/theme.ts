// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Colours and type for charts: a light and a dark theme sharing one
// categorical palette, and a sequential ramp for heatmaps.

import { DEFAULT_FONT, DEFAULT_FONT_SIZE } from './surface.js';

// Everything a chart takes its colours and type from.
export interface Theme {
  name: string;
  // Background fill; 'transparent' draws none.
  background: string;
  // Main text (titles, values).
  foreground: string;
  // Secondary text (axis labels, legend).
  muted: string;
  // Axis lines and tick marks.
  axis: string;
  // Gridlines.
  grid: string;
  // Event markers on lanes.
  marker: string;
  // Categorical series colours, in order.
  series: readonly string[];
  // Ends of the sequential ramp used for heatmaps.
  heatLow: string;
  heatHigh: string;
  // Font family and base size.
  font: string;
  fontSize: number;
}

// Ten categorical colours (the Tableau 10 set): distinct in hue and
// lightness, legible on light and dark backgrounds.
export const CATEGORICAL: readonly string[] = [
  '#4e79a7',
  '#f28e2b',
  '#e15759',
  '#76b7b2',
  '#59a14f',
  '#edc948',
  '#b07aa1',
  '#ff9da7',
  '#9c755f',
  '#bab0ac',
];

// Twenty categorical colours: the ten above, then ten more distinct from
// them (lighter and darker hues of the Tableau 20 set, and a cyan), for
// views that colour more values at once than ten
export const CATEGORICAL_WIDE: readonly string[] = [
  ...CATEGORICAL,
  '#a0cbe8',
  '#ffbe7d',
  '#8cd17d',
  '#6a51a3',
  '#499894',
  '#d37295',
  '#17becf',
  '#79706e',
  '#d4a6c8',
  '#fabfd2',
];

// The light theme.
export const lightTheme: Theme = {
  name: 'light',
  background: '#ffffff',
  foreground: '#1f2328',
  muted: '#57606a',
  axis: '#8c959f',
  grid: '#e6e8eb',
  marker: '#cf222e',
  series: CATEGORICAL,
  heatLow: '#f2f6fb',
  heatHigh: '#1f4e8c',
  font: DEFAULT_FONT,
  fontSize: DEFAULT_FONT_SIZE,
};

// The dark theme.
export const darkTheme: Theme = {
  name: 'dark',
  background: '#16191d',
  foreground: '#e6edf3',
  muted: '#9da7b3',
  axis: '#6e7681',
  grid: '#2a2f36',
  marker: '#ff7b72',
  series: CATEGORICAL,
  heatLow: '#1b2430',
  heatHigh: '#79b8ff',
  font: DEFAULT_FONT,
  fontSize: DEFAULT_FONT_SIZE,
};

// Resolve a theme given by name or value.
export function resolveTheme(theme: Theme | 'light' | 'dark' | undefined): Theme {
  if (theme === 'dark') return darkTheme;
  if (theme === undefined || theme === 'light') return lightTheme;
  return theme;
}

// The same theme with a transparent background.
export function withTransparentBackground(theme: Theme): Theme {
  return { ...theme, background: 'transparent' };
}

// The i-th categorical colour, cycling.
export function seriesColor(theme: Theme, i: number): string {
  const n = theme.series.length;
  return theme.series[((i % n) + n) % n];
}

// Parse #rgb or #rrggbb into components.
export function parseHex(hex: string): [number, number, number] {
  let h = hex.replace('#', '');
  if (h.length === 3) h = h[0] + h[0] + h[1] + h[1] + h[2] + h[2];
  const n = parseInt(h.slice(0, 6), 16);
  return [(n >> 16) & 255, (n >> 8) & 255, n & 255];
}

// Format components as #rrggbb.
export function toHex(r: number, g: number, b: number): string {
  const c = (v: number) =>
    Math.max(0, Math.min(255, Math.round(v)))
      .toString(16)
      .padStart(2, '0');
  return `#${c(r)}${c(g)}${c(b)}`;
}

// Linear interpolation between two hex colours, t in [0, 1].
export function mixColor(a: string, b: string, t: number): string {
  const ca = parseHex(a);
  const cb = parseHex(b);
  const k = Math.max(0, Math.min(1, t));
  return toHex(
    ca[0] + (cb[0] - ca[0]) * k,
    ca[1] + (cb[1] - ca[1]) * k,
    ca[2] + (cb[2] - ca[2]) * k,
  );
}

// The heatmap colour of a value at fraction t of the range.
export function heatColor(theme: Theme, t: number): string {
  return mixColor(theme.heatLow, theme.heatHigh, t);
}

// Black or white, whichever reads better on a hex background.
export function contrastText(background: string): string {
  const [r, g, b] = parseHex(background);
  // Perceived luminance (ITU-R BT.601 weights).
  const y = (0.299 * r + 0.587 * g + 0.114 * b) / 255;
  return y > 0.55 ? '#000000' : '#ffffff';
}
