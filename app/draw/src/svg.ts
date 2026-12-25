// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The SVG backend: records drawing calls as SVG elements and serialises
// them into a standalone document.  Used for vector export; no DOM needed.

import {
  approxTextWidth,
  DEFAULT_FONT,
  DEFAULT_FONT_SIZE,
  isPointList,
  type LineStyle,
  type PathCommand,
  type PathInput,
  type Point,
  type ShapeStyle,
  type Surface,
  type SurfaceImage,
  type TextStyle,
} from './surface.js';

// Options for an SVG surface.
export interface SvgSurfaceOptions {
  width: number;
  height: number;
  // Document <title>, for accessibility and file managers.
  title?: string;
  // Text measurer; the character-width heuristic when absent.
  measure?: (str: string, style: TextStyle) => number;
}

// Saved state of one save() level.
interface SvgState {
  tx: number;
  ty: number;
  openGroups: number;
}

// Escape text for use in SVG character data and attribute values.
export function escapeXml(str: string): string {
  return str.replace(/[&<>"']/g, (c) => {
    switch (c) {
      case '&':
        return '&amp;';
      case '<':
        return '&lt;';
      case '>':
        return '&gt;';
      case '"':
        return '&quot;';
      default:
        return '&#39;';
    }
  });
}

// Format a coordinate: at most two decimals, no trailing zeros.
export function fmt(n: number): string {
  if (!Number.isFinite(n)) return '0';
  const r = Math.round(n * 100) / 100;
  // Avoid "-0".
  return Object.is(r, -0) ? '0' : String(r);
}

// Map a TextAlign onto SVG's text-anchor.
const ANCHOR = { start: 'start', middle: 'middle', end: 'end' } as const;

// Map a TextBaseline onto SVG's dominant-baseline.
const BASELINE = {
  top: 'hanging',
  middle: 'central',
  bottom: 'text-after-edge',
  alphabetic: 'alphabetic',
} as const;

// A Surface that builds an SVG document as a string.
export class SvgSurface implements Surface {
  readonly width: number;
  readonly height: number;
  private readonly title?: string;
  private readonly measure: (str: string, style: TextStyle) => number;
  private readonly body: string[] = [];
  private readonly defs: string[] = [];
  private stack: SvgState[] = [];
  private state: SvgState = { tx: 0, ty: 0, openGroups: 0 };
  private nextClip = 0;

  // Create an empty surface of the given size.
  constructor(opts: SvgSurfaceOptions) {
    this.width = opts.width;
    this.height = opts.height;
    this.title = opts.title;
    this.measure = opts.measure ?? approxTextWidth;
  }

  // Fill the surface with a background; transparent clears what was drawn.
  clear(background?: string): void {
    this.body.length = 0;
    if (background && background !== 'transparent') {
      this.body.push(
        `<rect x="0" y="0" width="${fmt(this.width)}" height="${fmt(this.height)}" fill="${escapeXml(background)}"/>`,
      );
    }
  }

  // Draw a rectangle.
  rect(x: number, y: number, w: number, h: number, style: ShapeStyle): void {
    const nx = w < 0 ? x + w : x;
    const ny = h < 0 ? y + h : y;
    const a = `x="${fmt(nx + this.state.tx)}" y="${fmt(ny + this.state.ty)}" width="${fmt(Math.abs(w))}" height="${fmt(Math.abs(h))}"`;
    this.body.push(`<rect ${a}${shapeAttrs(style)}/>`);
  }

  // Draw a straight line.
  line(x1: number, y1: number, x2: number, y2: number, style: LineStyle): void {
    const { tx, ty } = this.state;
    const a = `x1="${fmt(x1 + tx)}" y1="${fmt(y1 + ty)}" x2="${fmt(x2 + tx)}" y2="${fmt(y2 + ty)}"`;
    this.body.push(`<line ${a}${lineAttrs(style)}/>`);
  }

  // Draw a polyline or a command path.
  path(input: PathInput, style: ShapeStyle): void {
    if (input.length === 0) return;
    const d = pathData(input, this.state.tx, this.state.ty);
    this.body.push(`<path d="${d}"${shapeAttrs({ fill: 'none', ...style })}/>`);
  }

  // Draw a text run.
  text(x: number, y: number, str: string, style: TextStyle): void {
    const px = x + this.state.tx;
    const py = y + this.state.ty;
    let a = `x="${fmt(px)}" y="${fmt(py)}"`;
    // The default family is set once on the root element.
    if (style.family && style.family !== DEFAULT_FONT)
      a += ` font-family="${escapeXml(style.family)}"`;
    a += ` font-size="${fmt(style.size ?? DEFAULT_FONT_SIZE)}"`;
    if (style.weight && style.weight !== 'normal') a += ` font-weight="${style.weight}"`;
    a += ` fill="${escapeXml(style.color ?? '#000')}"`;
    if (style.align && style.align !== 'start') a += ` text-anchor="${ANCHOR[style.align]}"`;
    if (style.baseline && style.baseline !== 'alphabetic')
      a += ` dominant-baseline="${BASELINE[style.baseline]}"`;
    if (style.opacity !== undefined && style.opacity < 1) a += ` opacity="${fmt(style.opacity)}"`;
    if (style.rotate) a += ` transform="rotate(${fmt(style.rotate)} ${fmt(px)} ${fmt(py)})"`;
    this.body.push(`<text ${a}>${escapeXml(str)}</text>`);
  }

