// The screen's scaling: sharp at a whole device-pixel scale, smooth at any
// other, where nearest-neighbour bands fine patterns (#470 A).
import { describe, it, expect } from 'vitest';
import { screenRendering, wholeScale } from '@/lib/screenScale';

describe('wholeScale', () => {
  it('is true for whole scales of at least 1', () => {
    expect(wholeScale(640, 640, 1)).toBe(true);
    expect(wholeScale(1280, 640, 1)).toBe(true);
    expect(wholeScale(640, 640, 2)).toBe(true);
    expect(wholeScale(320, 640, 2)).toBe(true); // 50 % on a 2x display
  });
  it('is false for fractional and shrinking scales', () => {
    expect(wholeScale(960, 640, 1)).toBe(false); // 150 %
    expect(wholeScale(640, 640, 1.25)).toBe(false); // 100 % on a 1.25x display
    expect(wholeScale(320, 640, 1)).toBe(false); // 50 %
    expect(wholeScale(0, 640, 1)).toBe(false);
    expect(wholeScale(640, 0, 1)).toBe(false);
  });
});

describe('screenRendering', () => {
  it('is pixelated at 100 % and 200 %', () => {
    expect(screenRendering(640, 480, 640, 480, 1)).toBe('pixelated');
    expect(screenRendering(1280, 960, 640, 480, 1)).toBe('pixelated');
  });
  it('is smooth at 150 % (the IIcx checkerboard band)', () => {
    expect(screenRendering(960, 720, 640, 480, 1)).toBe('auto');
  });
  it('needs both axes whole: the Lisa at 200 % is 2x3, at 100 % 1x1.5', () => {
    expect(screenRendering(1440, 1092, 720, 364, 1)).toBe('pixelated');
    expect(screenRendering(720, 546, 720, 364, 1)).toBe('auto');
  });
});
