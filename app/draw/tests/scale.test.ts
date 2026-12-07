// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it } from 'vitest';
import {
  bandScale,
  formatDuration,
  formatNumber,
  linearScale,
  niceDomain,
  niceStep,
  timeScale,
  timeStep,
} from '../src/scale';

describe('linear scale', () => {
  it('chooses 1-2-5 steps', () => {
    expect(niceStep(10, 5)).toBe(2);
    expect(niceStep(100, 5)).toBe(20);
    expect(niceStep(1, 4)).toBe(0.2);
    expect(niceStep(7, 10)).toBe(0.5);
    expect(niceStep(0, 5)).toBe(1);
  });

  it('extends a domain to nice bounds', () => {
    expect(niceDomain(0.3, 9.6)).toEqual([0, 10]);
    expect(niceDomain(5, 5)).toEqual([0, 5]);
  });

  it('maps, inverts and ticks without float noise', () => {
    const s = linearScale([0, 1], [0, 100]);
    expect(s.map(0.25)).toBe(25);
    expect(s.invert(50)).toBe(0.5);
    expect(s.ticks(10)).toEqual([0, 0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 0.8, 0.9, 1]);
    expect(s.format(0.3, 10)).toBe('0.3');
  });

  it('ticks a nice domain and formats large values with SI suffixes', () => {
    const s = linearScale([0, 87_000], [100, 0], { nice: true });
    expect(s.domain).toEqual([0, 100_000]);
    expect(s.ticks(5)).toEqual([0, 20_000, 40_000, 60_000, 80_000, 100_000]);
    expect(s.format(40_000)).toBe('40k');
    expect(formatNumber(2_500_000)).toBe('2.5M');
    expect(formatNumber(12)).toBe('12');
  });
});

describe('time scale', () => {
  it('picks clock-friendly steps', () => {
    expect(timeStep(10, 5)).toBe(2);
    expect(timeStep(600, 6)).toBe(120);
    expect(timeStep(0.01, 5)).toBe(0.002);
  });

  it('ticks microsecond values and labels them in ms', () => {
    // Domain in microseconds: 0..10 ms.
    const s = timeScale([0, 10_000], [0, 500], { unit: 1e-6 });
    expect(s.ticks(5)).toEqual([0, 2000, 4000, 6000, 8000, 10000]);
    expect(s.format(4000, 5)).toBe('4 ms');
  });

  it('formats durations', () => {
    expect(formatDuration(90, 30)).toBe('1:30');
    expect(formatDuration(3725, 600)).toBe('1:02:05');
    expect(formatDuration(0.0005, 0.0001)).toBe('500 µs');
    expect(formatDuration(5, 1)).toBe('5 s');
  });

  it('formats clock time in UTC', () => {
    const s = timeScale([0, 3600], [0, 100], { mode: 'clock' });
    expect(s.format(600, 6)).toBe('00:10');
  });
});

describe('band scale', () => {
  it('splits a range into padded bands and finds the band under a pixel', () => {
    const b = bandScale(4, [0, 100], { paddingInner: 0, paddingOuter: 0 });
    expect(b.step).toBe(25);
    expect(b.bandwidth).toBe(25);
    expect(b.center(1)).toBe(37.5);
    expect(b.indexAt(60)).toBe(2);
    expect(b.indexAt(-1)).toBe(-1);
    const p = bandScale(2, [0, 100], { paddingInner: 0.5, paddingOuter: 0 });
    // Two bands and one gap of half a step: step = 100 / 1.5.
    expect(p.bandwidth).toBeCloseTo(100 / 3);
    expect(p.indexAt(50)).toBe(-1);
  });
});