  // Draw an image; SVG's default preserveAspectRatio fits it centred.
  image(x: number, y: number, w: number, h: number, img: SurfaceImage): void {
    const { tx, ty } = this.state;
    const a = `x="${fmt(x + tx)}" y="${fmt(y + ty)}" width="${fmt(w)}" height="${fmt(h)}"`;
    this.body.push(`<image ${a} href="${escapeXml(img.url)}"/>`);
  }

  // Measure a text run with the configured measurer.
  measureText(str: string, style: TextStyle): number {
    return this.measure(str, style);
  }

  // Open a clipped group; coordinates are in the current translation.
  pushClip(x: number, y: number, w: number, h: number): void {
    const id = `c${this.nextClip++}`;
    const { tx, ty } = this.state;
    this.defs.push(
      `<clipPath id="${id}"><rect x="${fmt(x + tx)}" y="${fmt(y + ty)}" width="${fmt(w)}" height="${fmt(h)}"/></clipPath>`,
    );
    this.body.push(`<g clip-path="url(#${id})">`);
    this.state.openGroups++;
  }

  // Close the innermost clipped group.
  popClip(): void {
    // A clip opened outside the current save() level is not ours to close.
    if (this.state.openGroups === 0) return;
    this.body.push('</g>');
    this.state.openGroups--;
  }

  // Push the translation and clip state.
  save(): void {
    this.stack.push(this.state);
    this.state = { tx: this.state.tx, ty: this.state.ty, openGroups: 0 };
  }

  // Pop the translation and clip state, closing clips opened since save().
  restore(): void {
    const prev = this.stack.pop();
    if (!prev) return;
    while (this.state.openGroups > 0) {
      this.body.push('</g>');
      this.state.openGroups--;
    }
    this.state = prev;
  }

  // Move the origin.
  translate(dx: number, dy: number): void {
    this.state.tx += dx;
    this.state.ty += dy;
  }

  // Serialise the drawing as a standalone SVG document.
  toString(): string {
    // Close anything still open so the document is well formed.
    let closing = '';
    let open = this.state.openGroups;
    for (const s of this.stack) open += s.openGroups;
    for (let i = 0; i < open; i++) closing += '</g>';
    const w = fmt(this.width);
    const h = fmt(this.height);
    const head = `<svg xmlns="http://www.w3.org/2000/svg" width="${w}" height="${h}" viewBox="0 0 ${w} ${h}" font-family="${escapeXml(DEFAULT_FONT)}">`;
    const title = this.title ? `<title>${escapeXml(this.title)}</title>` : '';
    const defs = this.defs.length ? `<defs>${this.defs.join('')}</defs>` : '';
    return `${head}${title}${defs}${this.body.join('')}${closing}</svg>`;
  }
}

// SVG presentation attributes for a shape style.
function shapeAttrs(style: ShapeStyle): string {
  let a = ` fill="${escapeXml(style.fill ?? 'none')}"`;
  if (style.stroke) {
    a += ` stroke="${escapeXml(style.stroke)}"`;
    a += ` stroke-width="${fmt(style.lineWidth ?? 1)}"`;
    if (style.dash?.length) a += ` stroke-dasharray="${style.dash.map(fmt).join(' ')}"`;
  }
  if (style.opacity !== undefined && style.opacity < 1) a += ` opacity="${fmt(style.opacity)}"`;
  return a;
}

// SVG presentation attributes for a line style.
function lineAttrs(style: LineStyle): string {
  let a = ` stroke="${escapeXml(style.stroke)}" stroke-width="${fmt(style.lineWidth ?? 1)}"`;
  if (style.dash?.length) a += ` stroke-dasharray="${style.dash.map(fmt).join(' ')}"`;
  if (style.cap && style.cap !== 'butt') a += ` stroke-linecap="${style.cap}"`;
  if (style.opacity !== undefined && style.opacity < 1) a += ` opacity="${fmt(style.opacity)}"`;
  return a;
}

// The d attribute of a path, offset by the current translation.
function pathData(input: PathInput, tx: number, ty: number): string {
  if (isPointList(input)) {
    return (input as readonly Point[])
      .map((p, i) => `${i === 0 ? 'M' : 'L'}${fmt(p.x + tx)} ${fmt(p.y + ty)}`)
      .join('');
  }
  const parts: string[] = [];
  for (const c of input as readonly PathCommand[]) {
    const [op, ...nums] = c;
    // Coordinates alternate x, y: offset each by the matching translation.
    parts.push(op + nums.map((n, i) => fmt(n + (i % 2 === 0 ? tx : ty))).join(' '));
  }
  return parts.join('');
}
