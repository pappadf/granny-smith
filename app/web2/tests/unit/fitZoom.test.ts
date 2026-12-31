import { describe, it, expect, beforeEach } from 'vitest';
import { machine, fitZoom, fitZoomFor, setZoom, setZoomFit } from '@/state/machine.svelte';

beforeEach(() => setZoomFit());

// Until the user picks a zoom, the screen is fitted to the display area at
// the largest whole-number zoom, 100 %, 200 % or 300 %, or 50 % when even
// 100 % does not nearly fit: a fractional zoom turns a 1-bit dither into moiré.
describe('fitZoom', () => {
  it('fits a 640x480 screen into a 1380x560 area at 100 %, not 110 %', () => {
    fitZoom(640, 480, 1, 1380, 560);
    expect(machine.zoom).toBe(100);
  });

  it('a compact Mac in the default window: 200 %, not 140 %', () => {
    fitZoom(512, 342, 1, 1380, 900);
    expect(machine.zoom).toBe(200);
    fitZoom(512, 342, 1, 1380, 500);
    expect(machine.zoom).toBe(100);
  });

  it('goes up to 300 % in a large window, and no further', () => {
    expect(fitZoomFor(512, 342, 1, 1600, 1100)).toBe(300);
    expect(fitZoomFor(512, 342, 1, 4000, 3000)).toBe(300);
  });

  it('takes 50 % when even 100 % does not fit (a 21-inch 1152x870)', () => {
    fitZoom(1152, 870, 1, 1360, 504);
    expect(machine.zoom).toBe(50);
    fitZoom(1152, 870, 1, 1000, 870);
    expect(machine.zoom).toBe(50);
    fitZoom(1152, 870, 1, 1360, 870);
    expect(machine.zoom).toBe(100);
  });

  it('stays at 100 % and scrolls when up to an eighth is missing', () => {
    expect(fitZoomFor(720, 364, 1.5, 1300, 485)).toBe(100);
    expect(fitZoomFor(720, 364, 1.5, 1300, 470)).toBe(50);
    expect(fitZoomFor(640, 480, 1, 1380, 440)).toBe(100);
  });

  it('never goes below 50 % (a larger screen scrolls)', () => {
    fitZoom(1152, 870, 1, 300, 200);
    expect(machine.zoom).toBe(50);
  });

  it('counts tall pixels (the Lisa: 1.5)', () => {
    expect(fitZoomFor(720, 364, 1.5, 1500, 700)).toBe(100);
    expect(fitZoomFor(720, 364, 1.5, 1500, 1100)).toBe(200);
  });

  it('leaves a zoom the user chose alone until Fit', () => {
    setZoom(170);
    expect(machine.zoomFit).toBe(false);
    fitZoom(640, 480, 1, 1380, 560);
    expect(machine.zoom).toBe(170);
    setZoomFit();
    fitZoom(640, 480, 1, 1380, 560);
    expect(machine.zoom).toBe(100);
  });

  it('lets the user zoom down to 50 % and no further', () => {
    setZoom(60);
    expect(machine.zoom).toBe(60);
    setZoom(40);
    expect(machine.zoom).toBe(50);
  });
});
