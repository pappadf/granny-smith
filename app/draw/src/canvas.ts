// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The Canvas 2D backend: the live view.  Works over an on-screen canvas,
// an OffscreenCanvas, or anything with the same 2D context methods.

import {
  cssFont,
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

// The subset of CanvasRenderingContext2D the backend uses; both the
// on-screen and the offscreen contexts satisfy it, and so can a test double.
export interface Canvas2DLike {
  fillStyle: unknown;
  strokeStyle: unknown;
  lineWidth: number;
  lineCap: CanvasLineCap;
  globalAlpha: number;
  font: string;
  textAlign: CanvasTextAlign;
  textBaseline: CanvasTextBaseline;
  save(): void;
  restore(): void;
  setTransform(a: number, b: number, c: number, d: number, e: number, f: number): void;
  translate(x: number, y: number): void;
  rotate(angle: number): void;
  clearRect(x: number, y: number, w: number, h: number): void;
  fillRect(x: number, y: number, w: number, h: number): void;
  strokeRect(x: number, y: number, w: number, h: number): void;
  beginPath(): void;
  closePath(): void;
  moveTo(x: number, y: number): void;
  lineTo(x: number, y: number): void;
  quadraticCurveTo(cx: number, cy: number, x: number, y: number): void;
  bezierCurveTo(c1x: number, c1y: number, c2x: number, c2y: number, x: number, y: number): void;
  rect(x: number, y: number, w: number, h: number): void;
  clip(): void;
  fill(): void;
  stroke(): void;
  setLineDash(segments: number[]): void;
  fillText(text: string, x: number, y: number): void;
  drawImage(image: CanvasImageSource, dx: number, dy: number, dw: number, dh: number): void;
  measureText(text: string): { width: number };
}

// Options for a canvas surface.
export interface CanvasSurfaceOptions {
  // Logical size in CSS pixels.
  width: number;
  height: number;
  // Device pixels per CSS pixel (window.devicePixelRatio, or an export scale).
  pixelRatio?: number;
}

// Map a TextAlign onto the canvas textAlign.
const ALIGN = { start: 'left', middle: 'center', end: 'right' } as const;

// A Surface drawing into a Canvas 2D context.
export class CanvasSurface implements Surface {
  readonly width: number;
  readonly height: number;
  readonly pixelRatio: number;
  private readonly ctx: Canvas2DLike;
  // Clip groups opened in each save() level (canvas clips are save-scoped).
  private clips: number[] = [0];

  // Wrap a context; the transform is reset to the pixel ratio.
  constructor(ctx: Canvas2DLike, opts: CanvasSurfaceOptions) {
    this.ctx = ctx;
    this.width = opts.width;
    this.height = opts.height;
    this.pixelRatio = opts.pixelRatio ?? 1;
    ctx.setTransform(this.pixelRatio, 0, 0, this.pixelRatio, 0, 0);
  }

  // Fill with a background, or clear to transparent.
  clear(background?: string): void {
    this.ctx.clearRect(0, 0, this.width, this.height);
    if (background && background !== 'transparent') {
      this.ctx.fillStyle = background;
      this.ctx.fillRect(0, 0, this.width, this.height);
    }
  }

  // Draw a rectangle.
  rect(x: number, y: number, w: number, h: number, style: ShapeStyle): void {
    const ctx = this.ctx;
    ctx.globalAlpha = style.opacity ?? 1;
    if (style.fill && style.fill !== 'none') {
      ctx.fillStyle = style.fill;
      ctx.fillRect(x, y, w, h);
    }
    if (style.stroke) {
      this.applyStroke(style.stroke, style.lineWidth, style.dash);
      ctx.strokeRect(x, y, w, h);
    }
    ctx.globalAlpha = 1;
  }

  // Draw a straight line.
  line(x1: number, y1: number, x2: number, y2: number, style: LineStyle): void {
    const ctx = this.ctx;
    ctx.globalAlpha = style.opacity ?? 1;
    this.applyStroke(style.stroke, style.lineWidth, style.dash);
    ctx.lineCap = style.cap ?? 'butt';
    ctx.beginPath();
    ctx.moveTo(x1, y1);
    ctx.lineTo(x2, y2);
    ctx.stroke();
    ctx.globalAlpha = 1;
  }

  // Draw a polyline or a command path.
  path(input: PathInput, style: ShapeStyle): void {
    if (input.length === 0) return;
    const ctx = this.ctx;
    ctx.beginPath();
    if (isPointList(input)) {
      const pts = input as readonly Point[];
      ctx.moveTo(pts[0].x, pts[0].y);
      for (let i = 1; i < pts.length; i++) ctx.lineTo(pts[i].x, pts[i].y);
    } else {
      for (const c of input as readonly PathCommand[]) {
        switch (c[0]) {
          case 'M':
            ctx.moveTo(c[1], c[2]);
            break;
          case 'L':
            ctx.lineTo(c[1], c[2]);
            break;
          case 'Q':
            ctx.quadraticCurveTo(c[1], c[2], c[3], c[4]);
            break;
          case 'C':
            ctx.bezierCurveTo(c[1], c[2], c[3], c[4], c[5], c[6]);
            break;
          case 'Z':
            ctx.closePath();
            break;
        }
      }
    }
    ctx.globalAlpha = style.opacity ?? 1;
    if (style.fill && style.fill !== 'none') {
      ctx.fillStyle = style.fill;
      ctx.fill();
    }
    if (style.stroke) {
      this.applyStroke(style.stroke, style.lineWidth, style.dash);
      ctx.stroke();
    }
    ctx.globalAlpha = 1;
  }

  // Draw a text run, rotated about its anchor when asked.
  text(x: number, y: number, str: string, style: TextStyle): void {
    const ctx = this.ctx;
    ctx.font = cssFont(style);
    ctx.fillStyle = style.color ?? '#000';
    ctx.globalAlpha = style.opacity ?? 1;
    ctx.textAlign = ALIGN[style.align ?? 'start'];
    ctx.textBaseline = style.baseline ?? 'alphabetic';
    if (style.rotate) {
      ctx.save();
      ctx.translate(x, y);
      ctx.rotate((style.rotate * Math.PI) / 180);
      ctx.fillText(str, 0, 0);
      ctx.restore();
    } else {
      ctx.fillText(str, x, y);
    }
    ctx.globalAlpha = 1;
  }

  // Draw a decoded image fitted inside a rectangle, centred; nothing when
  // the image is not decoded or has no size.
  image(x: number, y: number, w: number, h: number, img: SurfaceImage): void {
    const b = img.bitmap;
    if (!b) return;
    const iw = 'naturalWidth' in b ? b.naturalWidth : b.width;
    const ih = 'naturalHeight' in b ? b.naturalHeight : b.height;
    if (!(iw > 0 && ih > 0)) return;
    const k = Math.min(w / iw, h / ih);
    const dw = iw * k;
    const dh = ih * k;
    this.ctx.globalAlpha = 1;
    this.ctx.drawImage(b, x + (w - dw) / 2, y + (h - dh) / 2, dw, dh);
  }

  // Measure a text run with the context's font engine.
  measureText(str: string, style: TextStyle): number {
    this.ctx.font = cssFont(style);
    return this.ctx.measureText(str).width;
  }

  // Restrict drawing to a rectangle.
  pushClip(x: number, y: number, w: number, h: number): void {
    const ctx = this.ctx;
    ctx.save();
    ctx.beginPath();
    ctx.rect(x, y, w, h);
    ctx.clip();
    this.clips[this.clips.length - 1]++;
  }

  // Undo the innermost pushClip() of the current save() level.
  popClip(): void {
    if (this.clips[this.clips.length - 1] === 0) return;
    this.clips[this.clips.length - 1]--;
    this.ctx.restore();
  }

  // Push the context state.
  save(): void {
    this.ctx.save();
    this.clips.push(0);
  }

  // Pop the context state, dropping clips opened since save().
  restore(): void {
    if (this.clips.length === 1) return;
    const open = this.clips.pop() ?? 0;
    for (let i = 0; i < open; i++) this.ctx.restore();
    this.ctx.restore();
  }

  // Move the origin.
  translate(dx: number, dy: number): void {
    this.ctx.translate(dx, dy);
  }

  // Set the stroke colour, width and dash pattern.
  private applyStroke(color: string, width?: number, dash?: number[]): void {
    this.ctx.strokeStyle = color;
    this.ctx.lineWidth = width ?? 1;
    this.ctx.setLineDash(dash ?? []);
  }
}

// Size a canvas element for a CSS size at the device pixel ratio, and wrap
// it in a surface.  Browser only.
export function surfaceForCanvas(
  canvas: HTMLCanvasElement,
  width: number,
  height: number,
  pixelRatio: number = globalThis.devicePixelRatio ?? 1,
): CanvasSurface {
  // The backing store is in device pixels; the element keeps its CSS size.
  canvas.width = Math.max(1, Math.round(width * pixelRatio));
  canvas.height = Math.max(1, Math.round(height * pixelRatio));
  canvas.style.width = `${width}px`;
  canvas.style.height = `${height}px`;
  const ctx = canvas.getContext('2d');
  if (!ctx) throw new Error('Canvas 2D context is not available');
  return new CanvasSurface(ctx, { width, height, pixelRatio });
}
