// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it } from 'vitest';
import { CanvasSurface } from '../src/canvas';
import { recordingContext } from './recording';

describe('CanvasSurface', () => {
  it('scales to the pixel ratio and fills rectangles', () => {
    const { ctx, ops } = recordingContext();
    const s = new CanvasSurface(ctx, { width: 100, height: 50, pixelRatio: 2 });
    s.rect(1, 2, 3, 4, { fill: '#f00', stroke: '#00f', dash: [2, 2] });
    expect(ops[0]).toEqual(['setTransform', 2, 0, 0, 2, 0, 0]);
    expect(ops).toContainEqual(['fillStyle=', '#f00']);
    expect(ops).toContainEqual(['fillRect', 1, 2, 3, 4]);
    expect(ops).toContainEqual(['setLineDash', [2, 2]]);
    expect(ops).toContainEqual(['strokeRect', 1, 2, 3, 4]);
  });

  it('draws rotated text about its anchor', () => {
    const { ctx, ops } = recordingContext();
    const s = new CanvasSurface(ctx, { width: 10, height: 10 });
    s.text(5, 6, 'x', { align: 'middle', baseline: 'top', rotate: 90, size: 12, family: 'serif' });
    const names = ops.map((o) => o[0]);
    expect(ops).toContainEqual(['font=', 'normal 12px serif']);
    expect(ops).toContainEqual(['textAlign=', 'center']);
    expect(ops).toContainEqual(['textBaseline=', 'top']);
    expect(names.slice(names.indexOf('translate'))).toEqual([
      'translate',
      'rotate',
      'fillText',
      'restore',
      'globalAlpha=',
    ]);
    expect(ops).toContainEqual(['rotate', Math.PI / 2]);
    expect(ops).toContainEqual(['fillText', 'x', 0, 0]);
  });

  it('draws a decoded image fitted and centred, and skips one not decoded', () => {
    const { ctx, ops } = recordingContext();
    const s = new CanvasSurface(ctx, { width: 100, height: 100 });
    const bitmap = { width: 96, height: 72 } as unknown as ImageBitmap;
    s.image(0, 0, 60, 40, { url: 'data:,', bitmap });
    // 96x72 into 60x40: height-bound, 53.33 wide, centred
    const draw = ops.find((o) => o[0] === 'drawImage');
    expect(draw?.[1]).toBe(bitmap);
    expect(draw?.slice(2).map((n) => Math.round((n as number) * 100) / 100)).toEqual([
      3.33, 0, 53.33, 40,
    ]);
    const n = ops.length;
    s.image(0, 0, 60, 40, { url: 'data:,' });
    expect(ops.length).toBe(n);
  });

  it('balances clip and save/restore', () => {
    const { ctx, ops } = recordingContext();
    const s = new CanvasSurface(ctx, { width: 10, height: 10 });
    s.save();
    s.pushClip(0, 0, 5, 5);
    s.pushClip(1, 1, 2, 2);
    s.restore();
    s.popClip(); // nothing open at this level: ignored
    const saves = ops.filter((o) => o[0] === 'save').length;
    const restores = ops.filter((o) => o[0] === 'restore').length;
    expect(saves).toBe(3);
    expect(restores).toBe(3);
    expect(ops.filter((o) => o[0] === 'clip').length).toBe(2);
  });

  it('draws command paths', () => {
    const { ctx, ops } = recordingContext();
    const s = new CanvasSurface(ctx, { width: 10, height: 10 });
    s.path([['M', 0, 0], ['L', 1, 1], ['C', 1, 2, 3, 4, 5, 6], ['Z']], { fill: '#000' });
    expect(ops.map((o) => o[0])).toEqual(
      expect.arrayContaining([
        'beginPath',
        'moveTo',
        'lineTo',
        'bezierCurveTo',
        'closePath',
        'fill',
      ]),
    );
  });

  it('measures through the context', () => {
    const { ctx } = recordingContext();
    const s = new CanvasSurface(ctx, { width: 10, height: 10 });
    expect(s.measureText('abc', {})).toBe(18);
  });
});
