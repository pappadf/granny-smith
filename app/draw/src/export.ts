// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Image export: the same draw function rendered through the SVG backend
// (vector) or an off-screen canvas (PNG at any scale).

import { CanvasSurface, type Canvas2DLike } from './canvas.js';
import type { Surface } from './surface.js';
import { SvgSurface } from './svg.js';
import { resolveTheme, withTransparentBackground, type Theme } from './theme.js';

// What a draw function is told about the export.
export interface DrawContext {
  theme: Theme;
  width: number;
  height: number;
  // Title to draw, if any.
  title?: string;
  // Whether to draw the legend.
  legend: boolean;
}

// A function that draws a chart onto any surface.
export type DrawFn = (s: Surface, ctx: DrawContext) => void;

// Export options.
export interface ExportOptions {
  width: number;
  height: number;
  theme?: Theme | 'light' | 'dark';
  // Leave the background transparent.
  transparent?: boolean;
  title?: string;
  // Draw the legend (default true).
  legend?: boolean;
}

// The draw context for a set of export options.
function contextFor(opts: ExportOptions): DrawContext {
  const base = resolveTheme(opts.theme);
  const theme = opts.transparent ? withTransparentBackground(base) : base;
  return {
    theme,
    width: opts.width,
    height: opts.height,
    title: opts.title,
    legend: opts.legend ?? true,
  };
}

// Render a draw function as an SVG document string.
export function exportSvg(draw: DrawFn, opts: ExportOptions): string {
  const ctx = contextFor(opts);
  const s = new SvgSurface({ width: opts.width, height: opts.height, title: opts.title });
  s.clear(ctx.theme.background);
  draw(s, ctx);
  return s.toString();
}

// An SVG document string as a Blob.
export function svgBlob(svg: string): Blob {
  return new Blob([svg], { type: 'image/svg+xml;charset=utf-8' });
}

// A canvas that can produce a PNG blob.
interface PngCanvas {
  ctx: Canvas2DLike;
  toBlob(): Promise<Blob>;
}

// An off-screen canvas of the given device-pixel size, or an error outside a browser.
function makeCanvas(w: number, h: number): PngCanvas {
  if (typeof OffscreenCanvas !== 'undefined') {
    const c = new OffscreenCanvas(w, h);
    const ctx = c.getContext('2d');
    if (ctx) return { ctx, toBlob: () => c.convertToBlob({ type: 'image/png' }) };
  }
  if (typeof document !== 'undefined') {
    const c = document.createElement('canvas');
    c.width = w;
    c.height = h;
    const ctx = c.getContext('2d');
    if (ctx) {
      return {
        ctx,
        toBlob: () =>
          new Promise((resolve, reject) =>
            c.toBlob(
              (b) => (b ? resolve(b) : reject(new Error('PNG encoding failed'))),
              'image/png',
            ),
          ),
      };
    }
  }
  throw new Error('PNG export needs a canvas (a browser or OffscreenCanvas)');
}

// Render a draw function to a PNG Blob at `scale` device pixels per pixel.
export async function exportPng(draw: DrawFn, opts: ExportOptions, scale = 2): Promise<Blob> {
  const ctx = contextFor(opts);
  const c = makeCanvas(
    Math.max(1, Math.round(opts.width * scale)),
    Math.max(1, Math.round(opts.height * scale)),
  );
  const s = new CanvasSurface(c.ctx, { width: opts.width, height: opts.height, pixelRatio: scale });
  s.clear(ctx.theme.background);
  draw(s, ctx);
  return c.toBlob();
}

// Offer a Blob to the user as a file download.  Browser only.
export function downloadBlob(blob: Blob, filename: string): void {
  if (typeof document === 'undefined') throw new Error('downloadBlob needs a document');
  const url = URL.createObjectURL(blob);
  const a = document.createElement('a');
  a.href = url;
  a.download = filename;
  a.rel = 'noopener';
  document.body.appendChild(a);
  a.click();
  a.remove();
  // Revoke after the click has been handled.
  setTimeout(() => URL.revokeObjectURL(url), 0);
}
