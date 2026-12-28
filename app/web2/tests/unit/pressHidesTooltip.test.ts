// A pressed toolbar control has no tooltip until the pointer leaves it.
import { describe, it, expect, beforeEach, afterEach } from 'vitest';
import { pressHidesTooltip } from '@/lib/pressHidesTooltip';

let bar: HTMLElement;
let outside: HTMLElement;
let detach: () => void;
const real = () => bar.querySelector<HTMLElement>('#real')!;

// jsdom has no PointerEvent constructor with a pointerType everywhere.
function pointer(el: Element, type: string, pointerType = 'mouse'): void {
  const ev = new MouseEvent(type, { bubbles: true });
  Object.defineProperty(ev, 'pointerType', { value: pointerType });
  el.dispatchEvent(ev);
}

beforeEach(() => {
  document.body.innerHTML =
    '<div id="bar"><button id="real" title="Real speed"><i></i></button><button id="max" title="Max speed"></button></div><canvas></canvas>';
  bar = document.querySelector('#bar')!;
  outside = document.querySelector('canvas')!;
  detach = pressHidesTooltip(bar);
});
afterEach(() => {
  detach();
  document.body.innerHTML = '';
});

describe('pressHidesTooltip', () => {
  it('a press takes the title away, until the pointer is somewhere else', () => {
    pointer(real().firstElementChild!, 'pointerdown');
    expect(real().hasAttribute('title')).toBe(false);
    // Still on the control.
    pointer(real().firstElementChild!, 'pointerover');
    expect(real().hasAttribute('title')).toBe(false);
    pointer(outside, 'pointerover');
    expect(real().title).toBe('Real speed');
    expect(real().getAttribute('style') || '').toBe('');
  });

  it('a press on another control puts the first one back', () => {
    pointer(real(), 'pointerdown');
    pointer(bar.querySelector('#max')!, 'pointerdown');
    expect(real().title).toBe('Real speed');
    expect(bar.querySelector('#max')!.hasAttribute('title')).toBe(false);
  });

  it('a title the press changed stays hidden, and is the one put back', async () => {
    pointer(real(), 'pointerdown');
    real().title = 'Paused';
    await Promise.resolve();
    expect(real().hasAttribute('title')).toBe(false);
    pointer(outside, 'pointerover');
    expect(real().title).toBe('Paused');
  });

  it('a finger leaves the title alone', () => {
    pointer(real(), 'pointerdown', 'touch');
    expect(real().title).toBe('Real speed');
  });

  it('puts the title back when the toolbar goes away', () => {
    pointer(real(), 'pointerdown');
    detach();
    expect(real().title).toBe('Real speed');
  });
});
