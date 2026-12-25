// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The drawing surface: the few primitives every chart draws through.  Two
// backends implement it -- CanvasSurface for the live view, SvgSurface for
// vector export -- so a chart is written once and exported for free.

// Fill and stroke of a closed shape (rectangle, path).
export interface ShapeStyle {
  fill?: string;
  stroke?: string;
  lineWidth?: number;
  dash?: number[];
  opacity?: number;
}

// Stroke of an open line.
export interface LineStyle {
  stroke: string;
  lineWidth?: number;
  dash?: number[];
  opacity?: number;
  cap?: 'butt' | 'round' | 'square';
}

// Horizontal anchor of a text run relative to its x.
export type TextAlign = 'start' | 'middle' | 'end';

// Vertical anchor of a text run relative to its y.
export type TextBaseline = 'top' | 'middle' | 'bottom' | 'alphabetic';

// Everything that decides how a text run looks and where it sits.
export interface TextStyle {
  size?: number;
  family?: string;
  weight?: 'normal' | 'bold' | number;
  color?: string;
  align?: TextAlign;
  baseline?: TextBaseline;
  // Clockwise rotation in degrees about (x, y).
  rotate?: number;
  opacity?: number;
}

// A point of a polyline.
export interface Point {
  x: number;
  y: number;
}

// One command of a path, in SVG's absolute command vocabulary.
export type PathCommand =
  | ['M', number, number]
  | ['L', number, number]
  | ['Q', number, number, number, number]
  | ['C', number, number, number, number, number, number]
  | ['Z'];

// A path is either a polyline (points) or a list of commands.
export type PathInput = readonly Point[] | readonly PathCommand[];

// A raster image: its URL for the SVG backend (a data URL, so a saved file
// stands alone) and, for the canvas backend, the same image decoded.  The
// canvas backend draws nothing for an image not yet decoded.
export interface SurfaceImage {
  url: string;
  bitmap?: ImageBitmap | HTMLImageElement;
}

// An axis-aligned rectangle.
export interface Rect {
  x: number;
  y: number;
  w: number;
  h: number;
}

// The drawing surface every chart draws through.
export interface Surface {
  // Logical size in CSS pixels (not device pixels).
  readonly width: number;
  readonly height: number;
  // Fill the whole surface with a colour, or clear it to transparent.
  clear(background?: string): void;
  rect(x: number, y: number, w: number, h: number, style: ShapeStyle): void;
  line(x1: number, y1: number, x2: number, y2: number, style: LineStyle): void;
  path(input: PathInput, style: ShapeStyle): void;
  text(x: number, y: number, str: string, style: TextStyle): void;
  // Draw an image fitted inside a rectangle (its aspect kept, centred).
  image(x: number, y: number, w: number, h: number, img: SurfaceImage): void;
  // Width in pixels the string would take in this style.
  measureText(str: string, style: TextStyle): number;
  // Restrict drawing to a rectangle until the matching popClip().
  pushClip(x: number, y: number, w: number, h: number): void;
  popClip(): void;
  // Save and restore the translation and clip state (a group).
  save(): void;
  restore(): void;
  // Move the origin; undone by restore().
  translate(dx: number, dy: number): void;
}

// The default font stack: a system UI sans-serif.
export const DEFAULT_FONT = 'system-ui, -apple-system, "Segoe UI", Roboto, sans-serif';

// The default text size in pixels.
export const DEFAULT_FONT_SIZE = 11;

// True when a path input is a polyline rather than a command list.
export function isPointList(input: PathInput): input is readonly Point[] {
  return input.length > 0 && !Array.isArray(input[0]);
}

// Relative advance widths for the text-width heuristic, by character class.
const NARROW = new Set("iIl.,:;|!'`()[]{}j f t r".replace(/ /g, ''));
const WIDE = new Set('mwMW@%');

// Approximate text width without a font engine: a per-character heuristic
// close enough for layout in the SVG backend and in tests.
export function approxTextWidth(str: string, style: TextStyle): number {
  const size = style.size ?? DEFAULT_FONT_SIZE;
  let em = 0;
  for (const ch of str) {
    if (ch === ' ') em += 0.28;
    else if (NARROW.has(ch)) em += 0.3;
    else if (WIDE.has(ch)) em += 0.85;
    else if (ch >= 'A' && ch <= 'Z') em += 0.66;
    else if (ch >= '0' && ch <= '9') em += 0.56;
    else em += 0.53;
  }
  // Bold glyphs run about six percent wider.
  const bold = style.weight === 'bold' || (typeof style.weight === 'number' && style.weight >= 600);
  return em * size * (bold ? 1.06 : 1);
}

// CSS font shorthand for a text style.
export function cssFont(style: TextStyle): string {
  const weight = style.weight ?? 'normal';
  const size = style.size ?? DEFAULT_FONT_SIZE;
  return `${weight} ${size}px ${style.family ?? DEFAULT_FONT}`;
}

// Normalise a rectangle so its width and height are not negative.
export function normRect(x: number, y: number, w: number, h: number): Rect {
  return {
    x: w < 0 ? x + w : x,
    y: h < 0 ? y + h : y,
    w: Math.abs(w),
    h: Math.abs(h),
  };
}
