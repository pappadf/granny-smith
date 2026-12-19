// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { describe, expect, it } from 'vitest';
import { SvgSurface, escapeXml, fmt } from '../src/svg';
import { approxTextWidth } from '../src/surface';

describe('SvgSurface', () => {
  it('draws a rectangle with fill and dashed stroke', () => {
    const s = new SvgSurface({ width: 100, height: 50 });
    s.rect(1, 2, 30.456, -10, { fill: '#f00', stroke: '#00f', lineWidth: 2, dash: [3, 1] });
    expect(s.toString()).toBe(
      '<svg xmlns="http://www.w3.org/2000/svg" width="100" height="50" viewBox="0 0 100 50" font-family="system-ui, -apple-system, &quot;Segoe UI&quot;, Roboto, sans-serif">' +
        '<rect x="1" y="-8" width="30.46" height="10" fill="#f00" stroke="#00f" stroke-width="2" stroke-dasharray="3 1"/></svg>',
    );
  });

  it('draws text with anchor, baseline and rotation', () => {
    const s = new SvgSurface({ width: 10, height: 10 });
    s.text(5, 6, 'Hi', {
      size: 12,
      color: '#123',
      align: 'middle',
      baseline: 'top',
      rotate: -45,
      family: 'serif',
    });
    expect(s.toString()).toContain(
      '<text x="5" y="6" font-family="serif" font-size="12" fill="#123" text-anchor="middle" dominant-baseline="hanging" transform="rotate(-45 5 6)">Hi</text>',
    );
  });

  it('escapes text, attributes and the title', () => {
    const s = new SvgSurface({ width: 10, height: 10, title: 'A & B <c>' });
    s.text(0, 0, `<script>"x" & 'y'</script>`, { color: 'url("#a")' });
    const out = s.toString();
    expect(out).toContain('<title>A &amp; B &lt;c&gt;</title>');
    expect(out).toContain('&lt;script&gt;&quot;x&quot; &amp; &#39;y&#39;&lt;/script&gt;');
    expect(out).toContain('fill="url(&quot;#a&quot;)"');
    expect(out).not.toContain('<script>');
  });

  it('clips into a group with a clipPath definition', () => {
    const s = new SvgSurface({ width: 10, height: 10 });
    s.pushClip(1, 1, 5, 5);
    s.line(0, 0, 10, 10, { stroke: '#000' });
    s.popClip();
    const out = s.toString();
    expect(out).toContain(
      '<defs><clipPath id="c0"><rect x="1" y="1" width="5" height="5"/></clipPath></defs>',
    );
    expect(out).toContain(
      '<g clip-path="url(#c0)"><line x1="0" y1="0" x2="10" y2="10" stroke="#000" stroke-width="1"/></g>',
    );
  });

  it('translates within save/restore and closes clips on restore', () => {
    const s = new SvgSurface({ width: 10, height: 10 });
    s.save();
    s.translate(10, 20);
    s.pushClip(0, 0, 5, 5);
    s.rect(1, 1, 2, 2, { fill: '#000' });
    s.restore();
    s.rect(1, 1, 2, 2, { fill: '#fff' });
    const out = s.toString();
    expect(out).toContain('<clipPath id="c0"><rect x="10" y="20"');
    expect(out).toContain(
      '<rect x="11" y="21" width="2" height="2" fill="#000"/></g><rect x="1" y="1"',
    );
    // Balanced groups.
    expect(out.split('<g ').length).toBe(out.split('</g>').length);
  });

  it('closes still-open clips when serialising', () => {
    const s = new SvgSurface({ width: 10, height: 10 });
    s.pushClip(0, 0, 1, 1);
    expect(s.toString().endsWith('</g></svg>')).toBe(true);
  });

  it('writes polyline and command paths', () => {
    const s = new SvgSurface({ width: 10, height: 10 });
    s.path(
      [
        { x: 0, y: 0 },
        { x: 1, y: 2 },
      ],
      { stroke: '#000' },
    );
    s.path([['M', 0, 0], ['Q', 1, 1, 2, 0], ['Z']], { fill: '#0f0' });
    const out = s.toString();
    expect(out).toContain('d="M0 0L1 2" fill="none" stroke="#000"');
    expect(out).toContain('d="M0 0Q1 1 2 0Z" fill="#0f0"');
  });

  it('paints a background with clear()', () => {
    const s = new SvgSurface({ width: 4, height: 3 });
    s.clear('#fff');
    expect(s.toString()).toContain('<rect x="0" y="0" width="4" height="3" fill="#fff"/>');
    s.clear('transparent');
    expect(s.toString()).not.toContain('<rect');
  });

  it('embeds an image by its URL, translated and escaped', () => {
    const s = new SvgSurface({ width: 100, height: 100 });
    s.translate(10, 20);
    s.image(1, 2, 56, 40, { url: 'data:image/jpeg;base64,AB"C' });
    expect(s.toString()).toContain(
      '<image x="11" y="22" width="56" height="40" href="data:image/jpeg;base64,AB&quot;C"/>',
    );
  });

  it('formats numbers and escapes', () => {
    expect(fmt(1.005)).toBe('1');
    expect(fmt(-0.001)).toBe('0');
    expect(fmt(NaN)).toBe('0');
    expect(escapeXml('a&b')).toBe('a&amp;b');
  });

  it('measures text with a heuristic or a provided measurer', () => {
    expect(approxTextWidth('MMM', { size: 10 })).toBeGreaterThan(
      approxTextWidth('iii', { size: 10 }),
    );
    const s = new SvgSurface({ width: 1, height: 1, measure: (t) => t.length });
    expect(s.measureText('abcd', {})).toBe(4);
  });
});
